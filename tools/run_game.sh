#!/usr/bin/env bash
# run_game.sh —— 不经启动器、不经 Proton 脚本，用 wine 直接跑游戏。
#
# 和 tools/run_wine.sh 的区别：
#   run_wine.sh  → wine build/xbgtasix.exe run <包>，由启动器备份/放 DLL/限时/清子进程
#   本脚本       → 自己 cp DLL + 直接 wine game_scarlett_master.exe，链路最短，方便手改
#
# 用法：
#   ./tools/run_game.sh                  # 默认不设上限（Ctrl-C 会清理进程组）
#   ./tools/run_game.sh --timeout 45     # 自定上限
#   ./tools/run_game.sh --keep-deployed  # 跑完**不**还原（连续手改迭代用，记得自己 --restore）
#   ./tools/run_game.sh --force-run      # 包里有看不懂的残留时强行部署（见下）
#   ./tools/run_game.sh --restore        # 只还原（把原件换回包里），不启动
#   ./tools/run_game.sh --no-copy        # 不重新拷 DLL，用包里现有的
#
# 备份/还原走 tools/dll_deploy.sh（与 run_isolated.sh、bench.py、启动器同一套状态机）：
#   开跑前备份到 <包>/.xbgtasix-deploy/originals/，跑完（含 Ctrl-C/关终端）自动还原；
#   还原失败会保留备份并返回 2，日志先归档再还原，绝不在校验通过前删备份。
#
# 环境变量（都可覆盖）：
#   PKG         游戏包目录      默认 ../GTA6.Xbox.v1.0.2.1-CYBERLEEK
#   DLL_DIR     shim 目录       默认 build/linux
#   PROTON_DIR  Proton runner   默认 ~/.local/share/proton/runners/DW-Proton Latest/files
#   WINEPREFIX  wine 前缀       默认 ~/Games/gta6-x11
set -uo pipefail

HERE=$(cd "$(dirname "$0")/.." && pwd)
PKG=${PKG:-"$(cd "$HERE/.." && pwd)/GTA6.Xbox.v1.0.2.1-CYBERLEEK"}
DLL_DIR=${DLL_DIR:-"$HERE/build/linux"}
PROTON_DIR=${PROTON_DIR:-"$HOME/.local/share/proton/runners/DW-Proton Latest/files"}
WINEPREFIX=${WINEPREFIX:-"$HOME/Games/gta6-x11"}
# 备份/还原/包锁的唯一实现（bash 侧参考实现；启动器 src/host/main.cpp 写同一份 state.json）
# shellcheck source=tools/dll_deploy.sh
. "$HERE/tools/dll_deploy.sh"
TIMEOUT=0                              # 0 = 不设上限（trap 已负责 Ctrl-C/关终端的清理）
DO_COPY=1
MODE=run
KEEP_DEPLOYED=0
FORCE_RUN=0
DEPLOYED=0

SHIMS=("${DD_SHIM_BASES[@]}")
EXE=game_scarlett_master.exe

while [ $# -gt 0 ]; do
  case "$1" in
    --timeout) TIMEOUT=$2; shift 2 ;;
    --restore) MODE=restore; shift ;;
    --no-copy) DO_COPY=0; shift ;;
    --keep-deployed) KEEP_DEPLOYED=1; shift ;;
    --force-run) FORCE_RUN=1; shift ;;
    -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
    *) echo "未知参数：$1"; exit 2 ;;
  esac
done

[ "$MODE" = restore ] && { dd_restore --package "$PKG"; exit $?; }

# ---- 前置检查 -------------------------------------------------------------
[ -d "$PKG" ] || { echo "找不到包目录：$PKG"; exit 2; }
[ -f "$PKG/$EXE" ] || { echo "找不到 $EXE（包目录对吗？）"; exit 2; }
[ -x "$PROTON_DIR/bin/wine" ] || { echo "找不到 wine：$PROTON_DIR/bin/wine"; exit 2; }

if [ "$DO_COPY" = 1 ]; then
  miss=0
  for f in "${SHIMS[@]}"; do
    [ -f "$DLL_DIR/$f.dll" ] || { echo "缺 $DLL_DIR/$f.dll"; miss=1; }
  done
  [ "$miss" = 0 ] || { echo "先构建：OUT=build/linux ./tools/build_linux_cross.sh"; exit 2; }
fi

# 清理只针对下方创建的进程组。按名字杀 wineserver 或删除用户级 shader cache
# 会影响别的 Wine 应用；冷缓存基准由 tools/bench.py 单独管理。

