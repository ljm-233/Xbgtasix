#!/usr/bin/env bash
# build_linux_cross.sh —— 在 Linux（或任何有 mingw-w64 的机器）上交叉编译三个 shim
#
# 为什么这样就能"支持 Arch Linux"：产物是 **Windows PE DLL**，
# Arch 上通过 Wine/Proton 加载。不需要把代码移植成 ELF，
# 也就不需要处理 SysV ↔ Microsoft x64 的调用约定差异（那是 Wine 的活）。
#
# 用法：
#   ./tools/build_linux_cross.sh                 # 产物在 build/linux/
#   CXX=x86_64-w64-mingw32-g++ ./tools/build_linux_cross.sh
#   GDK_INC=/opt/gdk/include_clean ./tools/build_linux_cross.sh
#
# 前置：
#   Arch:    sudo pacman -S mingw-w64-gcc python
#   Debian:  sudo apt install g++-mingw-w64-x86-64 python3
#
# 不做什么：不编 shader（需要 dxc）、不编测试 exe（测试本身也是 PE，
# 但只有 shim 是"必须交叉构建"的部分；测试可在 Wine 下直接跑 Windows 版）。
set -uo pipefail
cd "$(dirname "$0")/.."

CXX=${CXX:-x86_64-w64-mingw32-g++}
OUT=${OUT:-build/linux}
GDK_INC=${GDK_INC:-"../gdk/include_clean"}

command -v "$CXX" >/dev/null || {
  echo "找不到交叉编译器: $CXX"
  echo "  Arch:   sudo pacman -S mingw-w64-gcc"
  echo "  Debian: sudo apt install g++-mingw-w64-x86-64"
  exit 1
}
# ONLY=xapu 之类：只编指定模块时不需要 GDK（音频回归就只需要 xapu）。
ONLY=${ONLY:-}
NEEDS_GDK=1
if [ -n "$ONLY" ]; then
  NEEDS_GDK=0
  case ",$ONLY," in
    *,d3d12_xs,*|*,xgameruntime,*) NEEDS_GDK=1 ;;
  esac
fi
if [ "$NEEDS_GDK" = 1 ]; then
  [ -f "$GDK_INC/XTaskQueue.h" ] || {
    echo "找不到 GDK 头文件: $GDK_INC"
    echo "  先跑: python tools/fetch_gdk.py --out ../gdk"
    echo "  只编不需要 GDK 的模块：ONLY=xapu ./tools/build_linux_cross.sh"
    exit 1
  }
fi

# Linux 文件系统区分大小写，而 GDK 头里有大小写不一致的 include
# （实测：文件叫 grdk.h，XGameRuntime.h 里写 "GRDK.h"）。补别名，否则只有 Linux 编不过。
if [ "$NEEDS_GDK" = 1 ]; then
PYTHONIOENCODING=utf-8 python - "$GDK_INC" <<'PYEOF'
import importlib.util, sys
spec = importlib.util.spec_from_file_location("fg", "tools/fetch_gdk.py")
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
n = m.case_alias_fix(sys.argv[1])
if n:
    print("大小写别名: 补了 %d 个" % n)
PYEOF
fi

mkdir -p "$OUT"
FLAGS=(-std=c++20 -O2 -D_WIN32_WINNT=0x0A00 -DNOMINMAX -DWIN32_LEAN_AND_MEAN
       -Iinclude -I"$GDK_INC" -static)
fail=0

if [ -z "$ONLY" ] || [[ ",$ONLY," == *",xmem,"* ]]; then
echo "== 编译 xmem.dll"
"$CXX" "${FLAGS[@]}" -shared src/xmem/xmem.cpp src/fstrace/fstrace.cpp \
    src/fstrace/drives.cpp src/host_stall/host_stall.cpp src/trace.cpp \
    -o "$OUT/xmem.dll" -Wl,--out-implib,"$OUT/libxmem.dll.a" || fail=1

