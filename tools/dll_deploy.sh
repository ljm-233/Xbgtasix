#!/usr/bin/env bash
# dll_deploy.sh —— 8 个同名 DLL 的"部署 / 还原"状态机（唯一参考实现）。
#
# 为什么要有它：run_game.sh、run_isolated.sh --no-bwrap、bench.py、xbgtasix.exe run
# 四条路径都会把 8 个 DLL 写进游戏包，而原来的备份规则（`[ ! -f x.dll.orig ] && cp`）
# 有一个不可逆的坑：它只看"备份文件在不在"，不看"备份里到底是谁"。第一次备份时如果包里
# 已经是我们的 shim（手工 cp 过、上一次被 kill -9、另一条路径部署过），它就把 shim 存成
# "原件"，之后 restore 打印"已还原"而真正的原件早已消失。
# 本仓库的 GTA6.Xbox.v1.0.2.1-CYBERLEEK 就是这么丢的 8 个原件（`.orig` 12-04 与
# `.xbgtasix-backup` 11-24 里都带我们的构建标记）。
#
# 三条铁律：
#   1. 判"这是不是原件"用**内建标记**（grep -qa xbgtasix），不用 sha256 跟当前 build 比
#      ——旧构建与当前 build 哈希不等，比出来会把旧 shim 当原件。
#   2. 还原用 unlink + rename，绝不 `cp -f` 就地截断：Wine 下就地写会"看起来成功"，
#      而进程还在用旧映射（Linux 允许 unlink 一个已 mmap 的文件）。
#   3. 备份只在**校验通过之后**才删：断电/被 kill 的任何时刻，原件都还在磁盘上。
#
# 磁盘布局（目录不存在 = 干净，这是唯一判据）：
#   <包>/.xbgtasix-deploy/state.json
#   <包>/.xbgtasix-deploy/originals/<name>
#   <包>/.xbgtasix-deploy.lock/{pid,boot}
#
# state.json（固定形状，bash 与 src/host/main.cpp 两边写同一份）：
#   {
#     "v": 1,
#     "state": "deploying" | "deployed" | "restoring" | "restore_failed",
#     "owner": {"pid": 1234, "boot": "..."},
#     "entries": {
#       "AcpHal.dll": {"had_original": true, "sha256": "..."},
#       "xmem.dll":   {"had_original": false, "sha256": null}
#     }
#   }
#
# 退出码：0 = 成功；2 = 部署/还原失败（锁被占、原件丢失、文件被占、只读包……）。
# 游戏自己的退出码由调用方透传，不要用 2 表示游戏结果。
#
# 用法（既可 source，也可单独跑）：
#   source tools/dll_deploy.sh
#   dd_deploy --package "$PKG" --dll-dir "$DLL_DIR"      # 拿锁 + 部署（锁保持到 dd_restore）
#   dd_restore --package "$PKG"                          # 还原 + 释放锁
#   dd_status --package "$PKG"
#   tools/dll_deploy.sh deploy --package PKG --dll-dir DIR [--force]
#   tools/dll_deploy.sh restore --package PKG
set -uo pipefail

# 8 个 shim 的唯一清单（顺序与 src/host/main.cpp 的 kShims 一致）
DD_SHIMS=(xgameruntime.dll xmem.dll d3d12_xs.dll AcpHal.dll xapu.dll chad.dll xg_xs.dll XCRDAPI.dll)
DD_SHIM_BASES=(xgameruntime xmem d3d12_xs AcpHal xapu chad xg_xs XCRDAPI)

DD_DIR=
DD_STATE=
DD_ORIG=
DD_LOCK=
DD_LOCK_HELD=0
DD_OWNER_ARG=$$
DD_STATE_VAL=
DD_OWNER_PID=
DD_OWNER_BOOT=
DD_E_NAME=()
DD_E_HAD=()
DD_E_SHA=()
DD_FAILED=()

dd_say() { printf '== %s\n' "$*"; }
dd_warn() { printf '!! %s\n' "$*" >&2; }

