#!/usr/bin/env bash
# run.sh —— 日志着色/sink 的回归测试（不需要起游戏，20 秒内跑完）。
#
# 验的四件事：
#   1) 伪终端下，日志行真的到得了终端（Proton wine 给 GUI 进程 NULL 标准句柄时尤其重要）
#   2) 伪终端下带 ESC 色码；NO_COLOR=1 不影响（本项目故意不认它）
#   3) 非终端（管道/文件）下不带 ESC
#   4) xbgtasix.log 永远是纯文本，一个 ESC 都没有
#
# 用法：bash tests/log_color/run.sh            （缺工具就 SKIP，退出码 0）
# 依赖：mingw 交叉编译器 + wine + script(util-linux)。三者缺一即 SKIP。
set -uo pipefail
HERE=$(cd "$(dirname "$0")/../.." && pwd)
MINGW=${MINGW:-/home/link/toolchain-dl/mingw/usr/bin}
CXX=$MINGW/x86_64-w64-mingw32-g++
WINE=${WINE:-wine}
PKG=${WINEPREFIX:-$HOME/Games/gta6-x11}
OUT=$HERE/build/log_color
FLAGS="-std=c++20 -O2 -D_WIN32_WINNT=0x0A00 -DNOMINMAX -DWIN32_LEAN_AND_MEAN -I$HERE/include -static"

skip() { echo "SKIP: $*"; exit 0; }
[ -x "$CXX" ] || skip "没有 mingw 交叉编译器（$CXX）"
command -v "$WINE" >/dev/null || skip "没有 wine"
command -v script >/dev/null || skip "没有 script(1)"

mkdir -p "$OUT" || exit 1
echo "== 编译探针"
# GUI 子系统：和 game_scarlett_master.exe 同一种子系统，Proton wine 下就是"没有 console"那条路
$CXX $FLAGS -mwindows "$HERE/tests/log_color/probe_tty.cpp" "$HERE/src/trace.cpp" \
    -o "$OUT/probe_gui.exe" || { echo "FAIL: 编译失败"; exit 1; }

export WINEPREFIX=$PKG WINEDEBUG=-all NO_COLOR=1 TERM=xterm-kitty
fail=0

echo "== 伪终端（script）下"
LOG=$OUT/pty.log; : > "$LOG"
XBGTASIX_LOG=$LOG script -qec "$WINE $OUT/probe_gui.exe" /dev/null > "$OUT/pty.txt" 2>&1
tty_lines=$(grep -ac 'xbgtasix' "$OUT/pty.txt" || true)
# 只数"以 ESC 开头的行"＝logf 自己上的色；探针里那条 raw-esc 是无条件写的，不算
tty_esc=$(grep -ac $'^\033\[' "$OUT/pty.txt" || true)
echo "   终端行=$tty_lines  带码行=$tty_esc"
[ "$tty_lines" -ge 2 ] || { echo "   FAIL: 日志没到终端（这就是 Proton wine 下的老症状）"; fail=1; }
[ "$tty_esc" -ge 1 ] || { echo "   FAIL: 终端上没有 ESC 色码"; fail=1; }
grep -aq 'PROBE_END' "$OUT/pty.txt" || { echo "   FAIL: 探针没跑完"; fail=1; }

echo "== 非终端（管道）下"
LOG2=$OUT/pipe.log; : > "$LOG2"
XBGTASIX_LOG=$LOG2 "$WINE" "$OUT/probe_gui.exe" 2> "$OUT/pipe.txt"
pipe_esc=$(grep -ac $'^\033\[' "$OUT/pipe.txt" || true)
echo "   带码行=$pipe_esc（应为 0）"
[ "$pipe_esc" -eq 0 ] || { echo "   FAIL: 不是终端却打了 ESC"; fail=1; }

echo "== 日志文件纯度"
for f in "$LOG" "$LOG2"; do
    n=$(grep -ac $'\033' "$f" || true)
    echo "   $f ESC 行=$n（应为 0）"
    [ "$n" -eq 0 ] || { echo "   FAIL: 着色的 ESC 漏进了日志文件"; fail=1; }
    [ -s "$f" ] || { echo "   FAIL: 日志文件是空的"; fail=1; }
done

[ "$fail" = 0 ] && echo "PASS: 日志 sink 与着色符合预期"
exit "$fail"
