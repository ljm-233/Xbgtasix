#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""launcher_fixture —— tools/*.sh 的测试夹具（假包 + 假 wine + BASH_ENV 前置）。

从 tests/launcher_safety/test_launchers.py 抽出来的：部署/还原状态机（tools/dll_deploy.sh）
与三条启动路径共用同一套夹具，避免两份 prelude 各自漂移。
"""
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile
import time
import unittest


ROOT = Path(__file__).resolve().parents[2]
SHIMS = ("xgameruntime.dll", "xmem.dll", "d3d12_xs.dll", "AcpHal.dll",
         "xapu.dll", "chad.dll", "xg_xs.dll", "XCRDAPI.dll")


def shell_path(path):
    path = Path(path).resolve().as_posix()
    if os.name == "nt":
        return "/" + path[0].lower() + path[2:]
    return path



class LauncherFixture(unittest.TestCase):
    """临时假包 + 假 wine + BASH_ENV 前置：不启动 wine / 游戏 / bwrap，只跑文本逻辑。"""

    __test__ = False          # 夹具不是用例类，别被 unittest 直接收集

    def setUp(self):
        self.bash = os.environ.get("XBGTASIX_TEST_BASH") or shutil.which("bash")
        if not self.bash:
            self.skipTest("Bash is required")
        self.temp = tempfile.TemporaryDirectory(prefix="xbgtasix-launcher-test-")
        self.addCleanup(self.temp.cleanup)
        self.base = Path(self.temp.name)
        self.pkg = self.base / "package"
        self.dlls = self.base / "dlls"
        self.proton = self.base / "fake proton"
        for path in (self.pkg, self.dlls, self.proton / "bin", self.base / "tmp",
                     self.base / "home", self.base / "control"):
            path.mkdir(parents=True)
        (self.pkg / "game_scarlett_master.exe").write_text("synthetic placeholder\n")
        for name in SHIMS:
            (self.pkg / name).write_text("original " + name)
            (self.dlls / name).write_text("replacement " + name)
        runner = self.proton / "bin" / "wine"
        runner.write_text(r'''#!/usr/bin/env bash
printf 'wine\n' >> "$CONTROL/runner"
if [ "${HOLD_TEST_RUNNER:-}" = 1 ]; then
    touch "$CONTROL/ready"
    for _ in {1..1000}; do
        [ ! -e "$CONTROL/release" ] || break
        builtin command sleep 0.01
    done
fi
if [ -n "${REMOVE_TEST_BACKUP:-}" ]; then
    # 备份现在在包内：<包>/.xbgtasix-deploy/originals/<name>
    builtin command rm -f -- "$PKG"/.xbgtasix-deploy/originals/"$REMOVE_TEST_BACKUP"
fi
if [ "${FAKE_WINE_DESCENDANT:-}" = 1 ]; then
    ( trap '' TERM; printf '%s\n' "$BASHPID" > "$CONTROL/descendant"; exec sleep 30 ) &
    for _ in {1..100}; do
        [ -s "$CONTROL/descendant" ] && break
        builtin command sleep 0.01
    done
fi
exit "${FAKE_WINE_RC:-0}"
''', encoding="utf-8", newline="\n")
        runner.chmod(0o755)
        self.runner = runner
        prelude = self.base / "prelude.sh"
        prelude.write_text(r'''# All process-control commands are intercepted before reading a launcher.
ps() { printf 'ps\n' >> "$CONTROL/processes"; }
kill() {
    if [ "${REAL_TEST_PROCESS_GROUPS:-}" = 1 ]; then builtin kill "$@"; return; fi
    printf '%s\n' "$*" >> "$CONTROL/kills"; return 1
}
sleep() { if [ "${REAL_TEST_PROCESS_GROUPS:-}" = 1 ]; then builtin command sleep "$@"; fi; }
wineserver() { printf 'wineserver\n' >> "$CONTROL/processes"; }
setsid() {
    if [ "${REAL_TEST_PROCESS_GROUPS:-}" = 1 ]; then exec setsid "$@"; else "$@"; fi
}
timeout() {
    if [ "${1:-}" = -k ]; then shift 2; fi
    shift
    if [ "${FAKE_SIGNAL:-}" = TERM ]; then
        builtin kill -TERM "$$"
        return 37
    fi
    "$@"
}
command() {
    if [ "${1:-}" = -v ] && [ "${2:-}" = bwrap ] && [ "${NO_TEST_BWRAP:-}" = 1 ]; then
        return 1
    fi
    builtin command "$@"
}
bwrap() { printf '%s\n' "$@" > "$CONTROL/bwrap.args"; }
cp() {
    if [ -n "${FAIL_COPY:-}" ] && [ "${@: -1}" = "$PKG/$FAIL_COPY" ]; then
        local arg
        for arg in "$@"; do
            if [ "$arg" = "$DLL_DIR/$FAIL_COPY" ]; then
                printf 'partial write\n' > "$PKG/$FAIL_COPY"
                return 1
            fi
        done
    fi
    builtin command cp "$@"
}
''', encoding="utf-8", newline="\n")
        self.env = dict(os.environ)
        self.env.update({
            "BASH_ENV": shell_path(prelude),
            "CONTROL": shell_path(self.base / "control"),
            "HOME": shell_path(self.base / "home"),
            "TMPDIR": shell_path(self.base / "tmp"),
            "PKG": shell_path(self.pkg),
            "DLL_DIR": shell_path(self.dlls),
            "PROTON_DIR": shell_path(self.proton),
            "WINE": shell_path(runner),
            "WINEPREFIX": shell_path(self.base / "prefix"),
            "WINEPREFIX_TEMPLATE": shell_path(self.base / "absent-template"),
        })

    def run_launcher(self, name, *args, **env):
        return subprocess.run([self.bash, "--noprofile", "--norc",
                               shell_path(ROOT / "tools" / name), *args],
                              cwd=self.base, env={**self.env, **env},
                              capture_output=True, text=True, encoding="utf-8",
                              errors="replace", timeout=15)

    def package_contents(self):
        return {str(p.relative_to(self.pkg)): p.read_bytes()
                for p in self.pkg.rglob("*") if p.is_file()}


    # ---- 部署状态机的共享断言小工具 -------------------------------------
    def dll_contents(self):
        """包内 8 个 DLL（不含 .xbgtasix-deploy/ 与锁）：判"数据有没有被改"用这个。"""
        return {n: (self.pkg / n).read_bytes() for n in SHIMS if (self.pkg / n).exists()}

    def state_json(self):
        import json
        p = self.pkg / ".xbgtasix-deploy" / "state.json"
        return json.loads(p.read_text(encoding="utf-8"))

    def deploy_cmd(self, *args):
        return [self.bash, "--noprofile", "--norc",
                shell_path(ROOT / "tools" / "dll_deploy.sh"), *args]