dd_boot_id() {
  if [ -r /proc/sys/kernel/random/boot_id ]; then
    tr -d '\n' < /proc/sys/kernel/random/boot_id
  else
    printf 'unknown'
  fi
}

dd_sha256() {  # 输出 64 位 hex；读不到就输出空串（调用方必须当成失败）
  [ -f "$1" ] || return 1
  sha256sum -- "$1" 2>/dev/null | cut -d' ' -f1
}

# 判据：我们的 shim 里一定带着构建标记。原件（微软/游戏自带）不会有。
dd_is_our_file() {
  [ -f "$1" ] || return 1
  grep -qa -- 'xbgtasix' "$1" 2>/dev/null
}

# 判活优先用 /proc：不依赖 kill 内建（测试桩会替换 kill），也不需要真的发信号。
# 没有 /proc 的宿主（部分 git-bash）退回 kill -0；两条路都失败时返回"活着"（fail-closed）。
dd_pid_alive() {
  case ${1:-} in ''|*[!0-9]*) return 1 ;; esac
  if [ -d /proc/self ]; then
    [ -e "/proc/$1" ]
    return $?
  fi
  kill -0 "$1" 2>/dev/null
}

dd_paths() {  # $1 = 包目录（必填）
  DD_PKG=$(cd "${1:-}" 2>/dev/null && pwd -P) || return 1
  DD_DIR="$DD_PKG/.xbgtasix-deploy"
  DD_STATE="$DD_DIR/state.json"
  DD_ORIG="$DD_DIR/originals"
  DD_LOCK="$DD_PKG/.xbgtasix-deploy.lock"
  DD_PROBE="$DD_PKG/.xbgtasix-deploy.probe"
}

