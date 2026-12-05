#!/usr/bin/env bash
# build_opus_mingw.sh —— 交叉编译静态 libopus（x86_64-w64-mingw32），给 xapu.dll 用。
#
# 为什么单独一个脚本：xapu 的 Opus 解码在 CI 里一直没法验证（t54 长期 SKIP），
# 原因是"谁来编 opus"从来没被脚本化过——上次是手工用 cmake 编的，产物在 build/ 里。
# 这个脚本把那次的做法固定下来：固定版本 + 校验哈希 + CMake 交叉编译 + 静态库。
#
# 用法：
#   ./tools/build_opus_mingw.sh                 # 默认 1.6.1，装到 build/opus-mingw
#   ./tools/build_opus_mingw.sh --tarball FILE  # 用本地已有 tarball（不联网）
#   PREFIX=/tmp/opus ./tools/build_opus_mingw.sh
#
# 输出：<PREFIX>/include/opus/*.h 与 <PREFIX>/lib/libopus.a
# 幂等：libopus.a 已存在且版本文件匹配时直接返回 0。
set -euo pipefail

HERE=$(cd "$(dirname "$0")/.." && pwd)
OPUS_VERSION=${OPUS_VERSION:-1.6.1}
OPUS_URL=${OPUS_URL:-https://downloads.xiph.org/releases/opus/opus-${OPUS_VERSION}.tar.gz}
# 本机已下载副本算出来的哈希。**首次联网核对 xiph.org 发布页后再确认这里**。
OPUS_SHA256=${OPUS_SHA256:-6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1}
PREFIX=${PREFIX:-"$HERE/build/opus-mingw"}
CACHE=${CACHE:-"$HERE/build/opus-cache"}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}
CC_MINGW=${CC_MINGW:-x86_64-w64-mingw32-gcc}
TARBALL=""

while [ $# -gt 0 ]; do
  case "$1" in
    --tarball) TARBALL=$2; shift 2 ;;
    --prefix) PREFIX=$2; shift 2 ;;
    -h|--help) sed -n '2,18p' "$0"; exit 0 ;;
    *) echo "未知参数：$1" >&2; exit 2 ;;
  esac
done

command -v cmake >/dev/null || { echo "缺 cmake" >&2; exit 2; }
command -v "$CC_MINGW" >/dev/null || { echo "缺交叉编译器：$CC_MINGW" >&2; exit 2; }

mkdir -p "$CACHE"
STAMP="$PREFIX/.opus-version"
if [ -f "$PREFIX/lib/libopus.a" ] && [ -f "$STAMP" ] && [ "$(cat "$STAMP")" = "$OPUS_VERSION" ]; then
  echo "opus $OPUS_VERSION 已就绪：$PREFIX/lib/libopus.a（跳过）"
  exit 0
fi

# ---- 取源码：优先本地 tarball，其次缓存，最后下载 -------------------------
if [ -z "$TARBALL" ]; then
  TARBALL="$CACHE/opus-${OPUS_VERSION}.tar.gz"
  if [ ! -f "$TARBALL" ]; then
    echo "下载 $OPUS_URL"
    curl -fL --retry 3 --retry-delay 5 -o "$TARBALL.part" "$OPUS_URL"
    mv "$TARBALL.part" "$TARBALL"
  fi
fi
[ -f "$TARBALL" ] || { echo "找不到 tarball：$TARBALL" >&2; exit 2; }

# ---- 校验哈希：不匹配就停，别拿来路不明的源码去编 -------------------------
if [ -n "$OPUS_SHA256" ]; then
  actual=$(sha256sum "$TARBALL" | cut -d' ' -f1)
  if [ "$actual" != "$OPUS_SHA256" ]; then
    echo "哈希不匹配：" >&2
    echo "  期望 $OPUS_SHA256" >&2
    echo "  实际 $actual" >&2
    echo "确认是官方发布包后，用 OPUS_SHA256=$actual 重跑。" >&2
    exit 1
  fi
  echo "sha256 校验通过"
fi

# ---- 编译（CMake，和上次手工验证过的路径一致）-----------------------------
WORK=$(mktemp -d "${TMPDIR:-/tmp}/opus-build.XXXXXXXX")
trap 'rm -rf "$WORK"' EXIT
tar -xzf "$TARBALL" -C "$WORK"
# 注意：WORK 自己的名字是 opus-build.XXXX，也匹配 opus-*，所以必须 -mindepth 1
SRC=""; [ -d "$WORK/opus-$OPUS_VERSION" ] && SRC="$WORK/opus-$OPUS_VERSION"
if [ -z "$SRC" ]; then
  SRC=$(find "$WORK" -mindepth 1 -maxdepth 1 -type d -name "opus-*" | head -1)
fi
[ -f "$SRC/CMakeLists.txt" ] || { echo "解出来的目录里没有 CMakeLists.txt：$SRC" >&2; exit 2; }
[ -n "$SRC" ] || { echo "tarball 里没有 opus-* 目录" >&2; exit 2; }

cmake -S "$SRC" -B "$WORK/b" \
  -DCMAKE_SYSTEM_NAME=Windows \
  -DCMAKE_C_COMPILER="$CC_MINGW" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$PREFIX" \
  -DBUILD_SHARED_LIBS=OFF \
  -DOPUS_BUILD_TESTING=OFF \
  -DOPUS_BUILD_PROGRAMS=OFF > "$WORK/configure.log" 2>&1 || {
    echo "configure 失败，日志末尾：" >&2; tail -20 "$WORK/configure.log" >&2; exit 1; }

cmake --build "$WORK/b" -j "$JOBS" > "$WORK/build.log" 2>&1 || {
  echo "构建失败，日志末尾：" >&2; tail -20 "$WORK/build.log" >&2; exit 1; }
cmake --install "$WORK/b" > "$WORK/install.log" 2>&1 || {
  echo "安装失败，日志末尾：" >&2; tail -20 "$WORK/install.log" >&2; exit 1; }

[ -f "$PREFIX/lib/libopus.a" ] || { echo "装完仍找不到 libopus.a" >&2; exit 1; }
printf '%s' "$OPUS_VERSION" > "$STAMP"
echo "opus $OPUS_VERSION -> $PREFIX/lib/libopus.a"