# ---- 放 DLL：备份 + 部署都交给 dll_deploy.sh（marker 判据、包锁、状态机）-------
# 旧实现在这里 `[ ! -f x.dll.orig ] && cp`，只看备份在不在、不看备份里是谁——
# 第一次备份时包里若已是我们的 shim，就把 shim 当原件存了（本机 8 个原件就是这么丢的）。
if [ "$DO_COPY" = 1 ]; then
  if [ "$FORCE_RUN" = 1 ]; then
    dd_deploy --package "$PKG" --dll-dir "$DLL_DIR" --force || exit 2
  else
    dd_deploy --package "$PKG" --dll-dir "$DLL_DIR" || exit 2
  fi
  DEPLOYED=1
fi

# ---- 环境：这几条是 Proton 启动时才有的，直接调 wine 必须自己补 --------------
export PATH="$PROTON_DIR/bin:/usr/bin:/bin"
export WINEPREFIX
export DISPLAY=${DISPLAY:-:0}
export WINEDLLPATH="$PROTON_DIR/lib/wine/dxvk/x86_64-windows:$PROTON_DIR/lib/wine/vkd3d-proton/x86_64-windows:$PROTON_DIR/lib/wine/x86_64-windows"
export WINEDLLOVERRIDES="dxgi=n;d3d11=n;d3d10core=n;d3d12=n;d3d12core=n"
export WINEDEBUG=${WINEDEBUG:--all}
export VKGUARD_DISABLE=${VKGUARD_DISABLE:-1}
export SteamGameId=${SteamGameId:-1771300}
export XBGTASIX_VEH=${XBGTASIX_VEH:-1}

export XBGTASIX_LOG="$PKG/xbgtasix.log"
# shim 的日志是 append 打开的（trace.cpp: FILE_APPEND_DATA），不清空的话
# 这一跑的统计会把上一跑的 Present/提交次数一起算进来。开跑前截断。
: > "$XBGTASIX_LOG" 2>/dev/null || { echo "日志不可写：$XBGTASIX_LOG"; exit 2; }
export XBGTASIX_UNIMPL=${XBGTASIX_UNIMPL:-log}
export XBGTASIX_UI=${XBGTASIX_UI:-immediate}
export XBGTASIX_PACKAGE_ROOT="$PKG"
export XBGTASIX_CONFIG="$PKG/MicrosoftGame.Config"
export XBGTASIX_PATCH_ASSERT=${XBGTASIX_PATCH_ASSERT:-247AF2D,19F4F58}
export XBGTASIX_PSO62_RET=${XBGTASIX_PSO62_RET:-hr}

# ---- 启动 ------------------------------------------------------------------
echo "== 包        $PKG"
echo "== 前缀      $WINEPREFIX"
echo "== 上限      $([ "$TIMEOUT" = 0 ] && echo 不限 || echo "${TIMEOUT}s")"
cd "$PKG" || exit 2
start=$(date +%s)

# 为什么要 setsid + trap：
#   原先直接 `timeout ... wine $EXE`，wine 和游戏与脚本**同一个进程组**。
#   wine 对 SIGINT/SIGHUP 基本不响应，所以 Ctrl-C 或关终端时脚本退了、
#   游戏还在跑（被 init 收养）。实测关掉脚本后 game_scarlett_m 与 wineserver 仍在。
#   现在让游戏跑在独立会话里（setsid），脚本无论怎么退出都按进程组收尸。
# 注意：这里**不能**重定向 stdout/stderr。游戏是 GUI 子系统，Proton 的 wine 本来就不给
# 它建 console（GetStdHandle(STD_ERROR)=NULL），shim 靠重新打开宿主 fd 2 才能把日志写到
# 这个终端上；一旦 `2>file` / `| tee`，那个 fd 就不是终端了，彩色日志随之消失。
setsid timeout -k 10 "$TIMEOUT" wine "$EXE" &
child=$!
pgid=$child                      # setsid 后子进程就是新会话/进程组的组长