# ---------------------------------------------------------------- 状态文件
dd_write_state() {  # $1=state  $2=owner_pid  $3=owner_boot；用 (DD_E_*) 里的条目
  local state=$1 pid=$2 boot=$3 i last comma had sha tmp
  local -a hads=() shas=()
  mkdir -p -- "$DD_DIR" || { dd_warn "建不了备份目录：$DD_DIR"; return 1; }
  tmp="$DD_STATE.tmp"
  last=$(( ${#DD_E_NAME[@]} - 1 ))
  {
    printf '{\n'
    printf '  "v": 1,\n'
    printf '  "state": "%s",\n' "$state"
    printf '  "owner": {"pid": %s, "boot": "%s"},\n' "$pid" "$boot"
    printf '  "entries": {\n'
    for i in "${!DD_E_NAME[@]}"; do
      had=${DD_E_HAD[$i]}
      sha=${DD_E_SHA[$i]}
      if [ "$had" = 1 ]; then hads[i]=true; shas[i]="\"$sha\""; else hads[i]=false; shas[i]=null; fi
      comma=
      [ "$i" -lt "$last" ] && comma=,
      printf '    "%s": {"had_original": %s, "sha256": %s}%s\n' \
        "${DD_E_NAME[$i]}" "${hads[$i]}" "${shas[$i]}" "$comma"
    done
    printf '  }\n'
    printf '}\n'
  } > "$tmp" || { dd_warn "写不了状态文件：$tmp"; return 1; }
  mv -f -- "$tmp" "$DD_STATE" || { dd_warn "状态文件改不了名：$DD_STATE"; return 1; }
}

dd_load_state() {  # 读 state.json；形状不认识就失败（fail-closed：绝不把"读不懂"当成"没有原件"）
  [ -f "$DD_STATE" ] || return 1
  DD_STATE_VAL=; DD_OWNER_PID=; DD_OWNER_BOOT=
  DD_E_NAME=(); DD_E_HAD=(); DD_E_SHA=()
  local line name i hits=0 found
  # 行形状是协议的一部分：bash 与 src/host/main.cpp 两边必须写同一份，
  # 别的写法（例如 json.dumps(indent=2) 把条目拆成多行）会被拒绝，而不是被猜成"没有原件"。
  local re_entry='^    "([A-Za-z0-9_.]+)": \{"had_original": (true|false), "sha256": (null|"[0-9a-f]{64}")\},?$'
  local re_owner='^  "owner": \{"pid": [0-9]+, "boot": "[^"]*"\},$'
  local re_state='^  "state": "(deploying|deployed|restoring|restore_failed)",$'
  local re_v='^  "v": 1,$'
  while IFS= read -r line; do
    case $line in
      '  "v":'*)
        [[ $line =~ $re_v ]] || { dd_warn "状态文件不认识（v 行）：$line"; return 1; } ;;
      '  "state":'*)
        [[ $line =~ $re_state ]] || { dd_warn "状态文件不认识（state 行）：$line"; return 1; }
        DD_STATE_VAL=${BASH_REMATCH[1]} ;;
      '  "owner":'*)
        [[ $line =~ $re_owner ]] || { dd_warn "状态文件不认识（owner 行）：$line"; return 1; }
        DD_OWNER_PID=$(printf '%s' "$line" | sed -n 's/.*"pid": \([0-9]*\).*/\1/p')
        DD_OWNER_BOOT=$(printf '%s' "$line" | sed -n 's/.*"boot": "\([^"]*\)".*/\1/p') ;;
      '    "'*)
        [[ $line =~ $re_entry ]] || { dd_warn "状态文件不认识（条目行）：$line"; return 1; }
        name=${BASH_REMATCH[1]}
        DD_E_NAME+=("$name")
        if [ "${BASH_REMATCH[2]}" = true ]; then
          [ "${BASH_REMATCH[3]}" != null ] || { dd_warn "状态文件自相矛盾：$name"; return 1; }
          DD_E_HAD+=(1); DD_E_SHA+=("${BASH_REMATCH[3]//\"/}")
        else
          [ "${BASH_REMATCH[3]}" = null ] || { dd_warn "状态文件自相矛盾：$name"; return 1; }
          DD_E_HAD+=(0); DD_E_SHA+=("")
        fi
        hits=$((hits + 1)) ;;
      *) ;;
    esac
  done < "$DD_STATE"
  if [ -z "$DD_STATE_VAL" ] || [ "$hits" -ne "${#DD_SHIMS[@]}" ]; then
    dd_warn "状态文件不完整（state=${DD_STATE_VAL:-?}，条目 $hits/${#DD_SHIMS[@]}）"
    return 1
  fi
  for name in "${DD_SHIMS[@]}"; do
    found=0
    for i in "${DD_E_NAME[@]}"; do
      [ "$i" = "$name" ] && { found=1; break; }
    done
    [ "$found" = 1 ] || { dd_warn "状态文件缺少条目：$name"; return 1; }
  done
  return 0
}

dd_owner_alive() {
  [ -n "${DD_OWNER_PID:-}" ] || return 1
  dd_pid_alive "$DD_OWNER_PID" || return 1
  # 换过 boot 说明那个 pid 属于上一次开机（pid 复用），别信它
  if [ -n "${DD_OWNER_BOOT:-}" ] && [ "$DD_OWNER_BOOT" != unknown ]; then
    [ "$DD_OWNER_BOOT" = "$(dd_boot_id)" ] || return 1
  fi
  return 0
}

# ---------------------------------------------------------------- 包锁
dd_lock_acquire() {
  local tries=0 p b
  while :; do
    if mkdir -- "$DD_LOCK" 2>/dev/null; then
      printf '%s\n' "$$" > "$DD_LOCK/pid" 2>/dev/null
      printf '%s\n' "$(dd_boot_id)" > "$DD_LOCK/boot" 2>/dev/null
      DD_LOCK_HELD=1
      return 0
    fi
    p=$(cat -- "$DD_LOCK/pid" 2>/dev/null || true)
    b=$(cat -- "$DD_LOCK/boot" 2>/dev/null || true)
    if [ -n "$p" ] && dd_pid_alive "$p" \
       && { [ -z "$b" ] || [ "$b" = unknown ] || [ "$b" = "$(dd_boot_id)" ]; }; then
      dd_warn "包锁被 pid $p 持有：$DD_LOCK（另一个部署/还原正在进行）"
      return 1
    fi
    tries=$((tries + 1))
    if [ "$tries" -gt 3 ]; then
      dd_warn "包锁清理不掉：$DD_LOCK（pid ${p:-?}）"
      return 1
    fi
    dd_say "清理失效的包锁（pid ${p:-?} 已不在）"
    rm -rf -- "$DD_LOCK" 2>/dev/null
  done
}

