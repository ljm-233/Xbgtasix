#!/usr/bin/env python3
"""bench.py —— 运行时基准：解析/分类内核 + 真跑 + 指纹对比（issue #2 的 MVP 第 1–5 步）。

设计要点（详见 relay 里 bench-plan 的方案）：

  * 主指标不是 fps，而是"有效呈现窗口内的呈现间隔率"：
        R = (c_last - 1) / (t(c_last) - t(c=1))
    窗口两端都是事件，所以分母不含启动时间、帧计数也没有 ±119 的量化误差。
  * consecutive=N 是连击数（Present 失败即归零），不是累计帧数。中途归零过
    （日志里 c 出现回退）的跑只统计**最后一段连击**，并标 present_reset。
  * 只有 VALID_TIMEOUT 进统计，其余一律不进，避免"看起来像结果"。
  * 这套东西不承诺任何性能目标：env_hash 不同的两次跑直接判 NOT_COMPARABLE。

stderr.txt 的格式：每行 `<单调时钟微秒> <原文>`。之所以用外部打时间戳，是因为
shim 的 logf 已经把每行同时写到 stderr 并 flush —— 零侵入就能拿到时间。

用法：
    python3 tools/bench.py selftest [--verbose]
    python3 tools/bench.py parse <stderr.ts> --rc 124 [--log L] [--b0 N] [--b1 N] [--end-us N]
    python3 tools/bench.py run [--tag T] [--seconds 30] [--runs 5] [--cache cold|warm] [--dry-run]
    python3 tools/bench.py envdiff <runA> <runB>
    python3 tools/bench.py compare --baseline TAG --candidate TAG
    python3 tools/bench.py compare --tag TAG            # A/A 自比（噪声底）

退出码（与仓库其它脚本一致）：0 通过 / 1 判定失败 / 2 缺前置。
"""

from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
import os
import re
import shutil
import shlex
import signal
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BENCH_DIR = ROOT / "bench"
RUNS_DIR = BENCH_DIR / "runs"
INDEX_TSV = BENCH_DIR / "index.tsv"
LOCK_FILE = BENCH_DIR / ".lock"
FIXTURE_DIR = ROOT / "tests" / "bench_fixtures"

SHIMS = ("AcpHal", "chad", "d3d12_xs", "xapu", "XCRDAPI", "xgameruntime", "xg_xs", "xmem")
EXE = "game_scarlett_master.exe"

# ---------------------------------------------------------------- 输出着色
# 只在终端上上色；重定向到文件/管道时保持纯文本（避免日志里塞 ANSI 码）。
# 上色规则：**只要是终端就上色**，不需要任何开关。
# 不认 NO_COLOR：本机的 NO_COLOR=1 是上游环境塞进来的（agent shell 里也是 1），
# 按它走会让着色功能对使用者完全不可见 —— 那等于没有这个功能。
# 真要关闭：XBGTASIX_NO_COLOR=1。要强制（例如管道里也不要无色）：CLICOLOR_FORCE=1。
_FORCE_COLOR = os.environ.get("CLICOLOR_FORCE") == "1"


def _color_enabled_on(stream) -> bool:
    """按"这条流自己"判，不按 stdout 判。

    以前用 `sys.stdout.isatty()` 决定一切：`bench.py > out.txt` 而 stderr 仍是终端时
    错误行就没有颜色；反过来 `bench.py | tee` 而 stderr 是终端时，颜色码会跟着
    err=True 的行进到管道/文件里。逐流判断两个方向都对。
    """
    if _FORCE_COLOR:
        return True
    if os.environ.get("XBGTASIX_NO_COLOR"):
        return False
    try:
        return bool(stream.isatty())
    except (AttributeError, ValueError, OSError):
        return False


_C = {
    "red": "\033[31m", "green": "\033[32m", "yellow": "\033[33m",
    "blue": "\033[34m", "magenta": "\033[35m", "cyan": "\033[36m",
    "dim": "\033[2m", "bold": "\033[1m", "reset": "\033[0m",
}
_VERDICT_COLOR = {
    "VALID_TIMEOUT": "green", "WITHIN_NOISE": "green", "PASS": "green",
    "SIGNIFICANT_WORSE": "red", "FAIL": "red", "HANG": "red",
    "HANG_WITH_RESIDUE": "red", "CRASH_MIDRUN": "red", "STARTUP_FAIL": "red",
    "EARLY_ASSERT": "red",
    "NOT_COMPARABLE": "yellow", "INSUFFICIENT_RUNS": "yellow",
    "KILLED": "yellow", "EARLY_EXIT": "yellow",
    "INVALID_NO_RENDER": "yellow", "INVALID_NO_LOG": "yellow",
    "INVALID_SHORT_WINDOW": "yellow",
}


def paint(text: str, stream=None) -> str:
    """按关键词给一行上色：状态词优先，其次 == 标题行整体加粗。"""
    if not _color_enabled_on(sys.stdout if stream is None else stream):
        return text
    for word, color in _VERDICT_COLOR.items():
        if word in text:
            return f"{_C[color]}{text}{_C['reset']}"
    if text.startswith("=="):
        return f"{_C['bold']}{_C['cyan']}{text}{_C['reset']}"
    if text.strip().startswith("!!"):
        return f"{_C['red']}{text}{_C['reset']}"
    return text


def emit(text: str = "", *, err: bool = False) -> None:
    stream = sys.stderr if err else sys.stdout
    print(paint(text, stream), file=stream)


PRESENT_RE = re.compile(r"DXGI Present consecutive=(\d+) size=(\d+)x(\d+) format=(\d+)")
FATAL_RE = re.compile(r"FATAL 异常 (0x[0-9A-Fa-f]+) at (\S+)")
ECML_RE = re.compile(r"ExecuteCommandLists")
FRAME_INTERVAL_RE = re.compile(r"SetFrameIntervalX interval=(\d+)")
ASSERT_SITE = "game_scarlett_master.exe+0x5925915"   # IGameInput 断言，隔离模式典型死点

# 一轮日志里可能出现多进程行粘连（logf 的 fwrite 与换行是两次调用、且在锁外）。
# 只有一行里出现 >=2 个 [模块] 前缀时才切开，每段沿用同一个时间戳（误差 <= 一次 write）。
GLUE_RE = re.compile(r"(?=\[(?:d3d12_xs|xbgtasix|xmem|xgameruntime|console-hw|xcrdapi|"
                     r"sysui|trace|rewrite|host_stall|fstrace|drives|state|mem)\] )")

# 分类：只有 VALID_TIMEOUT 可以进统计（顺序仅用于文档，判定逻辑见 classify()）
CLASSES = (
    "INVALID_NO_LOG",
    "INVALID_NO_RENDER",
    "INVALID_SHORT_WINDOW",
    "EARLY_ASSERT",
    "STARTUP_FAIL",
    "HANG_WITH_RESIDUE",
    "KILLED",
    "HANG",
    "CRASH_MIDRUN",
    "EARLY_EXIT",
    "VALID_TIMEOUT",
)

# 指纹里"同机重复跑会自然变化"的路径：envdiff / env_hash 都跳过它们。
VOLATILE_PATHS = {
    "run.run_id", "run.index", "run.started_utc", "run.wall_s",
    "run.watchdog", "run.rc", "run.cmd_file",
    "run.log.inode", "run.log.size", "run.log.mtime", "run.log.b0", "run.log.b1",
    "gpu.sm_clock_mhz", "gpu.mem_clock_mhz", "gpu.temp_c", "gpu.power_w",
    "gpu.pstate", "gpu.util_pct", "gpu.throttle_mask", "gpu.throttle_active",
    "cache.layer2.files", "cache.layer2.bytes", "cache.layer2.mtime",
    "cache.layer2.sha256", "cache.observed", "cache.layer2_before", "cache.layer2_after",
    "disk.free_bytes",
    "staged_ok", "dlls.staged_mismatch", "wine.wineserver_pids",
}


# ---------------------------------------------------------------------------
# 解析
# ---------------------------------------------------------------------------
def _deglue(line: str):
    parts = [p for p in GLUE_RE.split(line) if p]
    return parts if len(parts) > 1 else [line]


def parse_stderr_ts(path: Path):
    """读 `<t_us> <line>` 形式的文件，返回 [(t_us, line)]。末尾半行忽略。"""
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
            t_us = int(head)
            for part in _deglue(rest.rstrip("\n")):
                out.append((t_us, part))
    return out


def _at_line_start(path: Path, b0: int) -> bool:
    """b0 是否是行首。日志是整行追加的，正常情况恒真；为假说明偏移给错了。"""
    if b0 <= 0 or not path.exists():
        return True
    with path.open("rb") as fh:
        fh.seek(b0 - 1)
        return fh.read(1) in (b"\n", b"")


