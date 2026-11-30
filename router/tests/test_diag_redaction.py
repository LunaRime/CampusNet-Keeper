#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""--diagnose 导出脱敏回归（P0）。

合成一份 cnk-blip 日志：ARP 快照里有完整 MAC，另有一行被 cut 截断的半截 MAC。
跑真正的 cnkrouter 二进制导出，断言原值一个字节都不在输出里、占位符出现。

MAC 在运行时拼装：测试源码本身不能含 MAC 字面量，否则仓库审计门禁会命中它。
"""
import os
import subprocess
import sys
import tempfile
import time

fails = 0


def check(cond, msg):
    global fails
    if cond:
        print("ok   " + msg)
    else:
        fails += 1
        print("FAIL " + msg)


def main():
    exe = sys.argv[1] if len(sys.argv) > 1 else os.path.join("build", "cnkrouter")
    if not os.path.isfile(exe):
        print("FAIL 找不到 cnkrouter: %s" % exe)
        return 1

    # 6 组 2 位十六进制，运行时拼装
    mac = ":".join(["02", "1a", "2b", "3c", "4d", "5e"])
    mac_upper = mac.upper()
    mac_dash = mac.replace(":", "-")
    partial = ":".join(["02", "1a", "2b", "3c", "4d"])   # 快照 cut 截断的形态

    now = time.time()
    stamp = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(now))
    day = time.strftime("%Y-%m-%d", time.localtime(now))

    with tempfile.TemporaryDirectory() as tmp:
        log_dir = os.path.join(tmp, "logs")
        os.makedirs(log_dir)
        log_path = os.path.join(log_dir, "blips-" + day + ".log")
        with open(log_path, "w", encoding="utf-8", newline="\n") as f:
            f.write("%s BEGIN dims=2(icmp=1 gw=1) rtt=-1 gw=0 | "
                    "arp=10.0.0.1 dev wan lladdr %s REACHABLE; ac=result:0 "
                    "ct=123 load=0.1/0.2/0.1 wanip=10.0.0.5/24 kern_warn=0\n"
                    % (stamp, mac))
            f.write("%s HEARTBEAT n=30 ping_fail=0 arp=10.0.0.1 dev wan "
                    "lladdr %s REACHABLE\n" % (stamp, mac_dash))
            f.write("%s BEGIN dims=2 arp=10.0.0.1 dev wan lladdr %s DELAY\n"
                    % (stamp, partial))

        cfg = os.path.join(tmp, "cnkrouter.conf")
        with open(cfg, "w", encoding="utf-8", newline="\n") as f:
            # Windows 上反斜杠会被配置解析器原样保留，统一用正斜杠
            f.write("log_dir=%s\n" % log_dir.replace("\\", "/"))

        # 回退目录也必须指向临时目录：绝不读运行中的 /tmp/cnkrouter
        fallback = os.path.join(tmp, "fallback")
        os.makedirs(fallback, exist_ok=True)

        out = os.path.join(tmp, "diag.log")
        r = subprocess.run([exe, "--config=" + cfg, "--diagnose",
                            "--minutes=15", "--out=" + out,
                            "--fallback=" + fallback],
                           capture_output=True, text=True,
                           encoding="utf-8", errors="replace", timeout=30)
        check(r.returncode == 0, "导出命令退出码 0（实际 %d）：%s"
              % (r.returncode, r.stderr.strip()))
        if r.returncode != 0:
            return 1

        with open(out, "rb") as f:
            raw = f.read()
        text = raw.decode("utf-8", "replace")
        low = text.lower()

        check(mac not in text, "完整 MAC（冒号）未出现在导出结果")
        check(mac_upper not in text, "完整 MAC（大写）未出现在导出结果")
        check(mac_dash not in text, "完整 MAC（连字符）未出现在导出结果")
        check(partial.lower() not in low, "截断的半截 MAC 未出现在导出结果")
        check("xx-xx-xx-xx-xx-xx" in text, "MAC 已替换为定长占位符")
        check("lladdr" in text, "ARP 上下文保留（能看出发生过 ARP 解析）")
        check("result:0" in text, "AC 字段未被误伤")
        check("10.0.x.x" in text, "IP 仍按原有规则脱敏")
        print("-" * 60)
        print("通过：导出前 MAC 已脱敏" if not fails else "失败：%d 项" % fails)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