dd_lock_release() {
  [ "$DD_LOCK_HELD" = 1 ] || return 0
  rm -rf -- "$DD_LOCK" 2>/dev/null
  DD_LOCK_HELD=0
}

# ---------------------------------------------------------------- 收集现场
# 已有的 state 目录读不出来（被截断/被手改）时不能猜：fail-closed。
dd_state_broken() {
  [ -d "$DD_DIR" ] || return 1
  dd_load_state && return 1
  return 0
}

dd_collect_entries() {  # $1=1 时允许"包内已是我们的产物"
  local force=${1:-0} name dst sha unknown=()
  DD_E_NAME=(); DD_E_HAD=(); DD_E_SHA=(); DD_FAILED=()
  for name in "${DD_SHIMS[@]}"; do
    dst="$DD_PKG/$name"
    if [ -L "$dst" ] || { [ -e "$dst" ] && [ ! -f "$dst" ]; }; then
      dd_warn "落点不是普通文件：$dst"
      return 1
    fi
    if [ ! -e "$dst" ]; then
      DD_E_NAME+=("$name"); DD_E_HAD+=(0); DD_E_SHA+=("")
      continue
    fi
    if dd_is_our_file "$dst"; then
      # 目标位置已经是我们的产物：**不许**把它存成原件（那正是 8 个原件丢失的原因）
      unknown+=("$name")
      DD_E_NAME+=("$name"); DD_E_HAD+=(0); DD_E_SHA+=("")
      continue
    fi
    sha=$(dd_sha256 "$dst") || { dd_warn "读不了 $dst"; return 1; }
    DD_E_NAME+=("$name"); DD_E_HAD+=(1); DD_E_SHA+=("$sha")
  done
  if [ "${#unknown[@]}" -gt 0 ]; then
    dd_warn "包内 ${#unknown[@]} 个位置已经是我们的产物，且没有原件记录："
    for name in "${unknown[@]}"; do
      dd_warn "  $name —— 原件已丢失，请从原始包取回同名 DLL"
    done
    if [ "$force" != 1 ]; then
      dd_warn "拒绝部署：继续会把「删除」写进还原计划。确认后加 --force-run 继续。"
      return 1
    fi
    dd_warn "--force-run：继续部署；还原时会删除这些位置的文件"
  fi
  return 0
}

# 旧格式只检测、不导入。带标记 = 那也是我们的构建，原件已经没了。
dd_report_legacy() {
  local name suf f found=0
  for name in "${DD_SHIMS[@]}"; do
    for suf in .orig .xbgtasix-backup; do
      f="$DD_PKG/$name$suf"
      [ -f "$f" ] || continue
      found=1
      if dd_is_our_file "$f"; then
        dd_warn "旧备份 $name$suf 里是我们的产物 —— 原件已丢失，请从原始包取回"
      else
        dd_warn "旧备份 $name$suf 疑似原件 —— 未导入（确认后可用 xbgtasix restore 处理）"
      fi
    done
  done
  [ "$found" = 0 ] || dd_say "旧格式备份只报告不导入（见上面 !! 行）"
}

