#!/usr/bin/env bash
# run_isolated.sh —— 隔离跑真实游戏：原包只读挂载，shim 只写进临时副本。
#
# 为什么需要它：不隔离地跑会把 8 个 DLL 直接写进 209 GB 的游戏包（我之前的
# tools/run_game.sh 就是这么做的，只靠 .orig 备份兜底）。这里改成：
#   原包除 8 个 shim 外全部 --ro-bind 只读挂载进临时目录，
#   shim 从 --dll-dir 复制进临时目录，
#   跑前记录原件 sha256、跑后逐个 -c 校验，证明原包一个字节没动。
#
# 用法：
#   ./tools/run_isolated.sh --dll-dir build/linux --seconds 120
#   ./tools/run_isolated.sh --dll-dir build/linux --no-bwrap     # 显式允许临时写原包，退出时还原
#   ./tools/run_isolated.sh ... --dry-run                        # 只搭目录、不启动
#
# 环境变量：PKG（游戏包）、WINEPREFIX_TEMPLATE（复用已初始化前缀省 wineboot）、
#           PROTON_DIR、WINE（默认 $PROTON_DIR/bin/wine）
#
# 退出码：0 正常结束；其余为游戏/启动器退出码；2 = 前置不满足。

# 已知问题（2026-12-05 实测，未解决）：
#   隔离模式下游戏在 220 行左右死在 game+0x5925915（IGameInput 断言），
#   而同一份 DLL 用 tools/run_game.sh 直连能过这一段（8500+ 行）。
#   环境变量（SteamGameId / DISPLAY / WINEDLLPATH）与直连模式已逐项对齐，仍未消除。
#   隔离本身是有效的：跑完 `original-verify.log` 里 8 个 shim 全部校验通过，原包没被改动。
#   所以现在把它当"能保护原包、但还不能替代直连跑法"的工具，别拿它做行为对比。
#
# 另一个测量事实：不同轮次的 Present 数差异极大（25~30 秒内出现 1 / 120 / 360 / 840），
#   在 issue #2 的基准建立之前，**不能用 present 数判断一次运行是否正常**。
set -uo pipefail

HERE=$(cd "$(dirname "$0")/.." && pwd)
PKG=${PKG:-"$(cd "$HERE/.." && pwd)/GTA6.Xbox.v1.0.2.1-CYBERLEEK"}
DLL_DIR=${DLL_DIR:-"$HERE/build/linux"}
PROTON_DIR=${PROTON_DIR:-"$HOME/.local/share/proton/runners/DW-Proton Latest/files"}
WINE=${WINE:-"$PROTON_DIR/bin/wine"}
WINEPREFIX_TEMPLATE=${WINEPREFIX_TEMPLATE:-"$HOME/Games/gta6-x11"}
SECONDS_LIMIT=120
NO_BWRAP=0
DRY=0
KEEP=0

SHIMS=(xgameruntime.dll xmem.dll d3d12_xs.dll AcpHal.dll xapu.dll chad.dll xg_xs.dll XCRDAPI.dll)
EXE=game_scarlett_master.exe

while [ $# -gt 0 ]; do
  case "$1" in
    --dll-dir) DLL_DIR=$2; shift 2 ;;
    --package) PKG=$2; shift 2 ;;
    --seconds) SECONDS_LIMIT=$2; shift 2 ;;
    --no-bwrap) NO_BWRAP=1; shift ;;
    --dry-run) DRY=1; shift ;;
    --keep) KEEP=1; shift ;;
    -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
    *) echo "未知参数：$1" >&2; exit 2 ;;
  esac
done

say() { printf '== %s\n' "$*"; }
die() { printf '!! %s\n' "$*" >&2; exit 2; }

# ---- 前置 ------------------------------------------------------------------
[ -d "$PKG" ] || die "找不到游戏包：$PKG"
PKG=$(cd "$PKG" && pwd) || die "无法解析游戏包路径：$PKG"
[ -f "$PKG/$EXE" ] || die "找不到 $EXE"
DLL_DIR=$(cd "$DLL_DIR" && pwd) || die "无法解析 shim 路径：$DLL_DIR"
for s in "${SHIMS[@]}"; do
  [ -f "$DLL_DIR/$s" ] || die "缺 shim：$DLL_DIR/$s（先跑 tools/build_linux_cross.sh）"
done
if [ "$NO_BWRAP" = 0 ]; then
  command -v bwrap >/dev/null || die "没有 bwrap；隔离模式不能启动（显式 --no-bwrap 才允许临时写原包）"
fi

# dry-run 在非隔离分支不能先复制 DLL，也不能留下 .orig。
if [ "$NO_BWRAP" = 1 ] && [ "$DRY" = 1 ]; then
  say "dry-run：不修改原包、不启动"
  exit 0
