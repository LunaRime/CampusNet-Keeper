#!/usr/bin/env python3
"""Offline configuration preflight accepts only complete supported settings."""

import os
import subprocess
import sys
import tempfile


def main(exe):
    exe = os.path.abspath(exe)
    cases = [
        ("valid", "username=test\npassword=secret\nauth_url=http://127.0.0.1/\n", 0),
        ("missing password", "username=test\nauth_url=http://127.0.0.1/\n", 4),
        ("malformed", "username=test\npassword=secret\nbroken\n", 4),
        ("https portal", "username=test\npassword=secret\nauth_url=https://example.test/\n", 4),
    ]
    with tempfile.TemporaryDirectory(prefix="cnk-check-config-") as tmp:
        path = os.path.join(tmp, "config")
        for name, body, expected in cases:
            with open(path, "w", encoding="utf-8") as out:
                out.write(body)
            result = subprocess.run([exe, "--check-config", "--config=" + path],
                                    capture_output=True, text=True, timeout=5)
            assert result.returncode == expected, (name, result.returncode, result.stderr)
            assert "secret" not in result.stdout + result.stderr, name
            print("pass:", name)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