# ---------------------------------------------------------------- 还原
# 前提：已持锁；state.json 存在且可读。幂等：可以重复调用。
dd_restore_inner() {
  local i name had want got dst src tmp failed=0
  DD_E_NAME=(); DD_E_HAD=(); DD_E_SHA=()
  dd_load_state || { dd_warn "状态文件读不出来：$DD_STATE"; return 1; }
  if dd_owner_alive && [ "$DD_OWNER_PID" != "$$" ] && [ "$DD_OWNER_PID" != "$DD_OWNER_ARG" ]; then
    dd_warn "包正被 pid $DD_OWNER_PID 使用，拒绝还原（先结束它，或传 --owner-pid $DD_OWNER_PID）"
    return 1
  fi
  dd_write_state restoring "$DD_OWNER_ARG" "$(dd_boot_id)" || return 1
  for i in "${!DD_E_NAME[@]}"; do
    name=${DD_E_NAME[$i]}; had=${DD_E_HAD[$i]}; want=${DD_E_SHA[$i]}
    dst="$DD_PKG/$name"
    if [ "$had" = 1 ]; then
      src="$DD_ORIG/$name"
      # A rollback before deployment, or an interrupted restore, can already
      # have the correct original in place. Never replace it with a backup.
      if [ -L "$dst" ] || { [ -e "$dst" ] && [ ! -f "$dst" ]; }; then
        dd_warn "还原落点不是普通文件：$name"
        failed=1; continue
      fi
      if [ -f "$dst" ] && [ -n "$want" ] && [ "$(dd_sha256 "$dst")" = "$want" ]; then
        continue
      fi
      if [ -L "$src" ] || [ ! -f "$src" ] || [ -z "$want" ] || [ "$(dd_sha256 "$src")" != "$want" ]; then
        dd_warn "还原失败：$name（原件副本缺失或校验不通过：$src）"
        failed=1; continue
      fi
      # Validate the staged copy before publishing it; a failed or corrupted
      # copy must leave the current DLL and the original backup intact.
      tmp="$DD_DIR/.tmp.$name"
      if ! cp -T --remove-destination -- "$src" "$tmp" 2>/dev/null \
         || [ "$(dd_sha256 "$tmp")" != "$want" ] \
         || ! mv -fT -- "$tmp" "$dst" 2>/dev/null; then
        rm -f -- "$tmp"
        dd_warn "还原失败：$name（复制、校验或替换失败）"
        failed=1; continue
      fi
      got=$(dd_sha256 "$dst") || got=
      if [ -z "$want" ] || [ "$got" != "$want" ]; then
        dd_warn "还原后校验不通过：$name（期望 ${want:0:16}…，实得 ${got:0:16}…）"
        failed=1
      fi
    else
      if [ -d "$dst" ]; then
        dd_warn "还原失败：$name 变成了目录，不敢删"
        failed=1; continue
      fi
      rm -f -- "$dst" 2>/dev/null || { dd_warn "删除失败：$name"; failed=1; }
    fi
  done
  if [ "$failed" != 0 ]; then
    dd_write_state restore_failed "$DD_OWNER_ARG" "$(dd_boot_id)" || true
    dd_warn "还原没做完：备份与包锁都保留在 $DD_DIR（下次启动会再试）"
    return 1
  fi
  return 0
}

dd_finish_success() {  # 校验通过之后才删备份，顺序不能反
  rm -rf -- "$DD_DIR" 2>/dev/null
  [ -d "$DD_DIR" ] && { dd_warn "备份目录删不掉：$DD_DIR"; return 1; }
  return 0
}

# 部署途中断了（拷贝失败/校验失败/被 force 打断）：把包恢复到部署前。
# 回滚成功就清干净（包与部署前逐字节相同）；回滚失败保留备份与包锁，交给下次启动。
dd_rollback() {
  local why=$1
  dd_warn "部署没做完（$why），回滚到部署前"
  if dd_restore_inner; then
    dd_finish_success || return 2
    dd_lock_release
    dd_warn "已回滚：包内文件与部署前一致"
    return 2
  fi
  dd_warn "回滚也失败了：原件与状态保留在 $DD_DIR，包锁保留（下次启动会自动重试）"
  return 2
}