fi
if [ "$DRY" = 0 ]; then
  wine_path=$(command -v "$WINE") || die "找不到 wine：$WINE"
  [ -x "$wine_path" ] || die "wine 不可执行：$wine_path"
  wine_dir=$(cd "$(dirname "$wine_path")" && pwd) || die "无法解析 wine 路径：$wine_path"
  WINE="$wine_dir/$(basename "$wine_path")"
fi

RUN=$(mktemp -d "${TMPDIR:-/tmp}/xbgtasix-run.XXXXXXXX") || die "无法创建临时目录"
RUN=$(cd "$RUN" && pwd) || die "无法解析临时目录：$RUN"
[ "$KEEP" = 1 ] && say "保留运行目录：$RUN"
say "原包：$PKG"
say "shim：$DLL_DIR"

# ---- 不隔离模式：直接对着原包跑 --------------------------------------------
if [ "$NO_BWRAP" = 1 ]; then
  package_lock="$PKG/.xbgtasix-direct-lock"
  owns_package_lock=0
  declare -A had_original=()
  changed=()
  direct_child=
  restore_direct() {
    local rc=$? restore_failed=0
    trap - EXIT
    trap '' INT TERM HUP
    if [ -n "$direct_child" ]; then
      kill -TERM -- "-$direct_child" 2>/dev/null
      for _ in 1 2 3 4 5 6 7 8 9 10; do
        kill -0 -- "-$direct_child" 2>/dev/null || break
        sleep 0.3
      done
      kill -KILL -- "-$direct_child" 2>/dev/null
      wait "$direct_child" 2>/dev/null || true
    fi
    for s in "${changed[@]}"; do
      if [ "${had_original[$s]}" = 1 ]; then
        cp -aT --remove-destination -- "$RUN/originals/$s" "$PKG/$s" || restore_failed=1
      else
        rm -f -- "$PKG/$s" || restore_failed=1
      fi
    done
    if [ "$restore_failed" = 0 ] && [ "$owns_package_lock" = 1 ]; then
      rmdir -- "$package_lock" || restore_failed=1
    fi
    if [ "$restore_failed" = 1 ]; then
      say "还原失败，保留本次原件和包锁：$RUN/originals，$package_lock"
      rc=1
    elif [ "$KEEP" != 1 ]; then
      rm -rf -- "$RUN"
    fi
    exit "$rc"
  }
  trap restore_direct EXIT
  # 等到包锁的归属确定后再响应中断，保证还原回调能清理自己取得的锁。
  lock_signal=0
  trap 'lock_signal=130' INT
  trap 'lock_signal=143' TERM
  trap 'lock_signal=129' HUP
  mkdir -- "$package_lock" || die "无法锁定原包：$package_lock（可能正在临时部署或需要还原）"
  owns_package_lock=1
  trap 'exit 130' INT
  trap 'exit 143' TERM
  trap 'exit 129' HUP
  [ "$lock_signal" = 0 ] || exit "$lock_signal"

  say "警告：未隔离，8 个 DLL 会被临时写进原包（本次备份：$RUN/originals）"
  mkdir -p "$RUN/originals" || die "无法创建备份目录"
  # 持有包锁时先备齐本次原件，再写任何 shim，已有 .orig 仍留在原处。
  for s in "${SHIMS[@]}"; do
    [ ! -d "$PKG/$s" ] || die "shim 落点不能是目录或目录链接：$PKG/$s"
    if [ -e "$PKG/$s" ] || [ -L "$PKG/$s" ]; then
      had_original[$s]=1
      cp -aT -- "$PKG/$s" "$RUN/originals/$s" || die "备份失败：$s"
    else
      had_original[$s]=0
    fi
  done
  for s in "${SHIMS[@]}"; do
    changed+=("$s")             # 即使复制只写了一部分，也必须还原这一项
    cp -T --remove-destination -- "$DLL_DIR/$s" "$PKG/$s" || die "拷贝失败：$s"
  done
  cd "$PKG" || exit 2
  WINEPREFIX=${WINEPREFIX:-$WINEPREFIX_TEMPLATE} \
  WINEDLLPATH="$PROTON_DIR/lib/wine/dxvk/x86_64-windows:$PROTON_DIR/lib/wine/vkd3d-proton/x86_64-windows:$PROTON_DIR/lib/wine/x86_64-windows" \
  WINEDLLOVERRIDES="dxgi=n;d3d11=n;d3d10core=n;d3d12=n;d3d12core=n" \
  WINEDEBUG=-all SteamGameId=1771300 XBGTASIX_VEH=1 \
  XBGTASIX_LOG="$PKG/xbgtasix.log" XBGTASIX_UNIMPL=log XBGTASIX_UI=immediate \
  XBGTASIX_PACKAGE_ROOT="$PKG" XBGTASIX_CONFIG="$PKG/MicrosoftGame.Config" \
  XBGTASIX_PATCH_ASSERT=247AF2D,19F4F58 XBGTASIX_PSO62_RET=hr \
    setsid timeout -k 10 "$SECONDS_LIMIT" "$WINE" "$EXE" &
  direct_child=$!
  wait "$direct_child"
  rc=$?
  say "退出码 $rc（退出时还原本次原件）"
  exit "$rc"
