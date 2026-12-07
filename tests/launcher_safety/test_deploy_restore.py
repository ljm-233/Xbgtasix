#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""部署 / 还原状态机的回归用例（tools/dll_deploy.sh + 三条启动路径）。

只用临时目录里的假包，不碰真实游戏包、不启动 wine/游戏/bwrap。

Run: python tests/launcher_safety/test_deploy_restore.py
     （test_launchers.py 末尾 import 本模块，CI 那条命令会一起跑到）
"""
import json
import os
import re
import shutil
import signal
import subprocess
import time
import unittest

from launcher_fixture import ROOT, SHIMS, LauncherFixture, shell_path

STATE_DIR = ".xbgtasix-deploy"
LOCK_DIR = ".xbgtasix-deploy.lock"
MARKER = b"fake shim: xbgtasix\n"          # 判据就是文件里有没有这个标记


class DeployRestoreCases(LauncherFixture):
    """①正常往返 ②原本缺失 ③部署中被 kill -9 ④还原中断 ⑤包内已是我们的产物
    ⑥旧备份只报告 ⑦原件副本丢失 ⑧包锁（stale / 活锁）⑨只读包 ⑩落点是目录"""

    # ---- 工具 -----------------------------------------------------------
    def deploy(self, *args, pkg=None):
        return subprocess.run(self.deploy_cmd("deploy", "--package", str(pkg or self.pkg),
                                              "--dll-dir", str(self.dlls), *args),
                              cwd=self.base, env=self.env, capture_output=True,
                              text=True, encoding="utf-8", errors="replace", timeout=30)

    def deploy_sh(self, *args):
        return subprocess.run(self.deploy_cmd(*args), cwd=self.base, env=self.env,
                              capture_output=True, text=True, encoding="utf-8",
                              errors="replace", timeout=30)

    def assert_clean(self):
        self.assertFalse((self.pkg / STATE_DIR).exists(), "备份目录应已删除")
        self.assertFalse((self.pkg / LOCK_DIR).exists(), "包锁应已释放")

    # ---- ① 正常往返 ------------------------------------------------------
    def test_roundtrip_restores_all_files(self):
        before = self.dll_contents()
        self.assertEqual(self.dll_contents()["xmem.dll"], b"original xmem.dll")
        r = self.run_launcher("run_isolated.sh", "--no-bwrap")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.dll_contents(), before)
        self.assert_clean()

    def test_roundtrip_keeps_game_exit_code(self):
        before = self.dll_contents()
        r = self.run_launcher("run_game.sh", FAKE_WINE_RC="41")
        self.assertEqual(r.returncode, 41, r.stdout + r.stderr)
        self.assertEqual(self.dll_contents(), before)
        self.assert_clean()

    # ---- 中断路径：先归档日志、再还原 ------------------------------------
    def test_term_archives_log_then_restores(self):
        """SIGTERM 也走 EXIT trap：必须"收尸 → 归档 → 还原"，否则日志被下次启动截断。"""
        before = self.dll_contents()
        control = self.base / "control"
        proc = subprocess.Popen(
            [self.bash, "--noprofile", "--norc", shell_path(ROOT / "tools" / "run_game.sh")],
            cwd=self.base, env={**self.env, "HOLD_TEST_RUNNER": "1"},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8")
        try:
            deadline = time.monotonic() + 5
            while not (control / "ready").exists() and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertTrue((control / "ready").exists(), "第一跑没有部署成功")
            proc.terminate()                   # SIGTERM -> trap -> exit 130 -> EXIT
            (control / "release").touch()      # 放掉假 wine，否则 stdout 管道不关
            out, _ = proc.communicate(timeout=30)
        finally:
            if proc.poll() is None:
                proc.kill()
            (control / "release").touch()
        self.assertEqual(proc.returncode, 130, out)
        logs = sorted((self.pkg / "logs").glob("*.log"))
        self.assertTrue(logs, f"中断后也必须归档，实际 logs={list((self.pkg / 'logs').glob('*'))}")
        self.assertTrue((self.pkg / "logs" / (logs[-1].stem + ".meta")).exists(), "归档要带 .meta")
        self.assertEqual(self.dll_contents(), before, "中断后也要还原")
        self.assertFalse((self.pkg / STATE_DIR).exists())
        self.assertFalse((self.pkg / LOCK_DIR).exists())

    # ---- ② 原本就不存在的文件 --------------------------------------------
    def test_missing_original_is_not_resurrected(self):
        (self.pkg / "chad.dll").unlink()
        r = self.run_launcher("run_isolated.sh", "--no-bwrap")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertFalse((self.pkg / "chad.dll").exists(), "原本没有的文件不许凭空出现")
        self.assert_clean()

    # ---- ③ 部署中被 kill -9 → 下次启动自愈 -------------------------------
    def test_deploy_killed_leaves_recoverable_state_and_self_heals(self):
        before = self.dll_contents()
        control = self.base / "control"
        proc = subprocess.Popen(
            [self.bash, "--noprofile", "--norc",
             shell_path(ROOT / "tools" / "run_game.sh")],
            cwd=self.base, env={**self.env, "HOLD_TEST_RUNNER": "1"},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8")
        try:
            deadline = time.monotonic() + 5
            while not (control / "ready").exists() and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertTrue((control / "ready").exists(), "第一跑没有部署成功")
            self.assertTrue((self.pkg / STATE_DIR / "state.json").exists())
            self.assertEqual(self.state_json()["state"], "deployed")
            proc.kill()                       # SIGKILL：EXIT trap 跑不到
            proc.communicate(timeout=15)
        finally:
            if proc.poll() is None:
                proc.kill()
            (control / "release").touch()      # 放掉假 wine
        # 包内是替身，备份还在
        self.assertEqual((self.pkg / "xmem.dll").read_bytes(),
                         (self.dlls / "xmem.dll").read_bytes())
        self.assertTrue((self.pkg / STATE_DIR / "originals" / "xmem.dll").exists())

        # 下一次启动必须先把上次没还原的还原掉，再重新部署、跑完再还原
        r = self.run_launcher("run_game.sh")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.dll_contents(), before)
        self.assert_clean()

    # ---- ④ 还原中断（走到一半被杀）→ 幂等补完 ----------------------------
    def test_interrupted_restore_is_idempotent(self):
        before = self.dll_contents()
        d = self.pkg / STATE_DIR
        r = self.deploy("--owner-pid", "909090")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        # 模拟"还原走到第 3 个文件就被 kill -9"：前 3 个已搬回，state 卡在 restoring
        for name in ("xgameruntime.dll", "xmem.dll", "d3d12_xs.dll"):
            shutil.copy2(d / "originals" / name, self.pkg / name)
        st = (d / "state.json").read_text(encoding="utf-8")
        (d / "state.json").write_text(st.replace('"state": "deployed"', '"state": "restoring"'),
                                      encoding="utf-8")

        r = self.run_launcher("run_isolated.sh", "--no-bwrap")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.dll_contents(), before)
        self.assert_clean()

    # ---- ⑤ 包内已经是我们的产物（原件已丢失）→ fail-closed ----------------
    def test_target_already_ours_is_refused_without_touching_anything(self):
        (self.pkg / "xmem.dll").write_bytes(MARKER)
        before = {p.name: p.read_bytes() for p in self.pkg.iterdir() if p.is_file()}
        r = self.run_launcher("run_isolated.sh", "--no-bwrap")
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("原件已丢失", r.stdout + r.stderr)
        after = {p.name: p.read_bytes() for p in self.pkg.iterdir() if p.is_file()}
        self.assertEqual(after, before, "被拒时一个字节都不许动")
        self.assertFalse((self.pkg / STATE_DIR).exists())

    def test_force_run_takes_over_unknown_state(self):
        (self.pkg / "xmem.dll").write_bytes(MARKER)
        r = self.run_launcher("run_isolated.sh", "--no-bwrap", "--force-run")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        # --force-run 明确接受"原件已丢失"：还原时按记录删掉这个位置，而不是伪造原件
        self.assertFalse((self.pkg / "xmem.dll").exists())
        self.assert_clean()

    # ---- ⑥ 旧格式备份只报告、不导入 --------------------------------------
    def test_legacy_orig_with_marker_is_reported_not_imported(self):
        legacy = self.pkg / "xmem.dll.orig"
        legacy.write_bytes(MARKER)             # 旧事故：.orig 里存的是我们的旧构建
        r = self.run_launcher("run_isolated.sh", "--no-bwrap")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("原件已丢失", r.stdout + r.stderr)
        self.assertEqual(legacy.read_bytes(), MARKER, "旧备份不许删、不许改")
        self.assertEqual((self.pkg / "xmem.dll").read_bytes(), b"original xmem.dll")

    def test_legacy_orig_looking_genuine_is_reported_not_imported(self):
        legacy = self.pkg / "xmem.dll.orig"
        legacy.write_bytes(b"genuine original xmem\n")
        r = self.run_launcher("run_isolated.sh", "--no-bwrap")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("疑似原件", r.stdout + r.stderr)
        self.assertEqual(legacy.read_bytes(), b"genuine original xmem\n")
        self.assertEqual((self.pkg / "xmem.dll").read_bytes(), b"original xmem.dll",
                         "不许把 .orig 的内容悄悄装回包里")

    # ---- ⑦ 原件副本丢了 → 报错、不删替身 ---------------------------------
    def test_missing_backup_copy_is_a_hard_error(self):
        r = self.deploy("--owner-pid", "909090")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        (self.pkg / STATE_DIR / "originals" / "xmem.dll").unlink()
        shim = (self.pkg / "xmem.dll").read_bytes()

        r = self.run_launcher("run_isolated.sh", "--no-bwrap")
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertEqual((self.pkg / "xmem.dll").read_bytes(), shim, "还原不了就别删")
        st = self.state_json()
        self.assertEqual(st["state"], "restore_failed")
        self.assertTrue((self.pkg / STATE_DIR / "originals" / "chad.dll").exists())

    def test_partial_backup_failure_never_overwrites_originals(self):
        before = self.dll_contents()
        with (self.base / "prelude.sh").open("a", encoding="utf-8", newline="\n") as prelude:
            prelude.write(r'''
cp() {
    case "${@: -1}" in
        "$PKG/.xbgtasix-deploy/originals/.tmp.chad.dll")
            printf 'partial backup\n' > "${@: -1}"
            return 1 ;;
    esac
    builtin command cp "$@"
}
''')
        r = self.run_launcher("run_game.sh")
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertEqual(self.dll_contents(), before)
        self.assertFalse((self.base / "control" / "runner").exists())
        self.assert_clean()

    def test_corrupted_backup_cannot_overwrite_existing_shim(self):
        r = self.deploy("--owner-pid", "909090")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        backup = self.pkg / STATE_DIR / "originals" / "xmem.dll"
        backup.write_bytes(b"corrupted backup")
        current = (self.pkg / "xmem.dll").read_bytes()
        r = self.deploy_sh("restore", "--package", str(self.pkg))
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertEqual((self.pkg / "xmem.dll").read_bytes(), current)
        self.assertEqual(backup.read_bytes(), b"corrupted backup")
        self.assertEqual(self.state_json()["state"], "restore_failed")

    def test_force_deploy_preserves_failed_recovery_plan(self):
        before = self.dll_contents()
        r = self.deploy("--owner-pid", "909090")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        backup = self.pkg / STATE_DIR / "originals" / "xmem.dll"
        saved = backup.read_bytes()
        backup.write_bytes(b"corrupted backup")
        current = (self.pkg / "xmem.dll").read_bytes()
        entries = self.state_json()["entries"]

        r = self.deploy("--force", "--owner-pid", "909091")
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertEqual(self.state_json()["state"], "restore_failed")
        self.assertEqual(self.state_json()["entries"], entries)
        self.assertEqual(backup.read_bytes(), b"corrupted backup")
        self.assertEqual((self.pkg / "xmem.dll").read_bytes(), current)
        self.assertEqual((self.pkg / STATE_DIR / "originals" / "chad.dll").read_bytes(),
                         before["chad.dll"])

        backup.write_bytes(saved)
        r = self.deploy_sh("restore", "--package", str(self.pkg))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.dll_contents(), before)
        self.assert_clean()

    def test_deploy_stops_when_previous_recovery_cleanup_fails(self):
        before = self.dll_contents()
        r = self.deploy("--owner-pid", "909090")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        entries = self.state_json()["entries"]
        prelude = self.base / "prelude.sh"
        original_prelude = prelude.read_bytes()
        with prelude.open("a", encoding="utf-8", newline="\n") as f:
            f.write(r'''
rm() {
    case "${@: -1}" in
        "$PKG/.xbgtasix-deploy") return 1 ;;
    esac
    builtin command rm "$@"
}
''')
        r = self.deploy("--force", "--owner-pid", "909091")
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertEqual(self.state_json()["state"], "restoring")
        self.assertEqual(self.state_json()["entries"], entries)
        self.assertEqual(self.dll_contents(), before)
        self.assertEqual((self.pkg / STATE_DIR / "originals" / "xmem.dll").read_bytes(),
                         before["xmem.dll"])

        prelude.write_bytes(original_prelude)
        r = self.deploy_sh("restore", "--package", str(self.pkg))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.dll_contents(), before)
        self.assert_clean()

    def test_corrupted_backup_cannot_overwrite_already_restored_original(self):
        before = self.dll_contents()
        r = self.deploy("--owner-pid", "909090")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        (self.pkg / "xmem.dll").write_bytes(before["xmem.dll"])
        (self.pkg / STATE_DIR / "originals" / "xmem.dll").write_bytes(b"corrupted backup")
        r = self.deploy_sh("restore", "--package", str(self.pkg))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.dll_contents(), before)
        self.assert_clean()

    def test_corrupted_staged_restore_never_replaces_current_file(self):
        r = self.deploy("--owner-pid", "909090")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        backup = self.pkg / STATE_DIR / "originals" / "xmem.dll"
        saved = backup.read_bytes()
        current = (self.pkg / "xmem.dll").read_bytes()
        with (self.base / "prelude.sh").open("a", encoding="utf-8", newline="\n") as prelude:
            prelude.write(r'''
cp() {
    case "${@: -1}" in
        "$PKG/.xbgtasix-deploy/.tmp.xmem.dll")
            printf 'corrupted staged copy\n' > "${@: -1}"
            return 0 ;;
    esac
    builtin command cp "$@"
}
''')
        r = self.deploy_sh("restore", "--package", str(self.pkg))
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertEqual((self.pkg / "xmem.dll").read_bytes(), current)
        self.assertEqual(backup.read_bytes(), saved)
        self.assertEqual(self.state_json()["state"], "restore_failed")
        self.assertFalse((self.pkg / STATE_DIR / ".tmp.xmem.dll").exists())

    @unittest.skipUnless(os.name == "posix", "requires POSIX symlinks")
    def test_game_launcher_rejects_symlink_to_regular_file(self):
        external = self.base / "external.dll"
        external.write_bytes(b"unrelated original")
        target = self.pkg / "xmem.dll"
        target.unlink()
        target.symlink_to(external)
        before = self.dll_contents()
        r = self.run_launcher("run_game.sh")
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertTrue(target.is_symlink())
        self.assertEqual(self.dll_contents(), before)
        self.assertEqual(external.read_bytes(), b"unrelated original")
        self.assertFalse((self.base / "control" / "runner").exists())
        self.assert_clean()

    # ---- ⑧ 包锁 ----------------------------------------------------------
    def test_stale_lock_is_cleared(self):
        lock = self.pkg / LOCK_DIR
        lock.mkdir()
        (lock / "pid").write_text("999999\n")
        before = self.dll_contents()
        r = self.run_launcher("run_isolated.sh", "--no-bwrap")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.dll_contents(), before)
        self.assert_clean()

    def test_live_lock_blocks_second_run(self):
        lock = self.pkg / LOCK_DIR
        lock.mkdir()
        (lock / "pid").write_text(f"{os.getpid()}\n")
        (lock / "boot").write_text(
            open("/proc/sys/kernel/random/boot_id").read().strip() if os.path.exists(
                "/proc/sys/kernel/random/boot_id") else "unknown")
        before = self.dll_contents()
        r = self.run_launcher("run_isolated.sh", "--no-bwrap")
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertEqual(self.dll_contents(), before)

    # ---- ⑨ 只读包 / ⑩ 落点是目录 ----------------------------------------
    @unittest.skipUnless(os.name == "posix" and os.geteuid() != 0, "需要非 root 的 POSIX 权限位")
    def test_read_only_package_writes_nothing(self):
        before = sorted(p.name for p in self.pkg.iterdir())
        os.chmod(self.pkg, 0o555)
        try:
            r = self.run_launcher("run_isolated.sh", "--no-bwrap")
        finally:
            os.chmod(self.pkg, 0o755)
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("不可写", r.stdout + r.stderr)
        self.assertEqual(sorted(p.name for p in self.pkg.iterdir()), before)

    def test_target_directory_is_refused_without_writes(self):
        (self.pkg / "xmem.dll").unlink()
        (self.pkg / "xmem.dll").mkdir()
        before = sorted(p.name for p in self.pkg.iterdir())
        r = self.run_launcher("run_isolated.sh", "--no-bwrap")
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertTrue((self.pkg / "xmem.dll").is_dir())
        self.assertEqual(sorted(p.name for p in self.pkg.iterdir()), before)
        self.assertFalse((self.pkg / STATE_DIR).exists())

    # ---- ⑪ bench：dry-run 不动包、拒收标记文件 ---------------------------
    def test_bench_helpers_never_write_during_dry_run(self):
        tools = ROOT / "tools"
        try:
            import sys
            if str(tools) not in sys.path:
                sys.path.insert(0, str(tools))
            import bench
        except Exception as exc:                       # fcntl 缺失（Windows）等
            self.skipTest(f"导入 tools/bench.py 失败：{exc}")
        before = {p.name: p.read_bytes() for p in self.pkg.iterdir() if p.is_file()}
        bench.deploy_begin(self.pkg, self.dlls, dry_run=True)
        self.assertFalse((self.pkg / STATE_DIR).exists(), "dry-run 不许写包")
        self.assertEqual({p.name: p.read_bytes() for p in self.pkg.iterdir()
                          if p.is_file()}, before)
        # 包里已是我们的产物时，bench 的部署同样 fail-closed
        (self.pkg / "xmem.dll").write_bytes(MARKER)
        with self.assertRaises(Exception):
            bench.deploy_begin(self.pkg, self.dlls, dry_run=False)

    def test_bench_session_wiring_deploys_once_and_restores(self):
        """wiring：cmd_run 的 try/finally 必须真的"会话开始部署、结束还原"（runs=0 跑一遍）。"""
        try:
            import argparse
            import sys
            if str(ROOT / "tools") not in sys.path:
                sys.path.insert(0, str(ROOT / "tools"))
            import bench
        except Exception as exc:
            self.skipTest(f"导入 tools/bench.py 失败：{exc}")
        before = self.dll_contents()
        # 把 bench 的输出目录/锁都指到临时目录，别在仓库里留东西
        bench.BENCH_DIR = self.base / "bench"
        bench.RUNS_DIR = self.base / "bench" / "runs"
        bench.LOCK_FILE = self.base / "bench" / ".lock"
        bench.emit = lambda *a, **k: None      # 输出里会 relative_to(ROOT)，这里不需要它
        args = argparse.Namespace(
            package=str(self.pkg), dll_dir=str(self.dlls), proton=str(self.proton),
            prefix=str(self.base / "prefix"), no_copy=False, force_run=False,
            tag="t", cache="warm", runs=0, dry_run=False, seconds=1, grace=1,
            max_log_mb=1, kill_all=False)
        rc = bench.cmd_run(args)
        self.assertEqual(rc, 0)
        self.assertEqual(self.dll_contents(), before, "会话结束后必须还原")
        self.assertFalse((self.pkg / STATE_DIR).exists())
        self.assertFalse((self.pkg / LOCK_DIR).exists())


class DeployStateFormat(LauncherFixture):
    """⑫ 状态文件格式契约：bash 与 src/host/main.cpp 必须写同一份字节形状。"""

    def test_state_json_shape(self):
        (self.pkg / "chad.dll").unlink()           # 覆盖 had_original=false / sha256=null 那一支
        r = subprocess.run(self.deploy_cmd("deploy", "--package", str(self.pkg),
                                          "--dll-dir", str(self.dlls), "--owner-pid", "4242"),
                           cwd=self.base, env=self.env, capture_output=True, text=True,
                           encoding="utf-8", errors="replace", timeout=30)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        text = (self.pkg / STATE_DIR / "state.json").read_text(encoding="utf-8")
        lines = text.rstrip("\n").split("\n")
        self.assertEqual(lines[0], "{")
        self.assertEqual(lines[1], '  "v": 1,')
        self.assertRegex(lines[2], r'^  "state": "(deploying|deployed|restoring|restore_failed)",$')
        self.assertRegex(lines[3], r'^  "owner": \{"pid": \d+, "boot": "[^"]*"\},$')
        self.assertEqual(lines[4], '  "entries": {')
        body = lines[5:-2]
        self.assertEqual(len(body), len(SHIMS))
        entry = re.compile(r'^    "([A-Za-z0-9_.]+)": \{"had_original": (true|false), '
                           r'"sha256": (null|"[0-9a-f]{64}")\},?$')
        names = []
        for i, line in enumerate(body):
            m = entry.match(line)
            self.assertIsNotNone(m, f"条目行不符合契约：{line}")
            names.append(m.group(1))
            if m.group(2) == "true":
                self.assertNotEqual(m.group(3), "null")
            else:
                self.assertEqual(m.group(3), "null")
            self.assertEqual(line.endswith(","), i != len(body) - 1, f"逗号位置不对：{line}")
        self.assertEqual(sorted(names), sorted(SHIMS))
        self.assertEqual(lines[-2], "  }")
        self.assertEqual(lines[-1], "}")
        # 合法 JSON，且字段与落盘内容自洽
        doc = json.loads(text)
        self.assertEqual(doc["state"], "deployed")
        self.assertEqual(doc["owner"]["pid"], 4242)
        self.assertEqual(set(doc["entries"]), set(SHIMS))
        self.assertTrue(doc["entries"]["xmem.dll"]["had_original"])
        self.assertIsNone(doc["entries"]["chad.dll"]["sha256"])
        self.assertFalse(doc["entries"]["chad.dll"]["had_original"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