def log_scan(path: Path, b0: int = 0, b1: int | None = None, max_bytes: int = 512 << 20):
    """按字节区间扫日志：present 行数、最后一条 c、ExecuteCommandLists 次数、帧间隔声明。

    分段读（不 read_bytes 整个文件），避免日志被撑大时把内存打爆。
    """
    res = {"present_lines": 0, "c_last": None, "ecml": 0, "frame_interval_us": None,
           "bytes": 0, "truncated": False}
    if not path.exists():
        return res
    size = path.stat().st_size
    stop = size if b1 is None else min(b1, size)
    if b0 >= stop:
        return res
    skip_first = not _at_line_start(path, b0)
    buf = b""
    got = 0
    with path.open("rb") as fh:
        fh.seek(b0)
        while True:
            chunk = fh.read(min(1 << 20, stop - fh.tell()))
            if not chunk:
                break
            got += len(chunk)
            buf += chunk
            *lines, buf = buf.split(b"\n")
            if skip_first and lines:
                lines = lines[1:]
                skip_first = False
            for ln in lines:
                _scan_line(ln, res)
            if got >= max_bytes:
                res["truncated"] = True
                break
        # buf 里剩下的永远是"没有换行结尾的半行"：按方案不参与统计，直接丢
    res["bytes"] = got
    return res


def _scan_line(ln: bytes, res: dict):
    if not ln:
        return
    text = ln.decode("utf-8", "replace")
    m = PRESENT_RE.search(text)
    if m:
        res["present_lines"] += 1
        res["c_last"] = int(m.group(1))
    if ECML_RE.search(text):
        res["ecml"] += 1
    m = FRAME_INTERVAL_RE.search(text)
    if m:
        res["frame_interval_us"] = int(m.group(1))


def present_events(events):
    """从带时间戳的行里取出 Present 事件：(t_us, consecutive, w, h, fmt)。"""
    out = []
    for t_us, line in events:
        m = PRESENT_RE.search(line)
        if m:
            out.append((t_us, int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4))))
    return out


def failures(events):
    """收集崩溃线索：FATAL 行与导入失败码（大小写都认）。"""
    fatal = []
    import_fail = False
    for _, line in events:
        m = FATAL_RE.search(line)
        if m:
            fatal.append((m.group(1), m.group(2)))
        if re.search(r"0xc0000135", line, re.IGNORECASE):
            import_fail = True
    return fatal, import_fail


def split_streaks(pres):
    """按 c 回退切成连击段。回退 = Present 失败把 consecutive 归零过。"""
    if not pres:
        return [], 0
    segs, cur = [], [pres[0]]
    for prev, cur_ev in zip(pres, pres[1:]):
        if cur_ev[1] < prev[1]:                   # c 变小：归零了
            segs.append(cur)
            cur = [cur_ev]
        else:
            cur.append(cur_ev)
    segs.append(cur)
    return segs, len(segs) - 1


def metrics(pres, end_us):
    """窗口指标。窗口不成立（<2 条 Present 行 / 连击段太短 / W<3s）时返回 None。"""
    if len(pres) < 2:
        return None
    t_first, c_first = pres[0][0], pres[0][1]
    t_last, c_last = pres[-1][0], pres[-1][1]
    if c_last <= c_first or t_last <= t_first:
        return None
    window_us = t_last - t_first
    if window_us < 3_000_000:                     # 方案：W<3s 直接判无效
        return None
    frames = c_last - c_first                     # 首末两条 Present 行之间真实发生的帧数
    rate = frames / (window_us / 1_000_000)

    # 相邻 120 分频行之间恰好 120 帧，分母精确 —— 中位数与 MAD 描述稳态与抖动
    rates = []
    for (t0, c0, *_), (t1, c1, *_) in zip(pres, pres[1:]):
        gap = c1 - c0
        if gap == 120 and t1 > t0:
            rates.append(gap / ((t1 - t0) / 1_000_000))
    med = statistics.median(rates) if rates else rate
    mad = statistics.median([abs(r - med) for r in rates]) if rates else 0.0

    # 首末段单独算：第一段是 c=1 -> c=120，只有 **119** 帧，进不了上面那个
    # "恰好 120 帧" 的分母；可它偏偏是预热最明显的一段（着色器编译/升频都在这儿），
    # 所以按实际帧数算成 R_first，作为 degraded 的 warmup_not_settled 依据。
    def _seg_rate(a, b):
        dt = (b[0] - a[0]) / 1_000_000
        gap = b[1] - a[1]
        return gap / dt if dt > 0 and gap > 0 else None

    r_first = _seg_rate(pres[0], pres[1])
    r_last = _seg_rate(pres[-2], pres[-1])
    first_seg_s = (pres[1][0] - pres[0][0]) / 1_000_000 if len(pres) > 1 else None

    return {
        "c_first": c_first,
        "c_last": c_last,
        "F": frames,
        "W_s": round(window_us / 1e6, 3),
        "R_total": round(rate, 2),
        "R_median": round(med, 2),
        "R_MAD": round(mad, 2),
        "R_intervals": len(rates),
        "R_first": round(r_first, 2) if r_first else None,
        "R_last": round(r_last, 2) if r_last else None,
        "t_first_seg_s": round(first_seg_s, 3) if first_seg_s else None,
        "bucket": bucket_of(med),
        "dt_last_s": round((end_us - t_last) / 1e6, 3) if end_us else None,
    }


def bucket_of(rate: float) -> str:
    """30Hz（interval=33333）下真实速率被量化到 30 的整数分频附近，
    报档位比报两位小数抗噪。>33 单独一档：那意味着游戏改了节奏或丢帧没被算进来。"""
    if rate > 33:
        return ">30"
    if rate >= 25:
        return "30"
    if rate >= 12:
        return "15"
    if rate >= 8:
        return "10"
    return "<10"


PSO62_REUSE_RE = re.compile(r"槽62 .*复用上一个 PSO")


def degraded_reasons(res: dict, cache_written: bool = False) -> list[str]:
    """把"这次跑的数字不可用于 A/B"的理由全列出来（空 = 可用于对比）。

    只收**可观测**的东西。特别地：**不用**"槽62 复用上一个 PSO"的次数 ——
    那是图形字节码被塞进 compute PSO 槽时的正确性兜底（part03_queue_device.inc:1250），
    每次跑启动阶段都会命中，拿它当降级信号会把 100% 的跑判成 degraded。
    它的次数只作为 pso62_reuse 记录，不参与判定。
    """
    why = []
    if res.get("resets"):
        why.append("present_reset")
    if res.get("sources_agree") is False:
        why.append("log_stderr_mismatch")
    if res.get("log_scan_truncated"):
        why.append("log_scan_truncated")
    # 预热判据：光"首段比中位数慢"不够 —— 实测首次 Present 之后速率会从 24 爬到 48，
    # 但中位数（48）已经落在稳态上，这种跑完全可比，判 degraded 就是误伤。
    # 只有下面两种才算真没安定：
    #   a) 到窗口末尾还在爬（R_last > 1.3*R_median）；
    #   b) 预热段自己就吃掉窗口的 60% 以上。
    r_first, r_med, r_last = res.get("R_first"), res.get("R_median"), res.get("R_last")
    if r_first and r_med and r_first < 0.6 * r_med:
        seg, win = res.get("t_first_seg_s"), res.get("W_s")
        still_ramping = r_last is not None and r_last > 1.3 * r_med
        mostly_warmup = bool(seg and win and seg / win > 0.6)
        if still_ramping or mostly_warmup:
            why.append("warmup_not_settled")
    if cache_written:
        why.append("cache_written")           # 这次跑写了新缓存 -> 下一次的底不一样了
    if res.get("gpu_throttle"):
        why.append("gpu_throttle")
    return why


def classify(rc, pres, end_us, residue=False, fatal=None, import_fail=False, log_size=0):
    """按方案 §C 的判定表分类。残留进程优先级最高（规则 b）。"""
    fatal = fatal or []
    if log_size == 0 and not pres:
        return "INVALID_NO_LOG"
    if residue:
        return "HANG_WITH_RESIDUE"
    dt_last = (end_us - pres[-1][0]) / 1e6 if (pres and end_us) else None

    if rc == 124:
        if not pres:
            return "INVALID_NO_RENDER"
        if dt_last is None:
            return "HANG"
        if dt_last <= 2:
            return "VALID_TIMEOUT"
        return "HANG"                     # 2~5s 灰区按保守判：不放进统计
    if rc in (137, 143):
        # 我们自己的看门狗/timeout 在 grace 之后强杀。呈现早停 = 卡死被收尸；
        # 还在正常呈现却不肯退出 = KILLED。
        if pres and dt_last is not None and dt_last > 5:
            return "HANG"
        return "KILLED"
    if rc != 0 and not pres:
        if any(site == ASSERT_SITE for _, site in fatal):
            return "EARLY_ASSERT"
        return "STARTUP_FAIL"
    if rc != 0 and pres:
        return "CRASH_MIDRUN"
    if rc == 0:
        return "EARLY_EXIT"               # 限时内自己退出 = 没跑起来
    return "STARTUP_FAIL"


