#!/usr/bin/env bash
# check_exports.sh —— 校验 build/linux 下 shim 的导出数是否符合 tools/export_baseline.txt
#
# 为什么要有这个脚本：以前期望值写死在 ci.yml 里，导出清单一变就静默过期
# （11-25 起连续 3 次 CI 都因这一步失败）。现在基线单独成文件、diff 可见；
# 需要更新时用 EXPORT_BASELINE_UPDATE=1 跑一次即可。
set -uo pipefail
cd "$(dirname "$0")/.."

BASE=tools/export_baseline.txt
UPDATE=${EXPORT_BASELINE_UPDATE:-0}
OBJDUMP=${OBJDUMP:-x86_64-w64-mingw32-objdump}

count_exports() {   # $1=dll 路径；取 edata 里第一处 "Export Address Table <十六进制>" = 导出数量
  local hex
  hex=$("$OBJDUMP" -p "$1" 2>/dev/null \
        | sed -n 's/^[[:space:]]*Export Address Table[[:space:]]\+\([0-9a-f]\{1,8\}\)$/\1/p' \
        | head -1)
  [ -n "$hex" ] || { echo 0; return; }
  printf '%d\n' "0x$hex"
}

[ -f "$BASE" ] || { echo "缺少基线文件 $BASE" >&2; exit 2; }

bad=0; new_base=""
while IFS=$'\t' read -r name want; do
  # Git for Windows 默认 core.autocrlf 会把基线文件换成 CRLF，
  # 那样 want 末尾会多一个 \r（"465\r" != "465"）——在 Linux 上永远复现不了。
  want=${want%$'\r'}
  name=${name%$'\r'}
  case "$name" in ''|'#'*) continue ;; esac
  f="build/linux/$name"
  [ -f "$f" ] || { echo "缺少产物 $f" >&2; bad=1; continue; }
  got=$(count_exports "$f")
  if [ "$got" = "$want" ]; then
    printf '%-20s %4s  OK\n' "$name" "$got"
  else
    printf '%-20s %4s  期望 %s  MISMATCH\n' "$name" "$got" "$want"
    bad=1
  fi
  new_base+="$name	$got"$'\n'
done < "$BASE"

if [ "$UPDATE" = "1" ]; then
  { echo "# shim 的导出数基线（Linux 交叉编译产物）。"
    echo "# 更新方式：EXPORT_BASELINE_UPDATE=1 ./tools/check_exports.sh"
    printf '%s' "$new_base"; } > "$BASE"
  echo "已更新 $BASE"
  exit 0
fi

if [ "$bad" = "0" ]; then echo "导出基线全部一致"; else echo "导出与基线不一致（确属预期就 EXPORT_BASELINE_UPDATE=1 更新）" >&2; fi
exit $bad