cleanup() {
  local sig=${1:-TERM}
  if kill -0 "$child" 2>/dev/null || kill -0 -- "-$pgid" 2>/dev/null; then
    kill -"$sig" -- "-$pgid" 2>/dev/null
    for _ in 1 2 3 4 5 6 7 8 9 10; do
      kill -0 -- "-$pgid" 2>/dev/null || break
      sleep 0.3
    done
    kill -KILL -- "-$pgid" 2>/dev/null
  fi
  # 前缀也可能被其它会话使用，不通过 wineserver -k 终止整个前缀。
}
# 收尸 + 还原都放在 EXIT 里，顺序是"先归档日志、最后还原"（见文件末尾）：
# 还原失败时，这一跑的日志是唯一证据，不能被一起带走。
# 归档：每次启动留一份，别只留最后一次 -------------------------------
# 包内 xbgtasix.log 每次开跑都被截断，所以退出时必须先复制一份到 logs/。
# 放在 on_exit 里（而不是主流程末尾）：Ctrl-C/TERM 也会走 EXIT trap，
# 否则这一跑的日志只剩 xbgtasix.log，下一次启动立刻被截断——正好丢掉
# "还原失败时唯一证据"。顺序固定为：收尸 -> 归档 -> 还原。
archive_log() {
  local rc=$1 elapsed=${2:-0}
  if [ -f "$XBGTASIX_LOG" ]; then
    archive_dir="$PKG/logs"
    mkdir -p "$archive_dir" 2>/dev/null
    stamp=$(date '+%Y%m%d-%H%M%S')
    keep=${LOG_ARCHIVE_KEEP:-20}
    base="$archive_dir/${stamp}-$(basename "$PKG" | cut -c1-16)"
    if cp -f "$XBGTASIX_LOG" "$base.log" 2>/dev/null; then
      {
        echo "time       $stamp"
        echo "package    $PKG"
        echo "dll_dir    $DLL_DIR"
        echo "timeout    $TIMEOUT"
        echo "exit       0x$(printf '%08x' "$rc")"
        echo "elapsed_s  $elapsed"
        echo "present    $(grep -ao 'consecutive=[0-9]*' "$XBGTASIX_LOG" | tail -1 | cut -d= -f2)"
        echo "submit     $(grep -ac 'ExecuteCommandLists' "$XBGTASIX_LOG")"
        echo "fatal      $(grep -ac 'FATAL 异常' "$XBGTASIX_LOG")"
        echo "lines      $(wc -l < "$XBGTASIX_LOG")"
        echo "git        $(cd "$HERE" && git rev-parse --short HEAD 2>/dev/null)"
        for f in "${DD_SHIM_BASES[@]}"; do
          [ -f "$DLL_DIR/$f.dll" ] && printf 'sha256.%-12s %s\n' "$f" \
            "$(sha256sum "$DLL_DIR/$f.dll" | cut -c1-16)"
        done
      } > "$base.meta" 2>/dev/null
      echo "== 归档      $base.log"
      # 只留最近 N 份，避免把 209 GB 的包塞满
      ls -1t "$archive_dir"/*.log 2>/dev/null | tail -n +$((keep + 1)) | while read -r old; do
        rm -f "$old" "${old%.log}.meta"
      done
    fi
  fi
}

on_exit() {
  local rc=$?
  trap - EXIT INT TERM HUP
  cleanup TERM
  archive_log "$rc" "${elapsed:-0}"
  if [ "$DEPLOYED" = 1 ] && [ "$KEEP_DEPLOYED" != 1 ]; then
    if ! dd_restore --package "$PKG"; then
      echo "!! 还原失败：包内仍是我们的 DLL，原件与状态保留在 $PKG/.xbgtasix-deploy" >&2
      exit 2
    fi
  fi
  exit "$rc"
}
trap 'echo "== 收到中断，清理进程组 $pgid"; exit 130' INT TERM HUP
trap on_exit EXIT

wait "$child"
rc=$?
cleanup TERM
elapsed=$(( $(date +%s) - start ))

# ---- 结果 ------------------------------------------------------------------
echo "== 退出码    0x$(printf '%08x' "$rc")   耗时 ${elapsed}s   $([ "$rc" = 124 ] && echo '（超时结束，不是崩溃）')"
if [ -f "$XBGTASIX_LOG" ]; then
  echo "== 日志      $XBGTASIX_LOG"
  grep -ao 'consecutive=[0-9]*' "$XBGTASIX_LOG" | sort -t= -k2 -n | tail -1 | sed 's/^/   Present 峰值 /'
  printf '   ExecuteCommandLists %s 次\n' "$(grep -ac 'ExecuteCommandLists' "$XBGTASIX_LOG")"
  printf '   FATAL %s 条（进程没死说明被 VEH 接管）\n' "$(grep -ac 'FATAL 异常' "$XBGTASIX_LOG")"
  grep -a 'FATAL 异常' "$XBGTASIX_LOG" | tail -2 | sed 's/^/   /'
fi

if [ "$DEPLOYED" = 1 ] && [ "$KEEP_DEPLOYED" = 1 ]; then
  echo "== --keep-deployed：包内保持部署状态（还原：$0 --restore）"
else
  echo "== 包内原件已还原（下次跑：$0；手工还原：$0 --restore）"
fi
exit "$rc"