def analyse(stderr_ts: Path, log: Path, rc: int, b0: int = 0, b1: int | None = None,
            end_us: int | None = None, residue: bool = False, t0_us: int | None = None,
            cache_written: bool = False, gpu_throttle: bool = False) -> dict:
    events = parse_stderr_ts(stderr_ts)
    scan = log_scan(log, b0, b1)
    pres_all = present_events(events)
    segs, resets = split_streaks(pres_all)
    pres = segs[-1] if segs else []        # 只统计最后一段连击（归零过的话前面不算）
    fatal, import_fail = failures(events)

    if end_us is None:                     # 调用方没给结束时刻：退化成"最后一行"，并标出来
        end_us = events[-1][0] if events else 0
        end_src = "last_event"
    else:
        end_src = "runner"

    m = metrics(pres, end_us)
    # log_size 只算"本次跑写进日志的字节数"（b0 之后的窗口），不是整个文件
    cls = classify(rc, pres, end_us, residue=residue, fatal=fatal,
                   import_fail=import_fail, log_size=scan["bytes"])
    if cls == "VALID_TIMEOUT" and m is None:
        cls = "INVALID_SHORT_WINDOW"       # 有呈现但窗口不成立：不许冒充有效跑

    first_us = pres_all[0][0] if pres_all else None
    out = {
        "class": cls,
        "first_present_s": round((first_us - t0_us) / 1e6, 3)
        if (first_us is not None and t0_us) else None,
        "pso62_reuse": sum(1 for _, ln in events if PSO62_REUSE_RE.search(ln)),
        "gpu_throttle": gpu_throttle,
        "cache_written": cache_written,
        "present_events": len(pres_all),
        "present_reset": resets > 0,
        "resets": resets,
        "fatal_lines": len(fatal),
        "import_fail": import_fail,
        "log_present_lines": scan["present_lines"],
        "log_c_last": scan["c_last"],
        "ecml": scan["ecml"],
        "frame_interval_us": scan["frame_interval_us"],
        "log_scan_truncated": scan["truncated"],
        "sources_agree": (scan["c_last"] is None and not pres_all) or
                         (bool(pres_all) and scan["c_last"] == pres_all[-1][1]),
        "dt_last_source": end_src,
        "rc": rc,
    }
    if m:
        out.update(m)
    reasons = degraded_reasons(out, cache_written=cache_written)
    out["degraded"] = bool(reasons)
    out["degraded_reasons"] = reasons
    return out


# ---------------------------------------------------------------------------
# 自检
# ---------------------------------------------------------------------------
COMPARE_FIELDS = ("class", "c_last", "F", "bucket", "present_events", "resets",
                  "log_present_lines", "log_c_last", "sources_agree",
                  "degraded", "degraded_reasons", "pso62_reuse", "cache_written")
NUMERIC_FIELDS = {"R_total": 0.6, "R_median": 0.6, "R_MAD": 1.0, "W_s": 0.01,
                  "dt_last_s": 0.01, "R_first": 0.6, "first_present_s": 0.01}
UNIT_CHECKS = 0


def _selftest_units() -> list[str]:
    """不依赖 fixture 的小断言：判定的边界行为。"""
    bad = []

    def ck(name, cond):
        global UNIT_CHECKS
        UNIT_CHECKS += 1
        if not cond:
            bad.append(name)

    # 残留优先于一切
    ck("residue>VALID", classify(124, [(0, 1, 1, 1, 28), (4_000_000, 120, 1, 1, 28)],
                                 4_100_000, residue=True) == "HANG_WITH_RESIDUE")
    # 2~5s 灰区不许判有效
    ck("grey->HANG", classify(124, [(0, 1, 1, 1, 28), (4_000_000, 120, 1, 1, 28)],
                              7_000_000) == "HANG")
    # 大小写不同的导入失败码也要认出来
    f, imp = failures([(0, "warn 0xc0000135 x")])
    ck("import_fail_ci", imp)
    f, imp = failures([(0, "FATAL 异常 0xC000001D at game_scarlett_master.exe+0x5925915")])
    ck("fatal_parse", f and f[0][1] == ASSERT_SITE)
    # 连击回退要切段
    segs, resets = split_streaks([(0, 1, 0, 0, 0), (1, 120, 0, 0, 0), (2, 1, 0, 0, 0),
                                  (3, 120, 0, 0, 0)])
    ck("streaks", resets == 1 and len(segs) == 2)
    # 30Hz 档位 + >30 档位
    ck("bucket30", bucket_of(29.97) == "30")
    ck("bucket>30", bucket_of(42.0) == ">30")
    ck("bucket15", bucket_of(14.9) == "15")
    # 行粘连要切开，切完还要能认出 Present
    parts = _deglue("[xmem] a[d3d12_xs] DXGI Present consecutive=120 size=1x1 format=28")
    ck("deglue", len(parts) == 2 and any(PRESENT_RE.search(p) for p in parts))
    # degraded：只认可观测信号；"槽62 复用"单凭自己**不许**降级
    clean = {"resets": 0, "sources_agree": True, "log_scan_truncated": False,
             "R_first": 30.0, "R_median": 30.0, "R_last": 30.0,
             "t_first_seg_s": 4.0, "W_s": 20.0, "pso62_reuse": 0}
    ck("deg_clean", degraded_reasons(clean) == [])
    ck("deg_reset", "present_reset" in degraded_reasons({**clean, "resets": 1}))
    ck("deg_warmup_ramp", "warmup_not_settled" in degraded_reasons(
        {**clean, "R_first": 15.0, "R_last": 60.0}))
    ck("deg_warmup_long", "warmup_not_settled" in degraded_reasons(
        {**clean, "R_first": 15.0, "t_first_seg_s": 8.0, "W_s": 12.0}))
    # 首段慢但窗口末段已稳态、预热只占 28%：不判降级（真机上就是这种形状）
    ck("deg_warmup_ok", degraded_reasons(
        {**clean, "R_first": 24.33, "R_median": 48.0, "R_last": 48.73,
         "t_first_seg_s": 4.89, "W_s": 17.47}) == [])
    ck("deg_cache", "cache_written" in degraded_reasons(clean, cache_written=True))
    ck("deg_throttle", "gpu_throttle" in degraded_reasons({**clean, "gpu_throttle": True}))
    ck("deg_mismatch",
       "log_stderr_mismatch" in degraded_reasons({**clean, "sources_agree": False}))
    ck("deg_pso62_ignored", degraded_reasons({**clean, "pso62_reuse": 99}) == [])

    # 字节窗口：b0 恰好落在行中间时要丢掉那半行，落在行首时不能丢
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        f = Path(td) / "l.log"
        line = "[d3d12_xs] DXGI Present consecutive=120 size=1x1 format=28\n"
        f.write_bytes(line.encode() * 3)
        ck("scan_all", log_scan(f)["present_lines"] == 3)
        ck("scan_line_start", log_scan(f, b0=len(line))["present_lines"] == 2)
        ck("scan_mid_line", log_scan(f, b0=len(line) - 3)["present_lines"] == 2)
        ck("scan_partial_tail", log_scan(f, b1=len(line) * 2 - 5)["present_lines"] == 1)
    return bad


