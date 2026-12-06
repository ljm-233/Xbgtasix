#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Launcher regressions using text fixtures; never start Wine, a game or bwrap.

Run: python tests/launcher_safety/test_launchers.py
On Windows set XBGTASIX_TEST_BASH to Git for Windows' bash.exe.

夹具在 launcher_fixture.py；部署/还原状态机的用例在 test_deploy_restore.py（本文件末尾
显式 import 它，这样 CI 那条 `python tests/launcher_safety/test_launchers.py` 会一起跑到）。
"""
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile
import time
import unittest

from launcher_fixture import ROOT, SHIMS, LauncherFixture, shell_path
from test_deploy_restore import DeployRestoreCases, DeployStateFormat  # noqa: F401  (用例发现用)


class LauncherSafety(LauncherFixture):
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
        # 原件副本被删掉 = 还原做不出来：rc=2、替身不删、状态保留（见 state=restore_failed）
        result = self.run_launcher("run_isolated.sh", "--no-bwrap", REMOVE_TEST_BACKUP="xmem.dll")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertTrue((self.pkg / "xmem.dll").exists())
        self.assertTrue((self.pkg / ".xbgtasix-deploy" / "originals" / "chad.dll").exists())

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
