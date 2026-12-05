#!/usr/bin/env python3
"""bench.py —— 运行时基准的解析/分类内核（issue #2 的 MVP 第 1 步）。

设计要点（详见 relay 里 bench-plan 的方案）：
  * 主指标不是 fps，而是"有效呈现窗口内的呈现间隔率"：
        R = (c_last - 1) / (t(c_last) - t(c=1))
    窗口两端都是事件，所以分母不含启动时间、帧计数也没有 ±119 的量化误差。
  * consecutive=N 是连击数（Present 失败即归零），不是累计帧数。
  * 只有 VALID_TIMEOUT 进统计，其余一律 invalid，避免"看起来像结果"。

本文件目前只实现「解析 + 分类 + 自检」，真跑（run）、对比（compare）、
环境指纹（envdiff）在后续步骤里加。

stderr.txt 的格式：每行 `<微秒时间戳> <原文>`。之所以用外部打时间戳，
是因为 shim 的 logf 已经把每行同时写到 stderr 并 flush——零侵入就能拿到时间。

用法：
    python3 tools/bench.py selftest [--verbose]
    python3 tools/bench.py parse <stderr.txt> --rc 124 [--b0 字节偏移] [--end-us 123]
"""

from __future__ import annotations

import argparse
import json
import re
import statistics
import sys
from pathlib import Path

PRESENT_RE = re.compile(r"DXGI Present consecutive=(\d+) size=(\d+)x(\d+) format=(\d+)")
FATAL_RE = re.compile(r"FATAL 异常 (0x[0-9A-Fa-f]+) at (\S+)")
ASSERT_SITE = "game_scarlett_master.exe+0x5925915"   # IGameInput 断言，隔离模式典型死点

# 分类（顺序即优先级）：只有 VALID_TIMEOUT 可以进统计
CLASSES = (
    "INVALID_NO_LOG",
    "INVALID_NO_RENDER",
    "EARLY_ASSERT",
    "STARTUP_FAIL",
    "HANG_WITH_RESIDUE",
    "KILLED",
    "HANG",
    "CRASH_MIDRUN",
    "EARLY_EXIT",
    "VALID_TIMEOUT",
)


def parse_stderr_ts(path: Path):
    """读 <t_us> <line> 形式的文件，返回 [(t_us, line)]。半行忽略。"""
    out = []
    if not path.exists():
        return out
    with path.open("r", encoding="utf-8", errors="replace") as fh:
        for raw in fh:
            if not raw.endswith("\n"):
                continue                     # 末尾半行：忽略，绝不让它参与统计
            head, _, rest = raw.partition(" ")
            if not head.isdigit():
                continue
            out.append((int(head), rest.rstrip("\n")))
    return out


def parse_log_bytes(path: Path, b0: int = 0, b1: int | None = None) -> bytes:
    """按字节区间取日志，防止上一跑的内容混进来。"""
    if not path.exists():
        return b""
    data = path.read_bytes()
    return data[b0:b1]


def present_events(events):
    """从带时间戳的行里取出 Present 事件：(t_us, consecutive, w, h, fmt)。"""
    out = []
    for t_us, line in events:
        m = PRESENT_RE.search(line)
        if m:
            out.append((t_us, int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4))))
    return out


def failures(events):
    """收集崩溃线索：FATAL 行与常见导入失败码。"""
    fatal = []
    import_fail = False
    for _, line in events:
        m = FATAL_RE.search(line)
        if m:
            fatal.append((m.group(1), m.group(2)))
        if "0xC0000135" in line or "c0000135" in line:
            import_fail = True
    return fatal, import_fail


def metrics(pres, end_us):
    """窗口指标。返回 dict；窗口不成立时返回 None。"""
    if len(pres) < 2:
        return None
    t_first, c_first = pres[0][0], pres[0][1]
    t_last, c_last = pres[-1][0], pres[-1][1]
    if c_last <= c_first:
        return None                          # 连击被重置过，不能用这个窗口
    window_us = t_last - t_first
    if window_us < 3_000_000:                # 方案里 W<3s 直接判 invalid
        return None
    frames = c_last - c_first
    rate = frames / (window_us / 1_000_000)

    # 相邻 120 分频行之间恰好 120 帧，分母精确 —— 用中位数与 MAD 描述稳态与抖动
    rates = []
    for (t0, c0, *_), (t1, c1, *_) in zip(pres, pres[1:]):
        gap = c1 - c0
        if gap == 120 and t1 > t0:
            rates.append(gap / ((t1 - t0) / 1_000_000))
    med = statistics.median(rates) if rates else rate
    mad = statistics.median([abs(r - med) for r in rates]) if rates else 0.0

    return {
        "c_first": c_first,
        "c_last": c_last,
        "F": frames,
        "W_s": round(window_us / 1e6, 3),
        "R_total": round(rate, 2),
        "R_median": round(med, 2),
        "R_MAD": round(mad, 2),
        "bucket": bucket_of(med),
        "dt_last_s": round((end_us - t_last) / 1e6, 3) if end_us else None,
    }


def bucket_of(rate: float) -> str:
    """30Hz 下真实速率被量化到 30 的整数分频附近，报档位比报两位小数抗噪。"""
    if rate >= 25:
        return "30"
    if rate >= 12:
        return "15"
    if rate >= 8:
        return "10"
    return "<10"