fi
echo "== 编译 5 个主机硬件抽象层 DLL"
for m in AcpHal xapu chad xg_xs XCRDAPI; do
  if [ -n "$ONLY" ]; then
    case ",$ONLY," in
      *",$m,"*) ;;
      *) continue ;;
    esac
  fi
  case "$m" in
    AcpHal)   syms="AcpHalCreate AcpHalAllocateShapeContexts AcpHalReleaseShapeContexts ApuAlloc ApuCreateHeap ApuFree ApuIsVirtualAddressValid ApuMapApuAddress ApuMapVirtualAddress" ;;
    xapu)     syms="XApuConnect XApuDisconnect XApuEnqueueCommand XApuDequeueResult XApuGetResultCount" ;;
    chad)     syms="XDspActivate XDspDeactivate XDspConnectWithMaximumStreamLimit XDspDisconnect XDspSubmitCommand" ;;
    xg_xs)    syms="XGSuggestSwizzleMode XGCreateTextureComputer" ;;
    XCRDAPI)  syms="DStorageGetFactory" ;;
  esac
  echo "== 编译 $m.dll"
  { echo "LIBRARY $m"; echo "EXPORTS"; for x in $syms; do echo "  $x"; done; } > "$OUT/$m.def"
  # 每个模块一份源文件（与 build.sh 保持一致）：console_hw.cpp 已被拆分
  case "$m" in
    AcpHal)  SRC=src/console_hw/acphal.cpp ;;
    xapu)    SRC=src/console_hw/xapu.cpp ;;
    chad)    SRC=src/console_hw/chad.cpp ;;
    xg_xs)   SRC=src/console_hw/xg_xs.cpp ;;
    XCRDAPI) SRC=src/console_hw/xcrdapi.cpp ;;
  esac
  # XCRDAPI 自己会 CreateFileW（OpenFile 收到的是游戏的 G:\... 路径），
  # 而 xmem 的 IAT 钩子管不到别的 DLL —— 所以把路径重写表（drives.cpp）也编进它。
  EXTRA=()
  [ "$m" = "XCRDAPI" ] && EXTRA=(src/fstrace/drives.cpp)
  if [ "$m" = "xapu" ] && [ -n "${OPUS_DIR:-}" ]; then
    EXTRA=(-DXBGTASIX_WITH_OPUS -I"$OPUS_DIR/include" "$OPUS_DIR/lib/libopus.a")
  fi
  "$CXX" "${FLAGS[@]}" -shared "$SRC" src/trace.cpp "${EXTRA[@]}" "$OUT/$m.def" \
      -o "$OUT/$m.dll" -Wl,--out-implib,"$OUT/lib$m.dll.a" || fail=1
done

if [ -z "$ONLY" ] || [[ ",$ONLY," == *",d3d12_xs,"* ]]; then
echo "== 编译 d3d12_xs.dll"
"$CXX" "${FLAGS[@]}" -shared src/d3d12_xs/d3d12_xs.cpp src/trace.cpp \
    src/d3d12_xs/forward.def -ldxgi -ldxguid \
    -o "$OUT/d3d12_xs.dll" -Wl,--out-implib,"$OUT/libd3d12_xs.dll.a" || fail=1
fi

if [ "$NEEDS_GDK" = 1 ]; then
echo "== 编译 xgameruntime.dll（手写 + 生成桩 + GUID 数据）"
GDK_LIB=$(dirname "$GDK_INC")/lib/xgameruntime.lib
if [ ! -f "$GDK_LIB" ]; then
  echo "  缺少 $GDK_LIB（fetch_gdk.py 会一起解出来）"
  fail=1
else
  if [ ! -f src/generated/xgameruntime_exports.inc ]; then
    EXCL=$(cat src/xgameruntime/exports.txt src/xgameruntime/exports_*.txt 2>/dev/null \
           | grep -v '^;' | grep . | paste -sd, -)
    PYTHONIOENCODING=utf-8 python tools/gen_stubs.py "$GDK_LIB" --dll xgameruntime \
        --out src/generated --exclude "$EXCL" || fail=1
  fi
  PYTHONIOENCODING=utf-8 python tools/gen_guids.py "$GDK_LIB" \
      src/generated/xgameruntime_guids.cpp src/generated/xgameruntime_guids.inc || fail=1
  {
    echo "LIBRARY xgameruntime"
    echo "EXPORTS"
    cat src/xgameruntime/exports.txt
    cat src/xgameruntime/exports_*.txt 2>/dev/null || true
    cat src/generated/xgameruntime_exports.inc
    cat src/generated/xgameruntime_guids.inc 2>/dev/null || true
  } > "$OUT/xgameruntime.def"
  "$CXX" "${FLAGS[@]}" -shared \
      src/xgameruntime/*.cpp src/generated/xgameruntime_stubs.cpp \
      src/generated/xgameruntime_guids.cpp src/trace.cpp "$OUT/xgameruntime.def" \
      -ld3d12 -ldxgi -ldxguid -lole32 -loleaut32 -loleacc -lsapi \
      -o "$OUT/xgameruntime.dll" -Wl,--out-implib,"$OUT/libxgameruntime.dll.a" || fail=1
fi

fi
echo
echo "== 产物"
ls -la "$OUT"/*.dll 2>/dev/null | awk '{printf "  %.2f MB  %s\n", $5/1048576, $9}'
echo
echo "== 运行时依赖（应当只有 KERNEL32 / ole32 / SHELL32 / dxgi 这类 Wine 都有的）"
for d in "$OUT"/*.dll; do
  [ -f "$d" ] || continue
  printf "  %-18s " "$(basename "$d")"
  "${CXX%g++}objdump" -p "$d" 2>/dev/null | sed -n '/DLL Name/p' \
      | sed 's/.*DLL Name: //' | grep -v "api-ms-win" | tr '\n' ' '
  echo
done

if [ "$fail" -ne 0 ]; then
  echo "有步骤失败"; exit 1
fi
echo
echo "OK：三个 shim 交叉编译完成 -> $OUT"
echo "Arch 上使用：把这三个 DLL 放到 exe 同目录，用 Wine/Proton 启动（见 docs/arch-linux.md）"
