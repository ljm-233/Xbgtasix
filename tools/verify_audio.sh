#!/usr/bin/env bash
# verify_audio.sh —— 音频链路（xapu + Opus）的可复现验证。
#
# 为什么要这个脚本：t54（Opus 解码）在 CI 里长期是 SKIP，因为"谁来编 opus"
# 从来没脚本化。这里把整条链路固定下来，本地和 CI 走同一条：
#   编 opus（tools/build_opus_mingw.sh）
#   → 编 8 个 shim（其中 xapu.dll 带 -DXBGTASIX_WITH_OPUS）
#   → 单独编 t54_xapu_opus.exe（build.sh 里紧跟 GDK，CI 用不了那一段）
#   → 把 xapu.dll 放到 exe 旁边（否则 wine 报 0xC0000135）
#   → wine 跑，断言退出码与 PASS 行
#
# 用法：
#   ./tools/verify_audio.sh                 # 全流程
#   ./tools/verify_audio.sh --reuse         # 复用已有 opus 前缀与已编好的 DLL
#   OUT=build/linux OPUS_DIR=build/opus-mingw ./tools/verify_audio.sh
#
# 退出码：0 = 通过；1 = 测试失败；2 = 缺前置（mingw / wine / opus 编不出来）
set -uo pipefail

HERE=$(cd "$(dirname "$0")/.." && pwd)
OUT=${OUT:-"$HERE/build/linux"}
OPUS_DIR=${OPUS_DIR:-"$HERE/build/opus-mingw"}
CXX=${CXX:-x86_64-w64-mingw32-g++}
WINE=${WINE:-wine}
GDK_INC=${GDK_INC:-}
REUSE=0
KEEP=0

while [ $# -gt 0 ]; do
  case "$1" in
    --reuse) REUSE=1; shift ;;
    --keep) KEEP=1; shift ;;
    -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
    *) echo "未知参数：$1" >&2; exit 2 ;;
  esac
done

say() { printf '== %s\n' "$*"; }
die() { printf '!! %s\n' "$*" >&2; exit 2; }

# ---- 前置检查 --------------------------------------------------------------
command -v "$CXX" >/dev/null || die "缺交叉编译器：$CXX（apt install g++-mingw-w64-x86-64）"
command -v "$WINE" >/dev/null || die "缺 wine（CI 里 apt install wine64；只跑 CPU 测试，不需要 GPU）"

# ---- 1) opus ---------------------------------------------------------------
if [ ! -f "$OPUS_DIR/lib/libopus.a" ]; then
  [ "$REUSE" = 1 ] && die "--reuse 但没有 $OPUS_DIR/lib/libopus.a"
  say "编译 opus（第一次会下载源码）"
  PREFIX="$OPUS_DIR" bash "$HERE/tools/build_opus_mingw.sh" || die "opus 编译失败"
else
  say "复用已有 opus：$OPUS_DIR"
fi

# ---- 2) shim（xapu.dll 需要 -DXBGTASIX_WITH_OPUS）--------------------------
if [ "$REUSE" = 1 ] && [ -f "$OUT/xapu.dll" ]; then
  say "复用已有 shim：$OUT/xapu.dll"
else
  say "交叉编译 shim（xapu 带 opus）"
  # ONLY=xapu：音频回归只用到 xapu.dll，不该为了它去拉 GDK
  # （CI 的 audio job 没有 GDK，之前就是卡在这里失败的）
  CXX="$CXX" GDK_INC="$GDK_INC" OUT="$OUT" OPUS_DIR="$OPUS_DIR" ONLY=xapu \
    bash "$HERE/tools/build_linux_cross.sh" >/tmp/verify_audio_shims.log 2>&1 \
    || { tail -20 /tmp/verify_audio_shims.log >&2; die "shim 编译失败"; }
  [ -f "$OUT/xapu.dll" ] || die "没有产出 $OUT/xapu.dll"
fi

# ---- 3) t54（build.sh 里它紧跟在 GDK 依赖段之后，这里单独编）---------------
RUN=$(mktemp -d "${TMPDIR:-/tmp}/verify-audio.XXXXXXXX")
[ "$KEEP" = 1 ] && echo "== 保留目录：$RUN"
say "编译 t54_xapu_opus.exe"
"$CXX" -std=c++20 -O2 -D_WIN32_WINNT=0x0A00 -DNOMINMAX -DWIN32_LEAN_AND_MEAN \
  -I"$HERE/include" -I"$OPUS_DIR/include" \
  -static-libgcc -static-libstdc++ \
  "$HERE/tests/t54_xapu_opus/main.cpp" \
  -L"$OUT" -lxapu "$OPUS_DIR/lib/libopus.a" \
  -o "$RUN/t54_xapu_opus.exe" || die "t54 编译失败"

# 关键一步：xapu.dll 必须在 exe 同目录，否则 wine 找不到导入库
cp "$OUT/xapu.dll" "$RUN/"

# MinGW 的线程运行库仍是动态的（-static-libgcc/-static-libstdc++ 不含它）。
# Windows 上靠 PATH 找到，wine 下不会 —— 必须显式放到 exe 旁边，
# 否则 loader 直接 0xC0000135，测试一行都不跑（实测 rc=53 就是这个）。
# 两条路都试：编译器自己的 sysroot（apt 的 mingw 常在这个位置），
# 以及 -print-file-name（某些工具链会直接给绝对路径）。
PTHREAD_DLL=""
for cand in \
  "$(dirname "$(command -v "$CXX")")/../x86_64-w64-mingw32/bin/libwinpthread-1.dll" \
  "$("$CXX" -print-file-name=libwinpthread-1.dll)"; do
  if [ -f "$cand" ]; then PTHREAD_DLL=$cand; break; fi
done
if [ -z "$PTHREAD_DLL" ]; then
  PTHREAD_DLL=$(find "$(dirname "$(command -v "$CXX")")/.." -name libwinpthread-1.dll 2>/dev/null | head -1)
fi
if [ -n "$PTHREAD_DLL" ] && [ -f "$PTHREAD_DLL" ]; then
  cp "$PTHREAD_DLL" "$RUN/"
  say "部署运行库：$(basename "$PTHREAD_DLL")"
else
  die "找不到 libwinpthread-1.dll（wine 下会 0xC0000135）"
fi

# ---- 4) wine 跑 ------------------------------------------------------------
mkdir -p "$RUN/prefix"
say "wine 运行 t54"
rc=0
WINEPREFIX="$RUN/prefix" WINEDEBUG=-all timeout -k 5 120 \
  "$WINE" "$RUN/t54_xapu_opus.exe" > "$RUN/t54.log" 2>&1 || rc=$?

grep -aE '^\[t54\]' "$RUN/t54.log" | tail -3 || tail -10 "$RUN/t54.log"

if [ "$rc" -eq 0 ] && grep -qa 'PASS' "$RUN/t54.log"; then
  say "PASS：Opus 解码链路通过（日志 $RUN/t54.log）"
  [ "$KEEP" = 1 ] || rm -rf "$RUN"
  exit 0
fi
say "FAIL：rc=$rc（日志留在 $RUN/t54.log）"
exit 1