# ---------------------------------------------------------------- 对外动作
dd_preflight() {  # $1 = shim 目录（空 = 不检查 shim）
  local dll_dir=$1 name
  [ -d "$DD_PKG" ] || { dd_warn "找不到包目录：$DD_PKG"; return 1; }
  if [ -n "$dll_dir" ]; then
    [ -d "$dll_dir" ] || { dd_warn "找不到 shim 目录：$dll_dir"; return 1; }
    for name in "${DD_SHIMS[@]}"; do
      [ -f "$dll_dir/$name" ] || { dd_warn "缺 shim：$dll_dir/$name"; return 1; }
    done
  fi
  # 只读包/异常权限：先写探针，写不了就一个字节都不动
  if ! { printf 'probe\n' > "$DD_PROBE" && rm -f -- "$DD_PROBE"; } 2>/dev/null; then
    dd_warn "包目录不可写：$DD_PKG（只读介质 / 权限 / 网络盘？）"
    return 1
  fi
  return 0
}

dd_deploy() {
  local pkg= dll_dir= force=0 name src dst i
  while [ $# -gt 0 ]; do
    case $1 in
      --package) pkg=$2; shift 2 ;;
      --dll-dir) dll_dir=$2; shift 2 ;;
      --force) force=1; shift ;;
      --owner-pid) DD_OWNER_ARG=$2; shift 2 ;;
      *) dd_warn "dd_deploy 未知参数：$1"; return 2 ;;
    esac
  done
  [ -n "$pkg" ] || { dd_warn "dd_deploy 需要 --package"; return 2; }
  dd_paths "$pkg" || { dd_warn "包目录不可用：$pkg"; return 2; }
  dd_preflight "$dll_dir" || return 2
  dd_lock_acquire || return 2

  if dd_state_broken; then
    if [ "$force" != 1 ]; then
      dd_warn "备份目录存在但状态文件读不出来：$DD_DIR"
      dd_warn "确认后执行 rm -rf '$DD_DIR' 或加 --force-run"
      dd_lock_release
      return 2
    fi
    dd_warn "--force-run：放弃无法识别的备份目录 $DD_DIR"
    rm -rf -- "$DD_DIR"
  fi

  if dd_load_state; then
    if dd_owner_alive && [ "$DD_OWNER_PID" != "$$" ] && [ "$DD_OWNER_PID" != "$DD_OWNER_ARG" ]; then
      if [ "$force" != 1 ]; then
        dd_warn "这个包正被 pid $DD_OWNER_PID 使用（state=$DD_STATE_VAL）"
        dd_warn "别并发跑同一个包；确认对方已死可加 --force-run"
        dd_lock_release
        return 2
      fi
      dd_warn "--force-run：接管 pid $DD_OWNER_PID 的部署（state=$DD_STATE_VAL）"
    else
      dd_say "上次部署没有还原（state=$DD_STATE_VAL, pid ${DD_OWNER_PID:-?} 已退出）—— 先还原"
    fi
    # Even --force must not overwrite an existing recovery plan after a
    # failed restore, or start a new transaction before cleanup succeeds.
    if ! dd_restore_inner; then
      dd_warn "还原失败：保留原件与恢复记录，拒绝重新部署"
      dd_lock_release
      return 2
    fi
    dd_finish_success || { dd_lock_release; return 2; }
  fi

  dd_report_legacy
  dd_collect_entries "$force" || { dd_lock_release; return 2; }
  dd_write_state deploying "$DD_OWNER_ARG" "$(dd_boot_id)" || { dd_lock_release; return 2; }

  # 先把副本落盘并校验，再动包里的 DLL：任何时刻原件都还有一份
  mkdir -p -- "$DD_ORIG" || { dd_warn "建不了备份目录：$DD_ORIG"; dd_lock_release; return 2; }
  for i in "${!DD_E_NAME[@]}"; do
    name=${DD_E_NAME[$i]}
    [ "${DD_E_HAD[$i]}" = 1 ] || continue
    src="$DD_PKG/$name"
    if ! cp -T --remove-destination -- "$src" "$DD_ORIG/.tmp.$name" 2>/dev/null \
       || ! mv -f -- "$DD_ORIG/.tmp.$name" "$DD_ORIG/$name" 2>/dev/null; then
      dd_rollback "备份 $name 失败"
      return 2
    fi
    if [ "$(dd_sha256 "$DD_ORIG/$name")" != "${DD_E_SHA[$i]}" ]; then
      dd_rollback "备份 $name 校验不通过"
      return 2
    fi
  done

  for i in "${!DD_E_NAME[@]}"; do
    name=${DD_E_NAME[$i]}
    src="$dll_dir/$name"
    dst="$DD_PKG/$name"
    if ! cp -T --remove-destination -- "$src" "$dst" 2>/dev/null; then
      dd_rollback "拷 shim $name 失败"
      return 2
    fi
  done

  dd_write_state deployed "$DD_OWNER_ARG" "$(dd_boot_id)" || { dd_lock_release; return 2; }
  dd_say "已部署 ${#DD_E_NAME[@]} 个 DLL，原件在 $DD_ORIG"
  return 0
}