def classify(rc, pres, end_us, residue=False, fatal=None, import_fail=False, log_size=0):
    """按方案 §C 的判定表分类。顺序即优先级。"""
    fatal = fatal or []
    if log_size == 0 or (not pres and rc == 0 and not fatal):
        if log_size == 0:
            return "INVALID_NO_LOG"
    dt_last = (end_us - pres[-1][0]) / 1e6 if (pres and end_us) else None

    if rc == 124 and pres and dt_last is not None and dt_last <= 2:
        return "VALID_TIMEOUT"
    if rc == 124 and not pres:
        return "INVALID_NO_RENDER"
    if rc == 124 and pres and dt_last is not None and dt_last > 5:
        return "HANG_WITH_RESIDUE" if residue else "HANG"
    if rc == 124 and residue:
        return "HANG_WITH_RESIDUE"
    if rc in (137, 143):
        # 137/143 = 我们自己的看门狗在 grace 之后强杀。这里要分开看：
        # 呈现早就停了（距结束 >5s）说明是卡死被收尸；还在正常呈现却不肯退出才是 KILLED。
        if pres and dt_last is not None and dt_last > 5:
            return "HANG_WITH_RESIDUE" if residue else "HANG"
        return "KILLED"
    if rc != 0 and not pres:
        if any(site == ASSERT_SITE for _, site in fatal):
            return "EARLY_ASSERT"
        return "STARTUP_FAIL"
    if rc != 0 and pres:
        return "CRASH_MIDRUN"
    if rc == 0:
        return "EARLY_EXIT"          # 30 秒内自己退出 = 没跑起来
    return "STARTUP_FAIL"


def analyse(stderr_ts: Path, log: Path, rc: int, b0: int = 0, end_us: int | None = None,
            residue: bool = False) -> dict:
    events = parse_stderr_ts(stderr_ts)
    log_bytes = parse_log_bytes(log, b0)
    pres = present_events(events)
    fatal, import_fail = failures(events)
    m = metrics(pres, end_us if end_us is not None else (events[-1][0] if events else 0))
    cls = classify(rc, pres, end_us if end_us is not None else (events[-1][0] if events else 0),
                   residue=residue, fatal=fatal, import_fail=import_fail,
                   log_size=len(log_bytes))
    out = {"class": cls, "present_events": len(pres), "fatal_lines": len(fatal)}
    if m:
        out.update(m)
    return out


def cmd_parse(args) -> int:
    res = analyse(Path(args.stderr_ts), Path(args.log), args.rc, b0=args.b0,
                  end_us=args.end_us, residue=args.residue)
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0


FIXTURE_DIR = Path(__file__).resolve().parent.parent / "tests" / "bench_fixtures"

# 自检要比对的字段（数值比较带容差）
COMPARE_FIELDS = ("class", "c_last", "F", "bucket")
NUMERIC_FIELDS = {"R_total": 0.6, "R_median": 0.6, "R_MAD": 1.0}


def cmd_selftest(args) -> int:
    cases = sorted(p for p in FIXTURE_DIR.glob("*.expected.json"))
    if not cases:
        print(f"没有 fixture：{FIXTURE_DIR}", file=sys.stderr)
        return 2

    passed = failed = 0
    for exp_path in cases:
        name = exp_path.name[: -len(".expected.json")]
        exp = json.loads(exp_path.read_text(encoding="utf-8"))
        got = analyse(
            FIXTURE_DIR / f"{name}.stderr.txt",
            FIXTURE_DIR / f"{name}.log",
            exp["rc"],
            b0=exp.get("b0", 0),
            end_us=exp.get("end_us"),
            residue=exp.get("residue", False),
        )
        problems = []
        for field in COMPARE_FIELDS:
            if field in exp["expect"] and got.get(field) != exp["expect"][field]:
                problems.append(f"{field}: 期望 {exp['expect'][field]!r} 实得 {got.get(field)!r}")
        for field, tol in NUMERIC_FIELDS.items():
            if field in exp["expect"]:
                want = exp["expect"][field]
                have = got.get(field)
                if have is None or abs(have - want) > tol:
                    problems.append(f"{field}: 期望 {want}±{tol} 实得 {have}")
        if problems:
            failed += 1
            print(f"[FAIL] {name}: {got.get('class')}")
            for p in problems:
                print(f"       {p}")
            if args.verbose:
                print(f"       got={json.dumps(got, ensure_ascii=False)}")
        else:
            passed += 1
            if args.verbose:
                print(f"[PASS] {name}: {got.get('class')} {got.get('bucket', '-')}"
                      f" c_last={got.get('c_last')}")

    print(f"{passed + failed} fixtures, {passed} PASS, {failed} FAIL")
    return 0 if failed == 0 else 1


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="运行时基准的解析/分类内核")
    sub = ap.add_subparsers(dest="cmd", required=True)

    st = sub.add_parser("selftest", help="用 tests/bench_fixtures 验证解析与分类")
    st.add_argument("--verbose", action="store_true")
    st.set_defaults(func=cmd_selftest)

    ps = sub.add_parser("parse", help="解析一次运行（调试用）")
    ps.add_argument("stderr_ts")
    ps.add_argument("--log", default="xbgtasix.log")
    ps.add_argument("--rc", type=int, required=True)
    ps.add_argument("--b0", type=int, default=0)
    ps.add_argument("--end-us", type=int)
    ps.add_argument("--residue", action="store_true")
    ps.set_defaults(func=cmd_parse)

    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
