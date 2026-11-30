#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""仓库脱敏审计（提交前 / CI 必跑）。

背景（2026-10-17 独立审阅 P1，真实教训）：
  原脚本只扫 `docs/evidence/`，于是"文本门禁全绿"的同一次运行里，`docs/design/` 下的
  一张真机截图正含着真实学号与门户地址——**栅格图里的敏感信息对文本模式原理上不可见**。
  所以现在的审计分两段，缺一不可：

  A) 内容扫描
     · `docs/evidence/`：沿用原有的四类通用模式（十六进制 token / 点分地址 / 12 位数字串）；
     · 整个仓库的**文本文件**：再扫一遍高信号模式（学号样数字串、MAC、私有网段地址），
       排除 `.git` / `build*` / `dist` / `build-ui` / `third_party` 等目录。
  B) 资产清单
     仓库内所有图片/压缩包类文件必须登记在 `SAFE_ASSETS` 白名单里（新增截图必须先**人工看图**
     确认是合成数据再登记）——这样"往仓库里塞一张含真实数据的截图"会直接让门禁失败，
     而不是像上次那样静默通过。

设计原则：脚本内不写任何真实值（避免审计工具本身成为泄漏源）；允许清单仅含归一化占位符与
既定的公开值，其余命中一律列出交人工复核。

用法（两种范围**刻意分开**，不要混用）：
  python docs/evidence/audit_redaction.py
      提交内容审计：只查**将进入版本控制的内容**（git 已跟踪 + 未跟踪但未被忽略）。
      本机 logs/ 这类被 .gitignore 排除的原始日志不在此列 —— 它们不会随仓库发布，
      拿它们把门禁刷红只会逼人加白名单，反而放大真实泄漏的风险。
  python docs/evidence/audit_redaction.py --file a.log [b.txt ...]
      指定导出文件审计：显式检查**要分享出去的文件**（脱敏诊断、日志片段）。
      这一档不做白名单豁免（只放过日期串与 0.0.0.0），命中即报。
      显式列出的文件不存在的、不是普通文件的、不可读的、位于排除目录的，
      **一律按失败处理**——静默跳过会让"审计通过"变成假绿。

输出只报**类型与位置**（`路径:行:列 类型`），不打印命中的原始值：
审计结果本身经常贴进 issue / CI 日志，打印原值等于二次泄漏。
文件级问题（不存在 / 不可读 / 二进制）行列为 `0:0`。