fi

# ---- 隔离模式：原包只读挂载 + shim 复制进临时包 ----------------------------
STAGE="$RUN/package"
PREFIX="$RUN/prefix"
mkdir -p "$STAGE" "$PREFIX" "$RUN/cache"
if [ -d "$WINEPREFIX_TEMPLATE" ]; then
  cp -a "$WINEPREFIX_TEMPLATE/." "$PREFIX/" 2>/dev/null || true
  say "复用 wine 前缀模板：$WINEPREFIX_TEMPLATE"
fi

mounts=()
shopt -s nullglob dotglob
for src in "$PKG"/*; do
  name=${src##*/}
  case "$name" in
    xgameruntime.dll|xmem.dll|d3d12_xs.dll|AcpHal.dll|xapu.dll|chad.dll|xg_xs.dll|XCRDAPI.dll)
      ;;                                        # shim 用 --dll-dir 的版本
    xbgtasix.log|GLCache|vkd3d-proton.cache|*.orig)
      ;;                                        # 旧日志/缓存/备份不挂
    *)
      mounts+=(--ro-bind "$src" "$STAGE/$name") ;;
  esac
done
for s in "${SHIMS[@]}"; do cp -f "$DLL_DIR/$s" "$STAGE/$s"; done

# 校验和：跑前记录原包 shim 与日志，跑后逐个核对
( cd "$PKG" && sha256sum -- "${SHIMS[@]}" 2>/dev/null ) > "$RUN/original.sha256" || true
( cd "$DLL_DIR" && sha256sum -- "${SHIMS[@]}" ) > "$RUN/build.sha256"
say "已搭好临时包：$STAGE（shim $(ls "$STAGE" | wc -l) 个 + 只读挂载 ${#mounts[@]} 项）"
[ "$DRY" = 1 ] && { say "dry-run：不启动（临时目录 $RUN）"; exit 0; }

BWRAP=(bwrap --die-with-parent --ro-bind / / --dev-bind /dev /dev --proc /proc
       --bind /tmp /tmp --bind "$RUN" "$RUN"
       --ro-bind "$PKG" "$PKG" "${mounts[@]}" --chdir "$STAGE"
       --setenv WINEPREFIX "$PREFIX"
       --setenv PROTON_DIR "$PROTON_DIR"
       --setenv XDG_CACHE_HOME "$RUN/cache"
       --setenv WINEDEBUG -all
       --setenv DISPLAY "${DISPLAY:-:0}"
       --setenv WINEDLLPATH "$PROTON_DIR/lib/wine/dxvk/x86_64-windows:$PROTON_DIR/lib/wine/vkd3d-proton/x86_64-windows:$PROTON_DIR/lib/wine/x86_64-windows"
       --setenv WINEDLLOVERRIDES "dxgi=n;d3d11=n;d3d10core=n;d3d12=n;d3d12core=n"
       --setenv SteamGameId 1771300
       --setenv XBGTASIX_VEH 1
       --setenv XBGTASIX_LOG "$STAGE/xbgtasix.log"
       --setenv XBGTASIX_UNIMPL log
       --setenv XBGTASIX_UI immediate
       --setenv XBGTASIX_PACKAGE_ROOT "$STAGE"
       --setenv XBGTASIX_CONFIG "$STAGE/MicrosoftGame.Config"
       --setenv XBGTASIX_PATCH_ASSERT 247AF2D,19F4F58
       --setenv XBGTASIX_PSO62_RET hr)

say "启动（不改原包；上限 ${SECONDS_LIMIT}s）"
rc=0
"${BWRAP[@]}" -- \
  timeout -k 10 "$SECONDS_LIMIT" "$WINE" "$EXE" \
  > "$RUN/game.log" 2>&1 || rc=$?

# 跑完证明原包没动
( cd "$PKG" && sha256sum -c "$RUN/original.sha256" ) > "$RUN/original-verify.log" 2>&1
verify_rc=$?

say "退出码 $rc；原包校验 $([ "$verify_rc" = 0 ] && echo 通过 || echo 失败)"
if [ -f "$STAGE/xbgtasix.log" ]; then
  say "日志：$STAGE/xbgtasix.log"
  grep -ao 'consecutive=[0-9]*' "$STAGE/xbgtasix.log" | tail -1 | sed 's/^/   Present /'
fi
[ "$verify_rc" = 0 ] || { echo "!! 原包校验失败，见 $RUN/original-verify.log" >&2; exit 1; }
[ "$KEEP" = 1 ] || { [ "$rc" = 0 ] && rm -rf "$RUN"; }
exit "$rc"