dd_restore() {
  local pkg= force=0
  while [ $# -gt 0 ]; do
    case $1 in
      --package) pkg=$2; shift 2 ;;
      --owner-pid) DD_OWNER_ARG=$2; shift 2 ;;
      --force) force=1; shift ;;
      --quiet) shift ;;
      *) dd_warn "dd_restore 未知参数：$1"; return 2 ;;
    esac
  done
  [ -n "$pkg" ] || { dd_warn "dd_restore 需要 --package"; return 2; }
  dd_paths "$pkg" || { dd_warn "包目录不可用：$pkg"; return 2; }
  if [ ! -d "$DD_DIR" ]; then
    DD_LOCK_HELD=0
    dd_lock_release >/dev/null 2>&1 || true
    dd_say "没有待还原的部署（$DD_DIR 不存在）"
    return 0
  fi
  if [ "$DD_LOCK_HELD" != 1 ]; then
    dd_lock_acquire || return 2
  fi
  if dd_state_broken; then
    if [ "$force" != 1 ]; then
      dd_warn "备份目录存在但状态文件读不出来：$DD_DIR"
      dd_warn "先人工确认 $DD_DIR/originals 里是什么；确认后加 --force 放弃它"
      DD_LOCK_HELD=1
      return 2
    fi
    dd_warn "--force：放弃无法识别的备份目录 $DD_DIR"
    rm -rf -- "$DD_DIR"
    dd_lock_release
    return 0
  fi
  if ! dd_restore_inner; then
    DD_LOCK_HELD=1          # 失败时保留包锁，下次启动靠 stale 检测清掉
    return 2
  fi
  dd_finish_success || { DD_LOCK_HELD=1; return 2; }
  dd_lock_release
  dd_say "已还原 ${#DD_E_NAME[@]} 个 DLL"
  return 0
}

dd_status() {
  local pkg=
  while [ $# -gt 0 ]; do
    case $1 in --package) pkg=$2; shift 2 ;; *) dd_warn "dd_status 未知参数：$1"; return 2 ;; esac
  done
  dd_paths "$pkg" || return 2
  if dd_load_state; then
    printf 'state      %s\n' "$DD_STATE_VAL"
    printf 'owner      pid %s boot %s\n' "${DD_OWNER_PID:-?}" "${DD_OWNER_BOOT:-?}"
    local i
    for i in "${!DD_E_NAME[@]}"; do
      printf '  %-16s had_original=%s sha=%s\n' "${DD_E_NAME[$i]}" "${DD_E_HAD[$i]}" \
        "${DD_E_SHA[$i]:0:16}"
    done
  else
    printf 'state      clean（%s 不存在）\n' "$DD_DIR"
  fi
  dd_report_legacy
  return 0
}

# ---------------------------------------------------------------- CLI
dd_cli() {
  local action=$1
  shift || true
  case $action in
    deploy)
      dd_deploy "$@"
      rc=$?
      dd_lock_release
      exit "$rc" ;;
    restore) dd_restore "$@"; exit $? ;;
    state|status) dd_status "$@"; exit $? ;;
    -h|--help|'')
      sed -n '2,40p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) printf '未知动作：%s（deploy|restore|state）\n' "$action" >&2; exit 2 ;;
  esac
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
  dd_cli "$@"
fi