def cmd_selftest(args) -> int:
    cases = sorted(FIXTURE_DIR.glob("*.expected.json"))
    if not cases:
        emit(f"没有 fixture：{FIXTURE_DIR}", err=True)
        return 2

    passed = failed = 0
    for exp_path in cases:
        name = exp_path.name[: -len(".expected.json")]
        exp = json.loads(exp_path.read_text(encoding="utf-8"))
        # 日志样本用 .log.txt 而不是 .log：*.log 被 .gitignore 挡掉，
        # 而 fixture 必须入库，否则 CI 上根本没有这些文件（8 个老 fixture 就是这么丢的）
        log_path = FIXTURE_DIR / f"{name}.log.txt"
        if not log_path.exists():
            log_path = FIXTURE_DIR / f"{name}.log"
        got = analyse(
            FIXTURE_DIR / f"{name}.stderr.txt",
            log_path,
            exp["rc"],
            b0=exp.get("b0", 0),
            b1=exp.get("b1"),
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
            emit(f"[FAIL] {name}: {got.get('class')}")
            for p in problems:
                emit(f"       {p}")
            if args.verbose:
                emit(f"       got={json.dumps(got, ensure_ascii=False)}")
        else:
            passed += 1
            if args.verbose:
                emit(f"[PASS] {name}: {got.get('class')} {got.get('bucket', '-')}"
                      f" c_last={got.get('c_last')}")

    bad = _selftest_units()
    for name in bad:
        emit(f"[FAIL] unit:{name}")
    if args.verbose and not bad:
        emit(f"[PASS] unit: {UNIT_CHECKS} 条边界断言")

    total = passed + failed
    units = "OK" if not bad else f"{len(bad)} FAIL"
    emit(f"{total} fixtures, {passed} PASS, {failed} FAIL | units {units}")
    return 0 if failed == 0 and not bad else 1


# ---------------------------------------------------------------------------
# 环境指纹
# ---------------------------------------------------------------------------
def sha256_file(path: Path, limit: int | None = None) -> str:
    h = hashlib.sha256()
    try:
        with path.open("rb") as fh:
            left = limit
            while True:
                n = 1 << 20 if left is None else min(1 << 20, left)
                if n <= 0:
                    break
                b = fh.read(n)
                if not b:
                    break
                h.update(b)
                if left is not None:
                    left -= len(b)
    except OSError:
        return "missing"
    return h.hexdigest()


def _run(argv, timeout=15, env=None):
    try:
        r = subprocess.run(argv, capture_output=True, text=True, timeout=timeout, env=env)
        return (r.stdout or "").strip(), r.returncode
    except (OSError, subprocess.SubprocessError):
        return "", -1


def _first_line(text: str) -> str:
    for ln in text.splitlines():
        if ln.strip():
            return ln.strip()
    return ""


def _grep_version(path: Path, name: str) -> str:
    """从二进制里捞版本串；捞不到就返回空，指纹里用 sha 兜底。"""
    if not path.exists():
        return ""
    try:
        blob = path.read_bytes()[:8 << 20]
    except OSError:
        return ""
    pat = re.compile((name + r"[^0-9]{0,8}(v?[0-9]+\.[0-9]+(?:\.[0-9]+)?)").encode(), re.IGNORECASE)
    m = pat.search(blob)
    return m.group(1).decode() if m else ""


def _nvidia_smi(fields: str) -> str:
    out, rc = _run(["nvidia-smi", f"--query-gpu={fields}", "--format=csv,noheader"], timeout=10)
    return _first_line(out) if rc == 0 else ""


def _gpu_info() -> dict:
    info = {"name": "", "driver": "", "sm_clock_mhz": None, "mem_clock_mhz": None,
            "pstate": "", "temp_c": None, "power_w": None, "util_pct": None,
            "throttle_mask": None, "throttle_active": None}
    line = _nvidia_smi("name,driver_version")
    if line:
        parts = [p.strip() for p in line.split(",")]
        info["name"], info["driver"] = parts[0], parts[1] if len(parts) > 1 else ""
        perf = _nvidia_smi("clocks.sm,clocks.mem,pstate,temperature.gpu,power.draw,utilization.gpu")
        if perf:
            p = [x.strip() for x in perf.split(",")]
            def num(s):
                m = re.match(r"([0-9.]+)", s or "")
                return float(m.group(1)) if m else None
            if len(p) >= 6:
                info.update({"sm_clock_mhz": num(p[0]), "mem_clock_mhz": num(p[1]),
                             "pstate": p[2], "temp_c": num(p[3]), "power_w": num(p[4]),
                             "util_pct": num(p[5])})
        thr = _nvidia_smi("clocks_throttle_reasons.active")
        if thr.startswith("0x"):
            mask = int(thr, 16)
            info["throttle_mask"] = thr
            # bit 0x400 = GpuIdle（闲时掉频是正常的），其余位才算真降频
            info["throttle_active"] = bool(mask & ~0x400)
        return info
    # 没 nvidia-smi：读 sysfs，只拿 vendor:device（名字不求）
    for card in sorted(Path("/sys/class/drm").glob("card[0-9]*/device")):
        try:
            v = (card / "vendor").read_text().strip()
            d = (card / "device").read_text().strip()
        except OSError:
            continue
        info["name"] = f"{v}:{d}"
        break
    return info


def _display_info() -> dict:
    info = {"display": os.environ.get("DISPLAY", ""), "mode": "", "refresh_hz": None,
            "wayland": os.environ.get("WAYLAND_DISPLAY", ""),
            "session": os.environ.get("XDG_SESSION_TYPE", "")}
    out, rc = _run(["xrandr", "--current"], timeout=10)
    if rc == 0:
        for ln in out.splitlines():
            m = re.search(r"^\s+(\d+x\d+)\s+([0-9.]+)\*", ln)
            if m:
                info["mode"] = m.group(1)
                info["refresh_hz"] = float(m.group(2))
                break
    return info


def _host_info() -> dict:
    cpu, mem = "", None
    try:
        for ln in Path("/proc/cpuinfo").read_text(errors="replace").splitlines():
            if ln.startswith("model name"):
                cpu = ln.split(":", 1)[1].strip()
                break
        for ln in Path("/proc/meminfo").read_text().splitlines():
            if ln.startswith("MemTotal"):
                mem = round(int(ln.split()[1]) / 1024 / 1024, 1)
                break
    except OSError:
        pass
    gov = ""
    try:
        gov = Path("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor").read_text().strip()
    except OSError:
        pass
    u = os.uname()
    return {"kernel": u.release, "distro": u.nodename, "cpu": cpu,
            "cpus": os.cpu_count(), "mem_total_gb": mem, "governor": gov}


def _proton_env(proton_dir: Path) -> dict:
    ver = ""
    for cand in (proton_dir.parent / "version", proton_dir / "version"):
        if cand.exists():
            try:
                ver = cand.read_text().strip()
                break
            except OSError:
                pass
    wine = proton_dir / "bin" / "wine"
    wver, _ = _run([str(wine), "--version"], timeout=20) if wine.exists() else ("", -1)
    vkd = proton_dir / "lib/wine/vkd3d-proton/x86_64-windows/d3d12.dll"
    dxvk = proton_dir / "lib/wine/dxvk/x86_64-windows/dxgi.dll"
    vkd_sha, dxvk_sha = sha256_file(vkd), sha256_file(dxvk)
    return {
        "proton_dir": str(proton_dir),
        "proton_version": ver,
        "wine_path": str(wine),
        "wine_version": wver,
        "winedllpath": os.environ.get("BENCH_WINEDLLPATH", ""),
        "winedlloverrides": "dxgi=n;d3d11=n;d3d10core=n;d3d12=n;d3d12core=n",
        # 捞不到版本串就用 sha 前 12 位兜底：字段永不为空，也就不会被当成"没记"
        "vkd3d": {"version": _grep_version(vkd, "vkd3d") or f"sha:{vkd_sha[:12]}",
                  "sha256": vkd_sha},
        "dxvk": {"version": _grep_version(dxvk, "dxvk") or f"sha:{dxvk_sha[:12]}",
                 "sha256": dxvk_sha},
        "wineserver_pids": [],
    }


def _git_info() -> dict:
    sha, _ = _run(["git", "-C", str(ROOT), "rev-parse", "HEAD"], timeout=10)
    branch, _ = _run(["git", "-C", str(ROOT), "rev-parse", "--abbrev-ref", "HEAD"], timeout=10)
    dirty, _ = _run(["git", "-C", str(ROOT), "status", "--porcelain"], timeout=15)
    files = [l for l in dirty.splitlines() if l.strip()]
    return {"sha": sha, "branch": branch, "dirty": bool(files),
            "dirty_files": len(files)}


def _dlls_info(dll_dir: Path, pkg: Path) -> dict:
    build = {s: sha256_file(dll_dir / f"{s}.dll") for s in SHIMS}
    staged = {s: sha256_file(pkg / f"{s}.dll") for s in SHIMS}
    return {"build": build, "staged": staged,
            "staged_mismatch": sorted(k for k in SHIMS if build[k] != staged[k])}


def _dir_stat(path: Path) -> dict:
    files = size = 0
    mtime = None
    if path.is_dir():
        for p in path.rglob("*"):
            if p.is_file():
                files += 1
                try:
                    st = p.stat()
                    size += st.st_size
                    mtime = max(mtime or 0, st.st_mtime)
                except OSError:
                    pass
    return {"path": str(path), "files": files, "bytes": size,
            "mtime": round(mtime, 3) if mtime else None}


VKD3D_CACHE_FILES = ("vkd3d-proton.cache", "vkd3d-proton.cache.write")


def _nvidia_caches() -> dict:
    """N 卡两个缓存目录的现场。**只观察，不进 env_hash**：

      * ~/.cache/nvidia/GLCache 是 OpenGL 的缓存。实测：整跑前后 8 分钟里 0 个文件
        被改写（同期跑了两次游戏），所以它不在我们这条 Vulkan 路径上 —— 记它的体积
        进指纹只会误导，这里只留现场供复查。
      * ~/.nv/ComputeCache/.metadata 的 mtime 会随我们的跑变化（21:28 / 21:29 两次都在
        跑窗口内），说明驱动侧确实碰它；但它不可控、也不该删，同样只观察。
    """
    gl = _dir_stat(Path.home() / ".cache/nvidia/GLCache")
    meta = Path.home() / ".nv/ComputeCache/.metadata"
    cc = {"path": str(meta), "mtime": round(meta.stat().st_mtime, 3) if meta.exists() else None}
    return {"nvidia_glcache": gl, "nvidia_compute_cache": cc}


def _cache_state(pkg: Path) -> dict:
    """层② 的现场。seed 是三态串（none / cache / cache+write），作为可比性的一部分：
    只有 seed 相同的两次跑才用同一份翻译层缓存作底。sha256 只做审计（volatile），
    因为跑一次就会多写一点，用 sha 当可比键会让 warm 组永远 NOT_COMPARABLE。"""
    present = [n for n in VKD3D_CACHE_FILES if (pkg / n).exists()]
    seed = "cache+write" if len(present) == 2 else ("cache" if present else "none")
    return {
        "seed": seed,
        "files": present,
        "bytes": sum((pkg / n).stat().st_size for n in present),
        "mtime": round(max([(pkg / n).stat().st_mtime for n in present], default=0), 3) or None,
        "sha256": {n: sha256_file(pkg / n) for n in present},
    }


def _cache_move_out(pkg: Path, run_dir: Path) -> list[str]:
    """冷跑：把层②搬进本跑目录（不删）。只碰 vkd3d-proton.cache(.write)。"""
    bak = run_dir / "cache-before"
    moved = []
    for n in VKD3D_CACHE_FILES:
        src = pkg / n
        if src.exists():
            bak.mkdir(parents=True, exist_ok=True)
            shutil.move(str(src), str(bak / n))
            moved.append(n)
    return moved


def _cache_restore(pkg: Path, run_dir: Path) -> list[str]:
    """跑完把跑前那份放回去；本跑新生/新写的文件移到本跑目录留档（不留在包里）。"""
    bak = run_dir / "cache-before"
    out = []
    for n in VKD3D_CACHE_FILES:
        cur, prev = pkg / n, bak / n
        if prev.exists():
            if cur.exists():
                shutil.move(str(cur), str(run_dir / f"cache-created-{n}"))
            shutil.move(str(prev), str(cur))
            out.append(n)
        elif cur.exists():
            shutil.move(str(cur), str(run_dir / f"cache-born-{n}"))
            out.append(f"moved-away:{n}")
    if bak.exists() and not any(bak.iterdir()):
        bak.rmdir()
    return out


def _cache_info(pkg: Path, host_cache: Path) -> dict:
    """翻译层缓存（层②）的真实位置与内容。

    实测（VKD3D_DEBUG=info，2026-12-05）：
      * 默认路径是**相对路径** `vkd3d-proton.cache`，按 **cwd** 解析
        （日志：`Attempting to load disk cache from: vkd3d-proton.cache`）；
        我们 cd 进包目录，所以它落在包里。
      * 设了 VKD3D_SHADER_CACHE_PATH 会变成 `<dir>/vkd3d-proton.<exe>.cache`
        （日志：`Remapping VKD3D_SHADER_CACHE to: Z:\tmp\vkd3dprobe\vkd3d-proton.game_scarlett_master.exe.cache`）。
      * 不是"从不回写"：跑起来约 1 秒就开始 flush 到 `*.cache.write`，被 timeout 杀掉时
        缺的只是最后 rename 成正式缓存那一步 —— 所以冷跑必须同时移走这两个文件。
    """
    return {
        "layer2": {"dir": str(pkg), **_cache_state(pkg)},
        "observed": {**_nvidia_caches(),
                     "host_vkd3d_cache": _dir_stat(host_cache),
                     "package_glcache": _dir_stat(pkg / "GLCache"),
                     "package_shaders_dump": _dir_stat(pkg / "shaders_dump")},
    }


def _package_sizes(pkg: Path) -> dict:
    """包顶层文件数与总字节。故意跳过 *.log：日志写在包目录里、每跑都被截断再长大，
    计进来就会让"同一环境的两次跑"永远差一个日志大小。日志本身另有 run.log 记录。"""
    files = total = 0
    try:
        for p in pkg.iterdir():
            if p.is_file() and p.suffix != ".log":
                files += 1
                try:
                    total += p.stat().st_size
                except OSError:
                    pass
    except OSError:
        pass
    return {"top_files": files, "top_bytes": total}


def _package_info(pkg: Path) -> dict:
    return {"path": str(pkg), "exe": EXE, "exe_sha256": sha256_file(pkg / EXE),
            **_package_sizes(pkg)}


def collect_env(pkg: Path, dll_dir: Path, proton_dir: Path, prefix: Path,
                host_cache: Path, cache_state: str) -> dict:
    return {
        "schema": "bench/env@1",
        "run": {},
        "git": _git_info(),
        "dlls": _dlls_info(dll_dir, pkg),
        "wine": _proton_env(proton_dir),
        "gpu": _gpu_info(),
        "display": _display_info(),
        "host": _host_info(),
        "cache": {**_cache_info(pkg, host_cache), "state": cache_state},
        "package": _package_info(pkg),
        "disk": {"free_bytes": shutil.disk_usage(BENCH_DIR).free},
        "env": {k: os.environ.get(k, "") for k in
                ("SteamGameId", "XBGTASIX_VEH", "XBGTASIX_UNIMPL", "XBGTASIX_UI",
                 "XBGTASIX_PATCH_ASSERT", "XBGTASIX_PSO62_RET", "WINEDEBUG",
                 "VKGUARD_DISABLE")},
        "frame_interval_us": None,
        "prefix": str(prefix),
    }


def flatten(obj, prefix="") -> dict:
    """拍平成 "a.b.c" -> 值。分隔符必须每一层都加，否则键会粘成 diskfree_bytes，
    而 VOLATILE_PATHS 是按点分路径写的 —— 粘了就等于 volatile 名单全部失效。"""
    out = {}
    if isinstance(obj, dict):
        for k, v in obj.items():
            out.update(flatten(v, f"{prefix}{k}."))
    elif isinstance(obj, list):
        out[prefix[:-1]] = json.dumps(obj, ensure_ascii=False, sort_keys=True)
    else:
        out[prefix[:-1]] = obj
    return out


def is_volatile(path: str) -> bool:
    """键本身或其祖先在 VOLATILE_PATHS 里就算 volatile（支持整棵子树）。"""
    if path.startswith("post."):
        return True
    parts = path.split(".")
    for i in range(1, len(parts) + 1):
        if ".".join(parts[:i]) in VOLATILE_PATHS:
            return True
    return False


def env_projection(env: dict) -> dict:
    """可比指纹：去掉 volatile 键与跑后补充的 post.*。env_hash 与 envdiff 共用一份。"""
    return {k: v for k, v in flatten(env).items() if not is_volatile(k)}


def env_hash(env: dict) -> str:
    blob = json.dumps(env_projection(env), ensure_ascii=False, sort_keys=True).encode()
    return hashlib.sha256(blob).hexdigest()[:16]


# ---------------------------------------------------------------------------
# 真跑
# ---------------------------------------------------------------------------
class RunLock:
    """bench/.lock 上的排他锁：第二个基准进程会等，而不是并发抢前缀。"""

    def __init__(self):
        BENCH_DIR.mkdir(parents=True, exist_ok=True)
        self.fh = None

    def __enter__(self):
        self.fh = LOCK_FILE.open("w")
        t0 = time.monotonic()
        fcntl.flock(self.fh, fcntl.LOCK_EX)
        waited = time.monotonic() - t0
        if waited > 0.5:
            emit(f"== 等待另一个基准进程释放锁 {waited:.1f}s")
        self.fh.write(f"{os.getpid()} {time.time():.3f}\n")
        self.fh.flush()
        return self

    def __exit__(self, *exc):
        try:
            fcntl.flock(self.fh, fcntl.LOCK_UN)
            self.fh.close()
        except OSError:
            pass


def _procs(names, prefix: Path | None = None):
    """列出 comm 以 names 之一开头的进程；给了 prefix 就只留引用该前缀的。"""
    out = []
    for d in Path("/proc").iterdir():
        if not d.name.isdigit():
            continue
        try:
            comm = (d / "comm").read_text().strip()
        except OSError:
            continue
        if not any(comm.startswith(n) for n in names):
            continue
        try:
            cmdline = (d / "cmdline").read_bytes().replace(b"\0", b" ").decode("utf-8", "replace")
        except OSError:
            cmdline = ""
        if prefix is not None:
            hit = str(prefix) in cmdline
            if not hit:
                try:
                    hit = str(prefix).encode() in (d / "environ").read_bytes()
                except OSError:
                    hit = False
            if not hit:
                continue
        out.append((int(d.name), comm, cmdline.strip()[:120]))
    return out


def _residue(prefix: Path, wide: bool):
    names = ("game_scar", "wineserver")
    scoped = _procs(names, prefix=prefix)
    everyone = _procs(names) if wide else []
    return scoped, everyone


def _kill_pids(pids, sig=signal.SIGKILL):
    for pid in pids:
        try:
            os.kill(pid, sig)
        except OSError:
            pass


def _cleanup(prefix: Path, proton_dir: Path, kill_all: bool, out_lines: list):
    wine = proton_dir / "bin" / "wine"
    wineserver = wine.with_name("wineserver")
    if wineserver.exists():
        _run([str(wineserver), "-k"], timeout=10,
             env={**os.environ, "WINEPREFIX": str(prefix), "WINEDEBUG": "-all"})
    scoped, everyone = _residue(prefix, wide=True)
    _kill_pids([p for p, _, _ in scoped])
    if kill_all:
        _kill_pids([p for p, _, _ in everyone])
    # 短等 reap，再复查
    for _ in range(20):
        time.sleep(0.1)
        scoped, everyone = _residue(prefix, wide=kill_all)
        if not scoped and not everyone:
            break
    scoped, everyone = _residue(prefix, wide=True)
    for p, comm, cmd in scoped:
        out_lines.append(f"SCOPED {p} {comm} {cmd}")
    for p, comm, cmd in everyone:
        out_lines.append(f"GLOBAL {p} {comm} {cmd}")
        emit(f"!! 仍有残留进程 {p} {comm}（--kill-all 可强杀）", err=True)
    return bool(scoped or everyone), scoped + everyone


DEPLOY_SH = ROOT / "tools" / "dll_deploy.sh"


def _rel(path: Path) -> str:
    """仓库内的路径打成相对路径；被指到别处（测试/自定义目录）时原样返回。"""
    try:
        return str(path.relative_to(ROOT))
    except ValueError:
        return str(path)


class DeployError(RuntimeError):
    """部署/还原失败：包没被改坏，但这一轮基准不该继续。"""


def _dd(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run(["bash", str(DEPLOY_SH), *args], capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=300)


def _relay(cp: subprocess.CompletedProcess) -> None:
    for line in (cp.stdout + cp.stderr).splitlines():
        if line.strip():
            emit(f"   {line}")


def deploy_begin(pkg: Path, dll_dir: Path, *, dry_run: bool = False, force: bool = False) -> None:
    """会话开始部署一次（整段基准共用），而不是每跑一次。

    为什么不能每跑都部署再还原：每跑结束时的 dlls.staged / staged_ok 是"包里那份等于
    build"的证据，跑完就还原会把它永久判成 false。恢复依赖同一套状态机
    （tools/dll_deploy.sh），bench 自己不另写一份备份逻辑。
    """
    if dry_run:
        emit("dry-run: 未部署 shim（原包不动）")
        return
    args = ["deploy", "--package", str(pkg), "--dll-dir", str(dll_dir),
            "--owner-pid", str(os.getpid())]
    if force:
        args.append("--force")
    cp = _dd(*args)
    _relay(cp)
    if cp.returncode != 0:
        raise DeployError(f"部署失败（rc={cp.returncode}）：包没动，见上面输出")


def deploy_end(pkg: Path) -> int:
    """会话结束还原一次。返回 0 = 已还原；非 0 = 备份与状态保留，需人工处理。"""
    cp = _dd("restore", "--package", str(pkg), "--owner-pid", str(os.getpid()))
    _relay(cp)
    return cp.returncode


def _truncate_log(log: Path) -> dict:
    """开跑前清空日志并记 inode/偏移 —— 不记这个，上一跑的数字会混进来。"""
    log.parent.mkdir(parents=True, exist_ok=True)
    with log.open("wb"):
        pass
    st = log.stat()
    return {"path": str(log), "inode": st.st_ino, "size": st.st_size,
            "mtime": round(st.st_mtime, 3), "b0": 0, "b1": None}


def _reader_thread(stream, sink: list):
    """把子进程 stderr 逐行打上单调时钟时间戳（logf 每行都 flush，所以能拿到真时间）。"""
    try:
        for raw in iter(stream.readline, b""):
            t = time.monotonic_ns() // 1000
            sink.append(f"{t} {raw.decode('utf-8', 'replace').rstrip(chr(10))}\n")
    finally:
        try:
            stream.close()
        except OSError:
            pass


def _launch(argv, cwd: Path, env: dict, out_path: Path, err_path: Path,
            seconds: int, grace: int, log_path: Path, max_log_mb: int):
    """timeout -k 已经在 argv 里；这里再加一层看门狗（timeout 自己也可能被卡住）。"""
    ts_lines: list[str] = []
    rc = None
    watchdog = ""
    t0_us = time.monotonic_ns() // 1000        # 与 stderr.ts 的时间戳同一时基
    t0 = time.monotonic()
    with out_path.open("wb") as out, err_path.open("w", encoding="utf-8") as err_fh:
        proc = subprocess.Popen(argv, cwd=str(cwd), env=env, stdout=out,
                                stderr=subprocess.PIPE, start_new_session=True)
        th = threading.Thread(target=_reader_thread, args=(proc.stderr, ts_lines), daemon=True)
        th.start()
        hard_deadline = seconds + grace + 5
        while True:
            rc = proc.poll()
            if rc is not None:
                break
            now = time.monotonic()
            if now - t0 > hard_deadline:
                watchdog = "hard_deadline"
                break
            try:
                if log_path.exists() and log_path.stat().st_size > max_log_mb << 20:
                    watchdog = "log_overflow"
                    break
            except OSError:
                pass
            time.sleep(0.2)
        if watchdog:
            try:
                os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
            except OSError:
                pass
            try:
                rc = proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                rc = -9
        else:
            try:
                rc = proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                watchdog = "wait_stuck"
                try:
                    os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
                except OSError:
                    pass
                rc = -9
        end_us = time.monotonic_ns() // 1000
        th.join(timeout=10)
        err_fh.writelines(ts_lines)
    if rc is not None and rc < 0:
        rc = 128 + (-rc)                 # 与 shell 的 128+sig 对齐
    return rc, end_us, watchdog, round(time.monotonic() - t0, 3), t0_us


def _write_cmd_sh(path: Path, argv, env_keys: dict, cwd: Path):
    lines = ["#!/usr/bin/env bash", "# bench.py 生成的复现命令（本跑的全部环境变量）"]
    for k, v in env_keys.items():
        lines.append(f"export {k}={shlex.quote(str(v))}")
    lines.append(f"cd {shlex.quote(str(cwd))}")
    lines.append("exec " + " ".join(shlex.quote(str(a)) for a in argv))
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


INDEX_COLS = ("run_id", "tag", "cache", "class", "degraded", "bucket", "W_s", "F",
              "R_total", "R_median", "R_MAD", "first_present_s", "dt_last_s", "resets",
              "pso62_reuse", "cache_seed", "present_events", "log_present", "fatal_lines",
              "ecml", "rc", "wall_s", "watchdog", "env_hash", "git", "dir")


def _append_index(row: dict):
    new = not INDEX_TSV.exists()
    with INDEX_TSV.open("a", encoding="utf-8") as fh:
        if new:
            fh.write("\t".join(INDEX_COLS) + "\n")
        cells = []
        for c in INDEX_COLS:
            v = row.get(c, "")
            if isinstance(v, bool):
                v = "yes" if v else "no"
            cells.append("-" if v is None or v == "" else str(v))
        fh.write("\t".join(cells) + "\n")


def cmd_run(args) -> int:
    pkg = Path(args.package).expanduser().resolve()
    dll_dir = Path(args.dll_dir).expanduser().resolve()
    proton_dir = Path(args.proton).expanduser().resolve()
    prefix = Path(args.prefix).expanduser().resolve()
    exe = pkg / EXE
    log_path = pkg / "xbgtasix.log"
    vkd3d_cache = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "vkd3d"

    for what, path in (("包目录", pkg), ("游戏 exe", exe), ("wine", proton_dir / "bin" / "wine")):
        if not path.exists():
            emit(f"缺前置：{what} {path}", err=True)
            return 2
    if not args.no_copy:
        missing = [s for s in SHIMS if not (dll_dir / f"{s}.dll").exists()]
        if missing:
            emit(f"缺 shim：{', '.join(missing)}（在 {dll_dir}）", err=True)
            return 2

    RUNS_DIR.mkdir(parents=True, exist_ok=True)
    wine_env = {
        "PATH": f"{proton_dir / 'bin'}:/usr/bin:/bin",
        "WINEPREFIX": str(prefix),
        "DISPLAY": os.environ.get("DISPLAY", ":0"),
        "WINEDLLPATH": ":".join(str(proton_dir / p) for p in (
            "lib/wine/dxvk/x86_64-windows", "lib/wine/vkd3d-proton/x86_64-windows",
            "lib/wine/x86_64-windows")),
        "WINEDLLOVERRIDES": "dxgi=n;d3d11=n;d3d10core=n;d3d12=n;d3d12core=n",
        "WINEDEBUG": "-all",
        "VKGUARD_DISABLE": "1",
        "SteamGameId": "1771300",
        "XBGTASIX_VEH": "1",
        "XBGTASIX_LOG": str(log_path),
        "XBGTASIX_UNIMPL": "log",
        "XBGTASIX_UI": "immediate",
        "XBGTASIX_PACKAGE_ROOT": str(pkg),
        "XBGTASIX_CONFIG": str(pkg / "MicrosoftGame.Config"),
        "XBGTASIX_PATCH_ASSERT": "247AF2D,19F4F58",
        "XBGTASIX_PSO62_RET": "hr",
    }
    argv = ["timeout", "-k", str(args.grace), str(args.seconds), "wine", EXE]
    # 子进程环境必须是"我们记录下来的那一份"：把环境里现存的 XBGTASIX_*/WINE* 清掉，
    # 否则手工 export 过的变量会悄悄改变被测对象，而指纹里看不到。
    child_env = {k: v for k, v in os.environ.items()
                 if not k.startswith(("XBGTASIX_", "WINE")) and k not in ("DISPLAY", "SteamGameId")}
    child_env.update(wine_env)

    plan = args.runs
    summary_rows = []
    with RunLock():
        emit(f"== 锁定 {_rel(LOCK_FILE)}（串行化：第二跑会等）")
        # 部署只在会话开始时做一次；跑完统一还原（--no-copy 表示"用包里现有的"，不部署）
        deployed = not args.no_copy
        restore_rc = 0
        try:
            if deployed:
                deploy_begin(pkg, dll_dir, dry_run=args.dry_run, force=args.force_run)
            for i in range(1, plan + 1):
                stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
                run_id = f"{stamp}-{args.tag}-{args.cache}-r{i}"
                run_dir = RUNS_DIR / run_id
                run_dir.mkdir(parents=True, exist_ok=False)
                out_lines: list[str] = []
                emit(f"== [{i}/{plan}] {run_id}")

                env = collect_env(pkg, dll_dir, proton_dir, prefix, vkd3d_cache, args.cache)
                env["wine"]["winedllpath"] = wine_env["WINEDLLPATH"]
                env["env"] = dict(sorted(wine_env.items()))     # 真正传下去的那一份
                env["run"] = {"run_id": run_id, "index": i, "tag": args.tag,
                              "cache": args.cache, "started_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ",
                                                                                 time.gmtime()),
                              "watchdog": "", "wall_s": 0, "rc": None,
                              "cmd_file": "cmd.sh"}
                _write_cmd_sh(run_dir / "cmd.sh", argv, wine_env, pkg)

                if args.dry_run:
                    out_lines.append("dry-run: 未复制 shim（原包不动）")
                env["dlls"] = _dlls_info(dll_dir, pkg)
                env["package"].update(_package_sizes(pkg))   # 放完 shim 后再量，两跑才一致
                env["staged_ok"] = not env["dlls"]["staged_mismatch"]

                # dry-run 不许有副作用：不截断日志、不清缓存、不动原包（否则"只看一眼"
                # 就会毁掉上一跑的证据 —— 这个坑我自己踩过一次）
                if args.dry_run:
                    if log_path.exists():
                        st = log_path.stat()
                        log_info = {"path": str(log_path), "inode": st.st_ino, "size": st.st_size,
                                    "mtime": round(st.st_mtime, 3), "b0": st.st_size,
                                    "b1": None, "note": "dry-run 未截断"}
                    else:
                        log_info = {"path": str(log_path), "inode": None, "size": 0, "mtime": None,
                                    "b0": 0, "b1": None, "note": "dry-run 未截断"}
                else:
                    if args.cache == "cold":
                        # 只搬层②（vkd3d 的磁盘缓存，两个文件名）：移进本跑目录，跑完还原。
                        # ①shaders.rpf、④GLCache/shaders_dump、③驱动缓存一律不碰。
                        moved = _cache_move_out(pkg, run_dir)
                        # 有效 seed 要写进指纹：冷跑实际是在"没有缓存"的前提下跑的，
                        # 和 warm 跑用同一个 seed 记就会让 env_hash 骗人。
                        env["cache"]["layer2_before"] = env["cache"]["layer2"]
                        env["cache"]["layer2"] = _cache_state(pkg)
                        out_lines.append("cold: moved " + (", ".join(moved) or "（本来就没有）"))
                        emit("   cold：搬走层② " + (", ".join(moved) or "（本来就没有）"))
                    elif env["cache"]["layer2"]["seed"] == "none":
                        # 声明 warm 但根本没有缓存 = 假热，两组一混就把冷热差异当成回归
                        emit("   !! cache=warm 但包里没有 vkd3d 缓存（这次其实是冷跑）",
                              file=sys.stderr)
                        out_lines.append("WARN cache=warm 但层②为空")
                    log_info = _truncate_log(log_path)
                env["run"]["log"] = log_info
                (run_dir / "env.json").write_text(
                    json.dumps(env, ensure_ascii=False, indent=2), encoding="utf-8")
                (run_dir / "env.pre.json").write_text(
                    json.dumps(env, ensure_ascii=False, indent=2), encoding="utf-8")

                if args.dry_run:
                    out_lines.append("dry-run: 未启动")
                    (run_dir / "residue.txt").write_text("\n".join(out_lines) + "\n", encoding="utf-8")
                    emit("   dry-run：只搭目录与环境，不启动")
                    continue

                pre_scoped, _pre_everyone = _residue(prefix, wide=True)
                if pre_scoped:
                    out_lines.append(f"PRE_RESIDUE {len(pre_scoped)} 个（先清）")
                    _kill_pids([p for p, _, _ in pre_scoped])
                    time.sleep(0.5)

                run_env = dict(child_env)
                rc, end_us, watchdog, wall, t0_us = _launch(
                    argv, pkg, run_env, run_dir / "stdout.log", run_dir / "stderr.ts",
                    args.seconds, args.grace, log_path, args.max_log_mb)

                b1 = log_path.stat().st_size if log_path.exists() else 0
                env["run"]["log"]["b1"] = b1
                log_trunc = not log_path.exists() or b1 < log_info["size"]
                if log_trunc:
                    out_lines.append("WARN 日志在跑中变小：可能被外部截断")

                residue_before, residue_list = _cleanup(prefix, proton_dir, args.kill_all, out_lines)
                (run_dir / "residue.txt").write_text(
                    "\n".join(out_lines) + f"\nresidue={residue_before}\n", encoding="utf-8")

                # 先看这一跑有没有改写层②，再还原
                cache_after = _cache_state(pkg)
                cache_touched = cache_after["seed"] != env["cache"]["layer2"]["seed"] or bool(
                    set(cache_after["files"]) - set(env["cache"]["layer2"]["files"]))
                # 冷跑会还原，所以"写了缓存"不污染下一跑；只有 warm 跑才让第二跑的底变了
                cache_written = cache_touched and args.cache != "cold"
                if args.cache == "cold":
                    restored = _cache_restore(pkg, run_dir)
                    out_lines.append("cold: restored " + (", ".join(restored) or "（无）"))
                env["cache"]["layer2_after"] = {**cache_after, "touched": cache_touched,
                                                "written": cache_written}
                gpu_after = _gpu_info()
                throttle = bool(gpu_after.get("throttle_active")) or bool(
                    gpu_after.get("temp_c") is not None and gpu_after["temp_c"] >= 85)

                res = analyse(run_dir / "stderr.ts", log_path, rc, b0=log_info["b0"], b1=b1,
                              end_us=end_us, residue=residue_before, t0_us=t0_us,
                              cache_written=cache_written, gpu_throttle=throttle)

                # 跑后补指纹：帧间隔声明、包状态、GPU 尾巴
                env["frame_interval_us"] = res["frame_interval_us"]
                env["post"] = {"gpu": gpu_after,
                               "finished_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}
                env["run"].update({"rc": rc, "wall_s": wall, "watchdog": watchdog})
                env["dlls"] = _dlls_info(dll_dir, pkg)
                env["staged_ok"] = not env["dlls"]["staged_mismatch"]
                (run_dir / "env.json").write_text(
                    json.dumps(env, ensure_ascii=False, indent=2), encoding="utf-8")

                # 原包校验：8 个 shim 跑后必须仍等于 build（证明我们写进去的没被别的进程改）
                stages = [f"{'OK  ' if env['staged_ok'] else 'FAIL'} {s} "
                          f"{env['dlls']['staged'][s][:16]} {env['dlls']['build'][s][:16]}"
                          for s in SHIMS]
                (run_dir / "dlls.sha256").write_text("\n".join(
                    f"{env['dlls']['staged'][s]}  {s}.dll" for s in SHIMS) + "\n", encoding="utf-8")
                (run_dir / "original-verify.log").write_text("\n".join(stages) + "\n",
                                                             encoding="utf-8")

                summary = {**res, "run_id": run_id, "tag": args.tag, "cache": args.cache,
                           "rc": rc, "wall_s": wall, "watchdog": watchdog,
                           "env_hash": env_hash(env), "git": env["git"]["sha"][:12],
                           "git_dirty": env["git"]["dirty"], "dir": run_id,
                           "frame_interval_us": res["frame_interval_us"],
                           "staged_ok": env["staged_ok"], "residue": residue_before,
                           "log_bytes": b1, "cache_seed": env["cache"]["layer2"]["seed"],
                           "cache_written": cache_written}
                (run_dir / "summary.json").write_text(
                    json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")
                _append_index(summary)
                summary_rows.append(summary)

                def _f(v, unit=""):
                    return "-" if v is None else f"{v}{unit}"

                emit(f"   rc={rc} class={summary['class']}"
                      f" bucket={_f(summary.get('bucket'))}"
                      f" c_last={_f(summary.get('c_last'))} W={_f(summary.get('W_s'), 's')}"
                      f" R={_f(summary.get('R_median'))} first={_f(summary.get('first_present_s'), 's')}"
                      f" wall={wall}s"
                      + (f" degraded={'+'.join(summary['degraded_reasons'])}"
                         if summary.get("degraded") else "")
                      + (f" watchdog={watchdog}" if watchdog else "")
                      + (" residue!" if residue_before else ""))
                if not residue_before:
                    emit("   残留进程：无")
                time.sleep(1)
        except DeployError as exc:
            emit(f"!! {exc}", err=True)
            return 2
        finally:
            if deployed:
                restore_rc = deploy_end(pkg)
                if restore_rc != 0:
                    emit("!! 还原失败：包内仍是我们的 DLL，"
                         f"原件与状态保留在 {pkg / '.xbgtasix-deploy'}", err=True)

    bad = [r for r in summary_rows if r["class"] != "VALID_TIMEOUT"]
    if summary_rows:
        emit(f"== {len(summary_rows)} 跑：{len(summary_rows) - len(bad)} 有效 / {len(bad)} 无效")
        for r in bad:
            emit(f"   !! {r['run_id']}: {r['class']}")
    if restore_rc != 0:
        return 2
    return 0


# ---------------------------------------------------------------------------
# envdiff
# ---------------------------------------------------------------------------
def _resolve_run(ref: str) -> Path:
    p = Path(ref)
    if p.is_dir():
        return p
    cand = RUNS_DIR / ref
    if cand.is_dir():
        return cand
    hits = sorted(RUNS_DIR.glob(f"*{ref}*")) if RUNS_DIR.exists() else []
    if len(hits) == 1:
        return hits[0]
    raise SystemExit(f"找不到 run：{ref}")


def cmd_envdiff(args) -> int:
    a = _resolve_run(args.a)
    b = _resolve_run(args.b)
    ea = json.loads((a / "env.json").read_text(encoding="utf-8"))
    eb = json.loads((b / "env.json").read_text(encoding="utf-8"))
    fa = env_projection(ea)
    fb = env_projection(eb)
    keys = sorted(set(fa) | set(fb))
    diffs = [k for k in keys if fa.get(k) != fb.get(k)]
    ha, hb = env_hash(ea), env_hash(eb)
    emit(f"A {a.name}  env_hash={ha}")
    emit(f"B {b.name}  env_hash={hb}")
    emit(f"忽略 volatile 键（{len(VOLATILE_PATHS)} 条）后比较 {len(keys)} 个字段")
    for k in diffs:
        emit(f"  DIFF {k}: {fa.get(k)!r} -> {fb.get(k)!r}")
    if not diffs:
        emit("IDENTICAL: 两次跑的环境指纹一致")
        return 0
    emit(f"{len(diffs)} 处差异")
    return 1


# ---------------------------------------------------------------------------
# compare
# ---------------------------------------------------------------------------
def _load_runs(selector: str) -> list[dict]:
    """selector = tag / run 目录名 / run 目录路径 / 含多个 run 的目录（合成验算用）。"""
    dirs: list[Path] = []
    p = Path(selector)
    if p.is_dir():
        dirs = [p] if (p / "summary.json").exists() else sorted(p.iterdir())
    elif RUNS_DIR.exists():
        dirs = sorted(RUNS_DIR.iterdir())
    out = []
    for d in dirs:
        sj = d / "summary.json"
        if not sj.exists():
            continue
        try:
            s = json.loads(sj.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            continue
        if p.is_dir() or selector in (s.get("tag"), d.name) or selector in str(d):
            out.append({**s, "dir": str(d)})
    return out


def _metric(runs, key):
    return [r[key] for r in runs if isinstance(r.get(key), (int, float))]


def _stats(vals):
    if not vals:
        return None
    med = statistics.median(vals)
    mad = statistics.median([abs(v - med) for v in vals])
    return {"n": len(vals), "median": med, "mad": mad, "min": min(vals), "max": max(vals)}


def _aa_noise(vals):
    """同一组跑对半分，用两半的中位数差估计噪声底（A/A 对照）。
    n<4 时对半分没有统计意义，返回 None（报告里写"-"），别假装噪声是 0。"""
    if len(vals) < 4:
        return None
    odd = vals[0::2]
    even = vals[1::2]
    m_all = statistics.median(vals)
    if not m_all:
        return 0.0
    return abs(statistics.median(odd) - statistics.median(even)) / m_all


def cmd_compare(args) -> int:
    metric = args.metric
    if args.tag:
        raw_b, raw_c = _load_runs(args.tag), []
        tag = args.tag
    else:
        raw_b, raw_c = _load_runs(args.baseline), _load_runs(args.candidate)
        tag = args.baseline
    base = [r for r in raw_b if r["class"] == "VALID_TIMEOUT" and not r.get("degraded")]
    cand = [r for r in raw_c if r["class"] == "VALID_TIMEOUT" and not r.get("degraded")]
    dropped = [r for r in (raw_b + raw_c) if r.get("degraded")]
    if dropped:
        emit(f"排除 {len(dropped)} 个 degraded 跑："
              + ", ".join(f"{r['run_id']}({'+'.join(r.get('degraded_reasons') or [])})"
                          for r in dropped))
    if not base:
        emit(f"VERDICT: INSUFFICIENT_RUNS（{tag} 没有 VALID_TIMEOUT 的跑）")
        return 1

    hb = {r.get("env_hash") for r in base}
    hc = {r.get("env_hash") for r in cand} if cand else hb
    if len(hb | hc) > 1:
        emit(f"VERDICT: NOT_COMPARABLE（env_hash {sorted(hb)} vs {sorted(hc)}）")
        return 1

    vb = _metric(base, metric)
    sb = _stats(vb)
    if not sb:
        emit(f"VERDICT: INSUFFICIENT_RUNS（{metric} 没有数值）")
        return 1
    nf = _aa_noise(vb)
    mad_term = 3 * 1.4826 * sb["mad"] / sb["median"] if sb["median"] else 0.0
    thr = max([args.min_delta, mad_term] + ([nf] if nf is not None else []))

    emit(f"metric={metric} baseline={tag} n={sb['n']}")
    emit(f"  baseline  median={sb['median']:.3f} MAD={sb['mad']:.3f} "
          f"min={sb['min']:.3f} max={sb['max']:.3f}")
    emit(f"  阈值 = max(min_delta={args.min_delta:.2f}, 3*1.4826*MAD/med={mad_term:.3f},"
          f" A/A噪声底={'-' if nf is None else f'{nf:.3f}'}) = {thr:.3f}")
    if not cand:
        if nf is None:
            emit(f"  A/A 自比：n={sb['n']}，对半分没有统计意义")
            emit("VERDICT: INSUFFICIENT_RUNS（估噪声底至少要 4 个有效跑）")
            return 1
        emit(f"  A/A 自比：噪声底 {nf:.1%}")
        emit("VERDICT: WITHIN_NOISE" if nf <= args.min_delta else "VERDICT: NOISY_HOST")
        return 0

    vc = _metric(cand, metric)
    sc = _stats(vc)
    emit(f"  candidate median={sc['median']:.3f} MAD={sc['mad']:.3f} "
          f"min={sc['min']:.3f} max={sc['max']:.3f} n={sc['n']}")
    if sc["n"] < 2 or sb["n"] < 2:
        emit("VERDICT: INSUFFICIENT_RUNS（每组至少 2 跑）")
        return 1
    delta = (sb["median"] - sc["median"]) / sb["median"]
    emit(f"  变化 {delta:+.1%}（正=变差）")
    if delta > thr:
        emit("VERDICT: SIGNIFICANT_WORSE")
        return 1
    if delta < -thr:
        emit("VERDICT: SIGNIFICANT_BETTER")
        return 0
    emit("VERDICT: WITHIN_NOISE")
    return 0


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------
def cmd_parse(args) -> int:
    res = analyse(Path(args.stderr_ts), Path(args.log), args.rc, b0=args.b0, b1=args.b1,
                  end_us=args.end_us, residue=args.residue)
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="运行时基准：解析/分类 + 真跑 + 指纹对比")
    sub = ap.add_subparsers(dest="cmd", required=True)

    st = sub.add_parser("selftest", help="用 tests/bench_fixtures 验证解析与分类")
    st.add_argument("--verbose", action="store_true")
    st.set_defaults(func=cmd_selftest)

    ps = sub.add_parser("parse", help="解析一次运行（调试用）")
    ps.add_argument("stderr_ts")
    ps.add_argument("--log", default="xbgtasix.log")
    ps.add_argument("--rc", type=int, required=True)
    ps.add_argument("--b0", type=int, default=0)
    ps.add_argument("--b1", type=int)
    ps.add_argument("--end-us", type=int)
    ps.add_argument("--residue", action="store_true")
    ps.set_defaults(func=cmd_parse)

    rn = sub.add_parser("run", help="真跑（写 bench/runs/<id>/ + index.tsv）")
    rn.add_argument("--tag", default="adhoc")
    rn.add_argument("--seconds", type=int, default=30)
    rn.add_argument("--runs", type=int, default=1)
    rn.add_argument("--cache", choices=("cold", "warm"), default="warm",
                    help="默认 warm：一个缓存文件都不动")
    rn.add_argument("--cold", action="store_true",
                    help="冷跑：只把层② vkd3d-proton.cache(.write) 移到本跑目录，跑完还原")
    rn.add_argument("--dry-run", action="store_true")
    rn.add_argument("--grace", type=int, default=10, help="timeout -k 的宽限秒数")
    rn.add_argument("--max-log-mb", type=int, default=64)
    rn.add_argument("--no-copy", action="store_true", help="不覆盖包里的 shim")
    rn.add_argument("--force-run", action="store_true",
                    help="包里有看不懂的残留（原件已丢失等）时强行部署")
    rn.add_argument("--kill-all", action="store_true",
                    help="残留检查扩到全场 game_scar*/wineserver（等同 run_game.sh 的清场）")
    rn.add_argument("--package", default=str(ROOT.parent / "GTA6.Xbox.v1.0.2.1-CYBERLEEK"))
    rn.add_argument("--dll-dir", default=str(ROOT / "build/linux"))
    rn.add_argument("--proton", default=str(Path.home() /
                                            ".local/share/proton/runners/DW-Proton Latest/files"))
    rn.add_argument("--prefix", default=str(Path.home() / "Games/gta6-x11"))
    rn.set_defaults(func=cmd_run)

    ed = sub.add_parser("envdiff", help="两次跑的环境指纹差异（忽略 volatile 键）")
    ed.add_argument("a")
    ed.add_argument("b")
    ed.set_defaults(func=cmd_envdiff)

    cp = sub.add_parser("compare", help="两组跑的 median/MAD/A-A 噪声底对比")
    cp.add_argument("--baseline")
    cp.add_argument("--candidate")
    cp.add_argument("--tag", help="只给一个 tag = A/A 自比，输出噪声底")
    cp.add_argument("--metric", default="R_median")
    cp.add_argument("--min-delta", type=float, default=0.10)
    cp.set_defaults(func=cmd_compare)

    args = ap.parse_args(argv)
    if getattr(args, "cold", False):
        args.cache = "cold"
    if args.cmd == "compare" and not args.tag and not (args.baseline and args.candidate):
        emit("compare 需要 --baseline 与 --candidate，或单独的 --tag", err=True)
        return 2
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
