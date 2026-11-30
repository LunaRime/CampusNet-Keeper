#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""audit_redaction.py --file 的行为回归（P0）。

覆盖两条必须成立的契约：
  1. 命中项只报类型与位置，输出里不得出现原始 MAC / 密码值；
  2. 显式指定的文件不存在（以及不可读/被排除）时，必须非零退出。

MAC 与密码在运行时拼装，测试源码本身不含敏感字面量。
"""
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "audit_redaction.py")
REPO_ROOT = os.path.dirname(os.path.dirname(HERE))


def run_audit(*args):
    env = dict(os.environ)
    # CI 的 Windows 控制台默认不是 UTF-8；脚本输出中文
    env["PYTHONIOENCODING"] = "utf-8"
    env["PYTHONUTF8"] = "1"
    return subprocess.run(
        [sys.executable, SCRIPT, *args],
        capture_output=True, text=True, encoding="utf-8",
        errors="replace", env=env, timeout=60,
    )


class AuditFileModeTest(unittest.TestCase):
    def test_reports_position_without_raw_values(self):
        mac = ":".join(["02", "1a", "2b", "3c", "4d", "5e"])
        secret = "synthetic-only-" + "not-a-real-password"
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "router-export.log")
            with open(path, "w", encoding="utf-8", newline="\n") as f:
                f.write("2026-11-30 12:00:00 BEGIN arp=10.0.0.1 dev wan "
                        "lladdr %s REACHABLE\n" % mac)
                f.write("2026-11-30 12:00:01 login password=%s\n" % secret)

            r = run_audit("--file", path)
            out = r.stdout + r.stderr
            self.assertEqual(r.returncode, 1, out)
            self.assertNotIn(mac, out, "审计输出泄露了 MAC 原值")
            self.assertNotIn(secret, out, "审计输出泄露了密码原值")
            self.assertNotIn("10.0.0.1", out, "审计输出泄露了私有 IP 原值")
            self.assertNotIn("Traceback", out)
            self.assertIn("mac", out)
            self.assertIn("secret", out)
            self.assertIn(":1:", out)      # MAC 在第 1 行
            self.assertIn(":2:", out)      # 密码在第 2 行

    def test_missing_file_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "does-not-exist.log")
            r = run_audit("--file", path)
            out = r.stdout + r.stderr
            self.assertNotEqual(r.returncode, 0, "不存在的文件被静默跳过：%s" % out)
            self.assertIn("missing", out)
            self.assertIn("显式指定的文件不存在", out)
            self.assertNotIn("通过", out)

    def test_directory_argument_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            r = run_audit("--file", tmp)
            out = r.stdout + r.stderr
            self.assertNotEqual(r.returncode, 0, "目录被当成文件静默通过：%s" % out)
            self.assertIn("not-a-file", out)

    def test_explicit_skipped_file_fails(self):
        # .git/config 一定在排除目录里；只报位置，不读内容
        path = os.path.join(REPO_ROOT, ".git", "config")
        if not os.path.isfile(path):
            self.skipTest("没有 .git/config（非 git 检出）")
        r = run_audit("--file", path)
        out = r.stdout + r.stderr
        self.assertNotEqual(r.returncode, 0, "被排除的文件被静默跳过：%s" % out)
        self.assertIn("skipped", out)


if __name__ == "__main__":
    unittest.main(verbosity=2)
