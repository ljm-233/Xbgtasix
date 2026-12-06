#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Launcher regressions using text fixtures; never start Wine, a game or bwrap.

Run: python tests/launcher_safety/test_launchers.py
On Windows set XBGTASIX_TEST_BASH to Git for Windows' bash.exe.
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


class LauncherSafety(unittest.TestCase):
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
    for backup in "$TMPDIR"/xbgtasix-run.*/originals/"$REMOVE_TEST_BACKUP"; do
        builtin command rm -f -- "$backup"
    done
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
    if [ -n "${FAIL_GAME_BACKUP:-}" ]; then
        case "${@: -1}" in
            "$PKG/$FAIL_GAME_BACKUP.orig"|"$PKG/$FAIL_GAME_BACKUP.orig.tmp."*)
                printf 'partial backup\n' > "${@: -1}"
                return 1 ;;
        esac
    fi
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
mv() {
    if [ -n "${FAIL_GAME_RESTORE:-}" ] && [ "${@: -1}" = "$PKG/$FAIL_GAME_RESTORE" ]; then
        return 1
    fi
    builtin command mv "$@"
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

    def test_missing_bwrap_refuses_to_modify_package(self):
        before = self.package_contents()
        result = self.run_launcher("run_isolated.sh", NO_TEST_BWRAP="1")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertEqual(self.package_contents(), before)
        self.assertFalse((self.base / "control" / "runner").exists())

    def test_direct_dry_run_leaves_package_untouched(self):
        before = self.package_contents()
        result = self.run_launcher("run_isolated.sh", "--no-bwrap", "--dry-run")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.package_contents(), before)
        self.assertFalse((self.base / "control" / "runner").exists())

    def test_direct_run_restores_current_files_and_preserves_old_backup(self):
        (self.pkg / "xmem.dll.orig").write_text("older backup")
        (self.pkg / "chad.dll").unlink()
        before = self.package_contents()
        result = self.run_launcher("run_isolated.sh", "--no-bwrap")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.package_contents(), before)

    def test_direct_failure_restores_files_and_preserves_exit_code(self):
        before = self.package_contents()
        result = self.run_launcher("run_isolated.sh", "--no-bwrap", FAKE_WINE_RC="41")
        self.assertEqual(result.returncode, 41, result.stdout + result.stderr)
        self.assertEqual(self.package_contents(), before)

    def test_concurrent_direct_run_cannot_modify_active_package(self):
        before = self.package_contents()
        control = self.base / "control"
        with subprocess.Popen(
            [self.bash, "--noprofile", "--norc", shell_path(ROOT / "tools/run_isolated.sh"), "--no-bwrap"],
            cwd=self.base, env={**self.env, "HOLD_TEST_RUNNER": "1"},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8",
        ) as first:
            try:
                deadline = time.monotonic() + 5
                while not (control / "ready").exists() and time.monotonic() < deadline:
                    time.sleep(0.01)
                self.assertTrue((control / "ready").exists(), "first run did not deploy")
                during = self.package_contents()
                second = self.run_launcher("run_isolated.sh", "--no-bwrap")
                self.assertEqual(second.returncode, 2, second.stdout + second.stderr)
                self.assertEqual(self.package_contents(), during)
                self.assertEqual((control / "runner").read_text().splitlines(), ["wine"])
            finally:
                (control / "release").touch()
                output, _ = first.communicate(timeout=15)
            self.assertEqual(first.returncode, 0, output)
        self.assertEqual(self.package_contents(), before)
        self.assertFalse((self.pkg / ".xbgtasix-direct-lock").exists())

    def test_direct_relative_directories_restore_files(self):
        before = self.package_contents()
        result = self.run_launcher("run_isolated.sh", "--no-bwrap",
                                   "--package", "package", "--dll-dir", "dlls")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.package_contents(), before)

    def test_direct_relative_temporary_directory_restores_files(self):
        before = self.package_contents()
        result = self.run_launcher("run_isolated.sh", "--no-bwrap", TMPDIR="tmp")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.package_contents(), before)

    def test_direct_directory_destination_is_rejected_without_changes(self):
        target = self.pkg / "xmem.dll"
        target.unlink()
        target.mkdir()
        (target / "existing").write_text("unrelated data")
        before = self.package_contents()
        result = self.run_launcher("run_isolated.sh", "--no-bwrap")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertEqual(self.package_contents(), before)
        self.assertFalse((self.base / "control" / "runner").exists())

    @unittest.skipUnless(os.name == "posix", "requires POSIX symlinks")
    def test_direct_symlink_to_directory_does_not_modify_target(self):
        external = self.base / "unrelated"
        external.mkdir()
        original = external / "xmem.dll"
        original.write_text("unrelated data")
        target = self.pkg / "xmem.dll"
        target.unlink()
        target.symlink_to(external, target_is_directory=True)
        result = self.run_launcher("run_isolated.sh", "--no-bwrap")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertTrue(target.is_symlink())
        self.assertEqual(original.read_text(), "unrelated data")

    def test_partial_copy_failure_restores_every_changed_file(self):
        before = self.package_contents()
        result = self.run_launcher("run_isolated.sh", "--no-bwrap", FAIL_COPY="xapu.dll")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertEqual(self.package_contents(), before)
        self.assertFalse((self.base / "control" / "runner").exists())

    def test_missing_backup_is_an_error_and_does_not_delete_existing_shim(self):
        result = self.run_launcher("run_isolated.sh", "--no-bwrap", REMOVE_TEST_BACKUP="xmem.dll")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertTrue((self.pkg / "xmem.dll").exists())
        self.assertTrue(list((self.base / "tmp").glob("xbgtasix-run.*/originals")))

    def test_direct_term_restores_files(self):
        before = self.package_contents()
        result = self.run_launcher("run_isolated.sh", "--no-bwrap", FAKE_SIGNAL="TERM")
        self.assertEqual(result.returncode, 143, result.stdout + result.stderr)
        self.assertEqual(self.package_contents(), before)

    def test_isolation_uses_selected_wine_executable(self):
        before = self.package_contents()
        result = self.run_launcher("run_isolated.sh")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        args = (self.base / "control" / "bwrap.args").read_text().splitlines()
        self.assertIn(shell_path(self.runner), args)
        self.assertEqual(self.package_contents(), before)
        self.assertFalse((self.base / "control" / "runner").exists())

    def test_game_launcher_preserves_failure_exit_code(self):
        result = self.run_launcher("run_game.sh", "--no-copy", FAKE_WINE_RC="41")
        self.assertEqual(result.returncode, 41, result.stdout + result.stderr)

    def test_game_launcher_backup_failure_never_overwrites_originals(self):
        originals = {name: (self.pkg / name).read_bytes() for name in SHIMS}
        result = self.run_launcher("run_game.sh", FAIL_GAME_BACKUP="chad.dll")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        for name, data in originals.items():
            self.assertEqual((self.pkg / name).read_bytes(), data, name)
        self.assertFalse((self.pkg / "chad.dll.orig").exists())
        self.assertFalse(list(self.pkg.glob("*.orig.tmp.*")))
        self.assertFalse((self.base / "control" / "runner").exists())

    def test_game_launcher_rejects_backup_directory_before_deployment(self):
        (self.pkg / "chad.dll.orig").mkdir()
        before = self.package_contents()
        result = self.run_launcher("run_game.sh")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertEqual(self.package_contents(), before)
        self.assertTrue((self.pkg / "chad.dll.orig").is_dir())
        self.assertFalse((self.base / "control" / "runner").exists())

    def test_game_launcher_restore_failure_preserves_backup(self):
        backup = self.pkg / "chad.dll.orig"
        backup.write_text("saved original")
        before = self.package_contents()
        result = self.run_launcher("run_game.sh", "--restore", FAIL_GAME_RESTORE="chad.dll")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertEqual(self.package_contents(), before)

    def test_game_launcher_preserves_existing_backup_and_restores_it(self):
        backup = self.pkg / "chad.dll.orig"
        backup.write_text("older original")
        result = self.run_launcher("run_game.sh")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(backup.read_text(), "older original")
        result = self.run_launcher("run_game.sh", "--restore")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual((self.pkg / "chad.dll").read_text(), "older original")
        self.assertFalse(backup.exists())

    def test_game_launcher_does_not_scan_or_stop_other_wine_sessions(self):
        result = self.run_launcher("run_game.sh", "--no-copy")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse((self.base / "control" / "processes").exists())

    def test_game_launcher_keeps_user_shader_caches(self):
        cache = self.base / "home" / ".cache" / "vkd3d" / "keep"
        cache.parent.mkdir(parents=True)
        cache.write_text("another application's cache")
        result = self.run_launcher("run_game.sh", "--no-copy")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(cache.exists())

    def test_game_launcher_cleans_its_group_after_normal_exit(self):
        result = self.run_launcher("run_game.sh", "--no-copy")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.base / "control" / "kills"
        self.assertTrue(calls.exists(), "normal exit must check its own process group")
        self.assertTrue(any("-- -" in line for line in calls.read_text().splitlines()))

    def check_real_group_cleanup(self, launcher, *args):
        marker = self.base / "control" / "descendant"

        def stop_test_descendant():
            if not marker.exists():
                return
            pid = int(marker.read_text())
            try:
                environ = Path(f"/proc/{pid}/environ").read_bytes()
                identity = ("CONTROL=" + shell_path(self.base / "control")).encode() + b"\0"
                if identity in environ:
                    os.kill(pid, signal.SIGKILL)
            except (FileNotFoundError, ProcessLookupError):
                pass

        self.addCleanup(stop_test_descendant)
        result = self.run_launcher(launcher, *args, REAL_TEST_PROCESS_GROUPS="1",
                                   FAKE_WINE_DESCENDANT="1")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        pid = int(marker.read_text())
        stat = Path(f"/proc/{pid}/stat")
        # An orphan can briefly remain as an already-killed zombie until init reaps it.
        try:
            state = stat.read_text().split(")", 1)[1].split()[0]
        except FileNotFoundError:
            state = "gone"
        self.assertIn(state, ("gone", "Z"), "launcher left its own descendant running")

    @unittest.skipUnless(os.name == "posix" and Path("/proc").is_dir() and shutil.which("setsid"),
                         "requires Linux process groups")
    def test_game_launcher_cleans_real_linux_descendant(self):
        self.check_real_group_cleanup("run_game.sh", "--no-copy")

    @unittest.skipUnless(os.name == "posix" and Path("/proc").is_dir() and shutil.which("setsid"),
                         "requires Linux process groups")
    def test_direct_launcher_cleans_real_linux_descendant(self):
        self.check_real_group_cleanup("run_isolated.sh", "--no-bwrap")


if __name__ == "__main__":
    unittest.main(verbosity=2)
