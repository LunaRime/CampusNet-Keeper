#!/usr/bin/env python3
"""A missing log destination returns automatically after it becomes writable."""

import glob
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time


def wait_for(predicate, seconds=15):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(0.1)
    return False


def main(exe):
    exe = os.path.abspath(exe)
    with tempfile.TemporaryDirectory(prefix="cnk-log-recovery-") as tmp:
        blocker = os.path.join(tmp, "disk")
        fallback = os.path.join(tmp, "fallback")
        with open(blocker, "w", encoding="utf-8") as out:
            out.write("disk unavailable")
        configured = os.path.join(blocker, "logs")
        config = os.path.join(tmp, "cnkrouter.conf")
        with open(config, "w", encoding="utf-8") as out:
            out.write("username=test\npassword=test\n")
            out.write("auth_url=http://127.0.0.1:1/\n")
            out.write("probe_url=http://127.0.0.1:1/generate_204\n")
            out.write("probe_timeout=1\nprobe_interval=10\nlog_level=3\n")
            out.write("log_dir=" + configured + "\n")
        env = dict(os.environ, CNK_TEST_FALLBACK_DIR=fallback)
        proc = subprocess.Popen([exe, "--daemon", "--config=" + config],
                                cwd=tmp, env=env, stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)
        try:
            if not wait_for(lambda: bool(glob.glob(os.path.join(fallback, "*.log"))), 8):
                raise AssertionError("initial log was not written to fallback")
            os.unlink(blocker)
            os.mkdir(blocker)

            def recovered():
                files = glob.glob(os.path.join(configured, "*.log"))
                if not files:
                    return False
                return any("日志目录已恢复" in Path(p).read_text(encoding="utf-8")
                           for p in files)

            if not wait_for(recovered):
                raise AssertionError("logger did not return to configured directory")
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
    print("log recovery passed")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
