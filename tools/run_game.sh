#!/usr/bin/env bash
# run_game.sh —— 不经启动器、不经 Proton 脚本，用 wine 直接跑游戏。
#
# 和 tools/run_wine.sh 的区别：
#   run_wine.sh  → wine build/xbgtasix.exe run <包>，由启动器备份/放 DLL/限时/清子进程
#   本脚本       → 自己 cp DLL + 直接 wine game_scarlett_master.exe，链路最短，方便手改
#
# 用法：
#   ./tools/run_game.sh                  # 默认 120 秒上限
#   ./tools/run_game.sh --timeout 45     # 自定上限
#   ./tools/run_game.sh --restore        # 只把 .orig 换回包里，不启动
#   ./tools/run_game.sh --no-copy        # 不重新拷 DLL，用包里现有的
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
TIMEOUT=120
DO_COPY=1
MODE=run

SHIMS=(AcpHal chad d3d12_xs xapu XCRDAPI xgameruntime xg_xs xmem)
EXE=game_scarlett_master.exe

while [ $# -gt 0 ]; do
  case "$1" in
    --timeout) TIMEOUT=$2; shift 2 ;;
    --restore) MODE=restore; shift ;;
    --no-copy) DO_COPY=0; shift ;;
    -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
    *) echo "未知参数：$1"; exit 2 ;;
  esac
done

restore() {
  local n=0
  for f in "${SHIMS[@]}"; do
    if [ -f "$PKG/$f.dll.orig" ]; then
      mv -f "$PKG/$f.dll.orig" "$PKG/$f.dll" && n=$((n+1))
    fi
  done
  echo "已还原 $n 个原件"
}

[ "$MODE" = restore ] && { restore; exit 0; }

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

# ---- 清场：残留进程会让下一次测出来的是环境噪声 -----------------------------
ps -eo pid=,comm= | awk '$2 ~ /^game_scar|^wineserver/ {print $1}' | xargs -r kill -9 2>/dev/null
rm -rf "$HOME/.cache/vkd3d" "$HOME"/.cache/mesa_shader_cache* 2>/dev/null
sleep 1

# ---- 放 DLL：先留一份 .orig，之后 --restore 换回去 ---------------------------
if [ "$DO_COPY" = 1 ]; then
  for f in "${SHIMS[@]}"; do
    [ -f "$PKG/$f.dll" ] && [ ! -f "$PKG/$f.dll.orig" ] && cp -f "$PKG/$f.dll" "$PKG/$f.dll.orig"
    cp -f "$DLL_DIR/$f.dll" "$PKG/$f.dll" || { echo "拷贝失败：$f.dll"; exit 2; }
  done
  echo "已放置 ${#SHIMS[@]} 个 DLL ← $DLL_DIR"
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
echo "== 上限      ${TIMEOUT}s"
cd "$PKG" || exit 2
start=$(date +%s)
timeout -k 10 "$TIMEOUT" wine "$EXE"
rc=$?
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
echo "== 还原包内原件：$0 --restore"
exit 0