退出码：0=通过；1=有待复核项或显式指定的文件不可审计；2=用法错误。
"""
import os
import re
import subprocess
import sys

# ---------------------------------------------------------------- 允许清单
# 全部为归一化占位符或既定公开值
SAFE_HEX8 = {
    "0a000064",  # 归一化后的客户端 IP（10.0.0.100）之十六进制
    "ac120106",  # 门户服务器地址（10.0.0.1）之十六进制——按策略保留
    # router-log-sample.log 里 olmac / ss1 的 mask_id() 摘要占位（虚构值，非真实设备）
    "3f2a91c7",  # olmac
    "8b41d0e6",  # ss1
}
SAFE_HEX12 = {
    "000000000000",  # 设备标识清零占位
    "202400000000",  # 脱敏账号占位
}
SAFE_QUADS = {
    "10.0.0.1", "10.0.0.100", "192.168.100.100", "10.10.10.10",
    "0.0.0.0", "000.000.000.000", "1.1.1.1", "127.0.0.1",
    # 文档/单测里的示例地址（RFC1918 样例，非真实环境）
    "10.0.0.5", "10.0.0.9", "10.1.2.3",
    # OpenWrt 出厂默认 LAN 网关：全世界每一台刷了 OpenWrt 的设备都是它，
    # 不携带任何院校信息（router/scripts/install_openwrt.sh 的示例）
    "192.168.1.1",
}
SAFE_NUM12 = {"202400000000", "000000000000"}
# 仓库内允许长期保留的二进制资产（新增前必须人工看图确认是合成/公开内容）
SAFE_ASSETS = {
    "assets/app.ico",
    "assets/app-preview.png",
    "docs/design/ui-shell-20261016.png",
    "docs/design/ui-settings-20261016.png",
    "docs/design/ui-task25-20261016.png",
    "docs/design/ui-real-daemon-20261017-redacted.png",  # 真机截图，已打码
}
SAFE_MACS = {"00-00-00-00-00-00", "00:00:00:00:00:00"}
SAFE_STUDENTISH = {
    "202400000000", "202400000001",          # 单测/自检里的合成账号
    "20230000000",                           # spec 里的示例学号
}
# 审计脚本自身不参与内容扫描：白名单里的占位值本来就会被自己的模式命中
SELF_PATH = "docs/evidence/audit_redaction.py"

# ---------------------------------------------------------------- 模式（通用，不含真实值）
RE_HEX12 = re.compile(rb"(?<![0-9A-Fa-f])([0-9A-Fa-f]{12})(?![0-9A-Fa-f])")
RE_HEX8 = re.compile(rb"(?<![0-9A-Fa-f])([0-9A-Fa-f]{8})(?![0-9A-Fa-f])")
RE_QUAD = re.compile(rb"\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}")
RE_NUM12 = re.compile(rb"(?<![0-9A-Za-z])(\d{12})(?![0-9A-Za-z])")
# 纯数字且形如 19xx/20xx + 月 + 日 的 8 位 token 视为公开日期（门户页面注释/文件名常见）
RE_DATE8 = re.compile(r"(19|20)\d{2}(0[1-9]|1[0-2])(0[1-9]|[12]\d|3[01])")
# 高信号模式（仓库全文扫描用）
RE_STUDENTISH = re.compile(rb"(?<![0-9A-Za-z])((?:19|20)\d{2}\d{6,8})(?![0-9A-Za-z])")
RE_MAC = re.compile(rb"(?i)(?<![0-9a-f])([0-9a-f]{2}(?:[:-][0-9a-f]{2}){5})(?![0-9a-f])")
RE_PRIVATE_QUAD = re.compile(rb"\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}")
# 导出文件里的凭据/账号键值对（`password=...`、`username=...`）
RE_SECRET_PAIR = re.compile(
    rb"(?i)\b(password|passwd|pwd|token|secret|userid|username|user|account)=([^\s&,;\"\']+)")

ASSET_SUFFIXES = (".png", ".jpg", ".jpeg", ".gif", ".bmp", ".ico", ".webp", ".zip", ".7z")
SKIP_DIRS = {".git", "build", "build-m1", "build-ui", "dist", "third_party",
             ".workbuddy", ".superpowers", "node_modules", ".vs"}

EVIDENCE_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(os.path.dirname(EVIDENCE_DIR))


def looks_like_date8(token):
    return RE_DATE8.fullmatch(token) is not None


def is_private_quad(token):
    parts = token.split(".")
    if len(parts) != 4 or not all(p.isdigit() for p in parts):
        return False
    a, b = int(parts[0]), int(parts[1])
    if a == 10:
        return True
    if a == 172 and 16 <= b <= 31:
        return True
    if a == 192 and b == 168:
        return True
    return False


def is_text(data):
    return b"\x00" not in data[:8192]


def finding_at(data, kind, offset):
    """命中项只保留类型与位置（行/列从 1 起，列按字节计）。"""
    last_nl = data.rfind(b"\n", 0, offset)
    return (kind, data.count(b"\n", 0, offset) + 1, offset - last_nl)


def scan_evidence(data):
    """docs/evidence/ 的原有四类模式。"""
    findings = []
    for m in RE_HEX12.finditer(data):
        t = m.group(1).decode()
        if t.lower() not in SAFE_HEX12:
            findings.append(finding_at(data, "hex12", m.start(1)))
    for m in RE_HEX8.finditer(data):
        t = m.group(1).decode()
        if t.lower() in SAFE_HEX8:
            continue
        if t.isdigit() and looks_like_date8(t):
            continue  # 公开日期串
        findings.append(finding_at(data, "hex8", m.start(1)))
    for m in RE_QUAD.finditer(data):
        t = m.group().decode()
        if t not in SAFE_QUADS:
            findings.append(finding_at(data, "quad", m.start()))
    for m in RE_NUM12.finditer(data):
        t = m.group(1).decode()
        if t not in SAFE_NUM12:
            findings.append(finding_at(data, "num12", m.start(1)))
    return findings


def scan_repo_text(data):
    """仓库全文的高信号模式：学号样数字串 / MAC / 私有网段地址。"""
    findings = []
    for m in RE_STUDENTISH.finditer(data):
        t = m.group(1).decode()
        if t in SAFE_STUDENTISH:
            continue
        if looks_like_date8(t):
            continue
        findings.append(finding_at(data, "student-ish", m.start(1)))
    for m in RE_MAC.finditer(data):
        t = m.group(1).decode()
        if t.lower() in SAFE_MACS:
            continue
        findings.append(finding_at(data, "mac", m.start(1)))
    for m in RE_PRIVATE_QUAD.finditer(data):
        t = m.group().decode()
        if t in SAFE_QUADS or not is_private_quad(t):
            continue
        findings.append(finding_at(data, "private-ip", m.start()))
    return findings


def rel_posix(path):
    try:
        rel = os.path.relpath(path, REPO_ROOT)
    except ValueError:          # Windows 跨盘符：relpath 直接抛异常
        rel = path
    return rel.replace(os.sep, "/")


def skip(path):
    try:
        rel = os.path.relpath(path, REPO_ROOT)
    except ValueError:
        return False            # 仓库外，排除目录不适用
    if rel == ".." or rel.startswith(".." + os.sep):
        return False            # 仓库外的绝对路径不能被 "build" 等同名目录误伤
    return any(part in SKIP_DIRS for part in rel.split(os.sep))


def git_paths(*args):
    out = subprocess.run(["git", "-C", REPO_ROOT, "ls-files", "-z", *args],
                         capture_output=True)
    if out.returncode != 0:
        raise SystemExit("提交内容审计需要 git（请在仓库内运行）")
    return [p for p in out.stdout.decode("utf-8", "replace").split("\0") if p]


def repo_files_for_audit():
    """将进入版本控制的内容 = 已跟踪 + 未跟踪但未被忽略。

    刻意不用 glob 扫磁盘：`.gitignore` 里的本机日志（logs/）、构建产物都不是发布内容，
    把它们算进「提交内容审计」只会逼人加白名单 —— 而白名单一旦为真实值开口，
    真正的泄漏也就随手放行了。
    """
    return sorted(set(git_paths()) | set(git_paths("--others", "--exclude-standard")))


def scan_export_strict(data):
    """导出文件审计：**不做白名单豁免**（只跳日期串与 0.0.0.0）。

    这档是「我要把这个文件发出去」的最后一道闸，占位符本来就不该出现在里面。
    """
    findings = []
    for m in RE_SECRET_PAIR.finditer(data):
        findings.append(finding_at(data, "secret", m.start()))
    for m in RE_STUDENTISH.finditer(data):
        t = m.group(1).decode()
        if not looks_like_date8(t):
            findings.append(finding_at(data, "student-ish", m.start(1)))
    for m in RE_NUM12.finditer(data):
        t = m.group(1).decode()
        if not looks_like_date8(t):
            findings.append(finding_at(data, "num12", m.start(1)))
    for m in RE_MAC.finditer(data):
        findings.append(finding_at(data, "mac", m.start(1)))
    for m in RE_PRIVATE_QUAD.finditer(data):
        t = m.group().decode()
        if t != "0.0.0.0" and is_private_quad(t):
            findings.append(finding_at(data, "private-ip", m.start()))
    return findings


def emit(rel, kind, line=0, col=0, note=""):
    """只输出路径、行/列与类型；note 必须是固定文案，不能拼接命中值。"""
    print("%s:%d:%d %s%s" % (rel, line, col, kind, (" " + note) if note else ""))


def load_target(path):
    """显式指定文件的严格读取。返回 (data, kind, 原因)，data=None 即不可审计。"""
    if not os.path.exists(path):
        return None, "missing", "显式指定的文件不存在"
    if not os.path.isfile(path):
        return None, "not-a-file", "显式指定的路径不是普通文件"
    if skip(path):
        return None, "skipped", "位于审计排除目录，未扫描"
    try:
        with open(path, "rb") as f:
            return f.read(), "", ""
    except OSError as exc:
        return None, "unreadable", "无法读取（%s）" % (exc.strerror or "IO 错误")


def main(argv):
    total = 0
    blocked = 0

    if "--file" in argv:
        i = argv.index("--file")
        extra = argv[i + 1:]
        if not extra:
            print("用法：audit_redaction.py --file <要分享的文件> [...]")
            return 2
        targets = [(p, rel_posix(os.path.abspath(p))) for p in extra]
        mode = "export"
    else:
        targets = [(os.path.join(REPO_ROOT, rel), rel) for rel in repo_files_for_audit()]
        mode = "tracked"

    for path, rel in targets:
        if mode == "export":
            data, kind, why = load_target(path)
            if data is None:
                emit(rel, kind, 0, 0, why)
                blocked += 1
                continue
        else:
            if not os.path.isfile(path) or skip(path):
                continue
            try:
                with open(path, "rb") as f:
                    data = f.read()
            except OSError:
                data = None
            if data is None:
                continue

        if mode == "export":
            if not is_text(data):
                emit(rel, "binary", 0, 0, "导出文件必须是文本；图片请人工看图")
                blocked += 1
                continue
            for kind, line, col in scan_export_strict(data):
                emit(rel, kind, line, col)
                total += 1
            continue

        # 提交内容审计：B) 资产清单 A) 内容扫描（原有两段）
        if rel.lower().endswith(ASSET_SUFFIXES):
            if rel not in SAFE_ASSETS:
                emit(rel, "asset", 0, 0,
                     "未登记资产：请人工看图确认无真实数据后加入 SAFE_ASSETS")
                total += 1
            continue

        if rel == SELF_PATH:
            continue
        if rel.startswith("docs/evidence/"):
            for kind, line, col in scan_evidence(data):
                emit(rel, kind, line, col)
                total += 1
        if is_text(data):
            for kind, line, col in scan_repo_text(data):
                emit(rel, kind, line, col)
                total += 1

    print("-" * 60)
    scope = "指定导出文件" if mode == "export" else "提交内容（git 跟踪 + 未忽略的新增）"
    if blocked:
        print("[%s] 不可审计 %d 项：显式指定的文件必须存在、是普通文件、可读且未被排除。"
              % (scope, blocked))
    if total:
        if mode == "export":
            print("[%s] 待人工复核 %d 项：逐项确认不是真实值再分享，否则先修复。"
                  % (scope, total))
        else:
            print("[%s] 待人工复核 %d 项：判定为占位符/公开值则放行，否则先修复再提交。"
                  % (scope, total))
            print("⚠ 图片类命中是「未登记资产」：文本模式看不见图里的内容，必须逐张打开确认。")
    if total or blocked:
        return 1
    print("[%s] 通过：未发现待复核项。" % scope)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
