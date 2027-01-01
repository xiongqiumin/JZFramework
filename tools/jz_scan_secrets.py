#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
扫描仓库中的敏感信息: 私钥文件、API key/token、密码、数据库连接串、公网 IP 等。

现成方案对比:
  - detect-secrets (pip install detect-secrets): Python 生态里最常用的扫描器,
    支持熵检测和 baseline, 适合接入 CI; 规则偏通用, 仍会误报测试夹具。
  - gitleaks / trufflehog: Go 写的 CLI, 规则更全, 能扫 Git 历史, 但需额外安装。
  - yara-python: 用 YARA 规则做自定义匹配, 适合安全团队维护规则库。
  - GitPython: 只负责 Git 操作, 检测规则仍需自己写。

本脚本零第三方依赖, 用标准库快速扫描当前工作树; 默认跳过 build/ 和所有 Git 忽略的
文件, 需要时用 --scan-ignored 包含它们。输出默认脱敏, 可生成 JSON 报告并按严重级别
设置退出码。

用法:
  python tools/jz_scan_secrets.py
  python tools/jz_scan_secrets.py --fail-on medium
  python tools/jz_scan_secrets.py --scan-ignored
  python tools/jz_scan_secrets.py --all-ips --json secrets-report.json
  python tools/jz_scan_secrets.py /path/to/repo --fail-on none

退出码:
  0 = 未达到 --fail-on 级别; 1 = 达到或超过; 2 = 扫描参数/仓库路径错误。
"""
import argparse
import fnmatch
import ipaddress
import json
import math
import os
import re
import subprocess
import sys
from dataclasses import asdict, dataclass

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

DEFAULT_SKIP_DIRS = {
    ".git", ".svn", ".hg", "build", "node_modules", ".venv", "venv",
    "__pycache__", ".pytest_cache", ".mypy_cache", ".idea", ".vscode",
}

# 按文件名直接跳过(连读都不读), 也不进"跳过文件"摘要 —— 第三方单体源码/文档不属于本仓库
# 自己的内容, 扫它只会刷一屏噪声。
#   sqlite3.h / sqlite3.c: SQLite 的 amalgamation(单文件几 MB), 里面有大量 /home/... 示例路径
#   与内置文本; 其中 sqlite3.c 体积本身就超过 max-file-mb, 以前会以 "too_large" 出现在
#   "跳过文件"里 —— 那是扫描器的账, 不是它的身份, 所以改成按名字静默过滤。
#   test_https.cpp / test_https_mtls.cpp: 内嵌自签测试用的证书与 EC 私钥(握手夹具), 全仓只有
#   test/http_server/ 下这两个文件叫这个名。注意是按名字跳过: 以后别处再出现同名文件也扫不到。
SKIP_FILENAMES = {
    "sqlite3.h",
    "sqlite3.c",
    "test_https.cpp",
    "test_https_mtls.cpp",
}

SKIP_EXTENSIONS = {
    ".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp", ".ico", ".svg",
    ".pdf", ".zip", ".gz", ".tar", ".bz2", ".xz", ".7z", ".rar",
    ".mp3", ".mp4", ".wav", ".avi", ".mov",
    ".ttf", ".otf", ".woff", ".woff2", ".eot",
    ".o", ".obj", ".a", ".lib", ".so", ".dylib", ".dll", ".exe", ".pdb", ".ilk",
    ".pyc", ".class", ".jar", ".bin", ".dat", ".db", ".sqlite", ".sqlite3",
}

SUSPICIOUS_FILENAMES = [
    ".env", ".env.*", "*.key", "*.pem", "*.p12", "*.pfx", "*.jks",
    "*.keystore", "*.kdbx", "id_rsa*", "id_dsa*", "id_ecdsa*", "id_ed25519*",
    "*credential*", "*secret*", "*passwd*", "*password*",
]

# 本机绝对路径: 不是凭据, 但会把机器用户名/目录结构带进仓库, 按 LOW 报。
# 只抓 Windows 盘符路径和 /Users|/home 下的家目录路径, 避免把 /test/、/docs/ 这类文档路径全报出来。
LOCAL_ABSOLUTE_PATH_RE = re.compile(
    r"(?<![A-Za-z0-9_])(?:[A-Za-z]:[\\/]|/(?:Users|home)/)[^\r\n\"'<>|`]+",
    re.IGNORECASE)
# 固定示例/夹具路径不算隐私, 按"形态"放行:
#   * 盘符根(c:\ 、c:/ 、c:/(...) —— 不涉及用户名与目录结构)
#   * c:/temp* 这类临时目录兜底路径(含测试里当临时目录用的 c:/TempForTest)
#   * c:/a/b[/c] 这类纯占位路径
#   * c:/windows/... 系统目录(如 c:/windows/fonts/arialbd.ttf、c:/windows/temp):
#     第三方头文件/系统兜底路径里出现, 同样不含用户名与目录结构
ALLOWED_ABSOLUTE_PATH_RE = re.compile(
    r"(?i)^[A-Za-z]:[\\/]+(?:(?:temp|tmp)[a-z0-9_]*"
    r"|a[\\/]+b(?:[\\/]+c)?"
    r"|windows(?=[\\/]|$)"
    r")?(?=[\\/\"'\s(]|$)")
# C/C++ 格式串里的转义序列误报: printf("...%d:\n", ...) 会被识别成盘符路径 `d:\n`
# (quickjs.c:2937)。盘符后只有单个转义字符的不是路径。
C_ESCAPE_AFTER_DRIVE_RE = re.compile(r"^[A-Za-z]:[\\/][nrtvfb0\\'\"]$")
# 形态规则盖不住的夹具字面量: 整段相等才算, 不做前缀放行。
#   c:/x     —— 测试里"已经是 Windows 路径 / 相对路径"的单字母占位
#   c:/...   —— 注释里的写法 `/c/... -> C:/...`
#   d:/work  —— bash 路径翻译断言里的另一个盘符
#   c:/a、c:/a/b.txt、c:/../x、c:/c/tmp/x —— path 包装文档里的占位示例
ALLOWED_ABSOLUTE_PATHS = {
    "c:/x", "c:/...", "d:/work",
    "c:/a", "c:/a/b.txt", "c:/../x", "c:/c/tmp/x",
}

# 高置信规则: 命中即说明是某种凭据/密钥材料, 不依赖熵判断。
PATTERNS = [
    ("PRIVATE_KEY", re.compile(
        r"-----BEGIN (?:RSA |EC |DSA |OPENSSH |ENCRYPTED )?PRIVATE KEY-----"), "HIGH"),
    ("AWS_ACCESS_KEY", re.compile(r"\b(?:AKIA|ASIA)[0-9A-Z]{16}\b"), "HIGH"),
    ("GITHUB_CLASSIC_TOKEN", re.compile(r"\bgh[pousr]_[A-Za-z0-9_]{30,}\b"), "HIGH"),
    ("GITHUB_FINE_TOKEN", re.compile(r"\bgithub_pat_[A-Za-z0-9_]{40,}\b"), "HIGH"),
    ("OPENAI_KEY", re.compile(r"(?<![A-Za-z0-9])sk-[A-Za-z0-9_-]{20,}\b"), "HIGH"),
    ("SLACK_TOKEN", re.compile(r"\bxox[baprs]-[A-Za-z0-9-]{10,}\b"), "HIGH"),
    ("GOOGLE_API_KEY", re.compile(r"\bAIza[0-9A-Za-z_-]{35}\b"), "HIGH"),
    ("JWT", re.compile(
        r"\beyJ[A-Za-z0-9_-]{5,}\.[A-Za-z0-9_-]{5,}\.[A-Za-z0-9_-]{5,}\b"), "HIGH"),
    ("DB_URL_WITH_CREDENTIALS", re.compile(
        r"(?i)\b(?:mongodb(?:\+srv)?|postgres(?:ql)?|mysql|redis|amqp|mssql)://"
        r"[^\s/@:]+:[^\s/@]+@"), "HIGH"),
    ("HTTP_BASIC_AUTH_URL", re.compile(
        r"(?i)\bhttps?://[^\s/@:]+:[^\s/@]+@"), "MEDIUM"),
    ("LOCAL_ABSOLUTE_PATH", LOCAL_ABSOLUTE_PATH_RE, "LOW"),
]

# 通用赋值: "token": "xxx", password = "xxx", API_KEY: xxx 等。
ASSIGN_RE = re.compile(
    r'(?i)\b(api[_-]?key|secret[_-]?key|access[_-]?key|private[_-]?key|'
    r'client[_-]?secret|token|password|passwd|credential|authorization|bearer)\b'
    r'\s*[:=]\s*(["\'])([A-Za-z0-9_+/\-=@.:~]{6,})\2'
)

IPV4_RE = re.compile(
    r"\b(?:(?:25[0-5]|2[0-4]\d|1?\d?\d)\.){3}"
    r"(?:25[0-5]|2[0-4]\d|1?\d?\d)\b")
IP_CONTEXT_RE = re.compile(
    r"(?i)\b(ip|host|server|addr|address|dns|url|bind|connect|peer|listen|remote|proxy)\b")
# 公共 DNS 示例地址, 不是目标环境信息。
ALLOWED_PUBLIC_IPS = {"8.8.8.8", "223.5.5.5"}
# 代理 URL 语法说明, 不是凭据。
ALLOWED_HTTP_AUTH_SYNTAX = "http://[user:pass@]host:port"

TEST_HINTS = (
    "/test/", "/tests/", "test_", "_test.", "/docs/", "/doc/",
    "example", "sample", "fixture", "benchmark", "fake", "mock", "demo", "simulator",
)
PLACEHOLDER_RE = re.compile(
    r"(?i)(placeholder|example|sample|dummy|fake|mock|changeme|your[_-]?"
    r"|todo|wrong|test|user:pass|sk-[*]{2,}|<[^>]+>|^\*{2,}$|^[xX._-]+$)")
# 固定测试值, 不是真实凭据。jz-test-token 是 test/ 下 token 类夹具的统一取值
# (ws 联调 server/client/index.html、frp token 鉴权), 改夹具取值要同步改这里。
ALLOWED_SECRET_VALUES = {"123456", "jz-test-token"}

SEVERITY_RANK = {"LOW": 1, "MEDIUM": 2, "HIGH": 3}


@dataclass
class Finding:
    severity: str
    kind: str
    path: str
    line: int
    detail: str
    value: str
    git: str


def shannon_entropy(text):
    if not text:
        return 0.0
    freq = {}
    for ch in text:
        freq[ch] = freq.get(ch, 0) + 1
    n = len(text)
    return -sum((c / n) * math.log2(c / n) for c in freq.values())


def redact(value):
    """脱敏: 只保留少量前缀, 不输出完整值。"""
    v = str(value).strip().replace("\n", "\\n").replace("\r", "\\r")
    if not v:
        return "<empty>"
    if len(v) <= 8:
        return "*" * len(v)
    m = re.match(r"^[A-Za-z0-9_+.@-]{1,6}", v)
    prefix = m.group(0) if m else ""
    return "{}…<redacted:{}>".format(prefix, len(v))


def looks_placeholder(value):
    return bool(PLACEHOLDER_RE.search(value or ""))


def is_allowed_absolute_path(value):
    """夹具/占位路径: 先按形态(盘符根、临时目录、a/b/c), 再按显式字面量表。"""
    v = (value or "").strip()
    if ALLOWED_ABSOLUTE_PATH_RE.match(v) or C_ESCAPE_AFTER_DRIVE_RE.match(v):
        return True
    return v.lower().rstrip("/\\") in ALLOWED_ABSOLUTE_PATHS


def is_testish(rel_path, line_text=""):
    lowered = rel_path.lower()
    if any(h in lowered for h in TEST_HINTS):
        return True
    return bool(re.search(
        r"(?i)(test|example|sample|dummy|fake|mock|placeholder|仅用于测试|测试用)",
        line_text or ""))


def relpath(path, root):
    return os.path.relpath(path, root).replace(os.sep, "/")


def git_sets(root):
    """返回 (tracked, ignored) 相对路径集合; 非 Git 仓库返回空集合。"""
    tracked, ignored = set(), set()
    if not os.path.isdir(os.path.join(root, ".git")):
        return tracked, ignored

    def read_set(args):
        try:
            out = subprocess.check_output(
                ["git", "-C", root] + args, stderr=subprocess.DEVNULL)
        except (OSError, subprocess.CalledProcessError):
            return set()
        return {
            p.decode("utf-8", "replace").replace(os.sep, "/")
            for p in out.split(b"\0") if p
        }

    tracked = read_set(["ls-files", "-z"])
    ignored = read_set(["ls-files", "--others", "--ignored", "--exclude-standard", "-z"])
    return tracked, ignored


def git_label(rel, tracked, ignored):
    if rel in tracked:
        return "tracked"
    if rel in ignored:
        return "ignored"
    return "untracked"


def ignored_prefixes(ignored):
    """由 Git 忽略文件集合推导应剪枝的目录前缀。"""
    prefixes = set()
    for rel in ignored:
        parts = rel.split("/")
        for i in range(1, len(parts)):
            prefixes.add("/".join(parts[:i]))
    return prefixes


def suspicious_filename(name):
    return any(fnmatch.fnmatch(name, pat) for pat in SUSPICIOUS_FILENAMES)


def read_text(path, max_bytes):
    with open(path, "rb") as f:
        data = f.read(max_bytes + 1)
    if len(data) > max_bytes:
        return None, "too_large"
    if b"\0" in data:
        return None, "binary"
    return data.decode("utf-8", "replace"), ""


def line_at(text, line_no):
    lines = text.splitlines()
    if 1 <= line_no <= len(lines):
        return lines[line_no - 1]
    return ""


def line_number(text, pos):
    return text.count("\n", 0, pos) + 1


def scan_file(rel, text, tracked, ignored, all_ips):
    findings = []
    git = git_label(rel, tracked, ignored)
    if suspicious_filename(os.path.basename(rel)):
        base_sev = "HIGH" if rel.lower().endswith(
            (".key", ".pem", ".p12", ".pfx", ".jks", ".keystore")) or rel.startswith(".env") else "MEDIUM"
        findings.append(Finding(
            base_sev, "SUSPICIOUS_FILENAME", rel, 1,
            "疑似凭据文件名", "<filename>", git))

    for kind, pattern, base_sev in PATTERNS:
        for m in pattern.finditer(text):
            if kind == "LOCAL_ABSOLUTE_PATH" and is_allowed_absolute_path(m.group(0)):
                continue
            line_no = line_number(text, m.start())
            line_text = line_at(text, line_no)
            if kind == "HTTP_BASIC_AUTH_URL" and ALLOWED_HTTP_AUTH_SYNTAX in line_text:
                continue
            sev = "LOW" if looks_placeholder(m.group(0)) or is_testish(rel, line_text) else base_sev
            findings.append(Finding(
                sev, kind, rel, line_no,
                "{}: {}".format(kind, redact(m.group(0))), m.group(0), git))

    for m in ASSIGN_RE.finditer(text):
        field, _quote, value = m.group(1), m.group(2), m.group(3)
        if value in ALLOWED_SECRET_VALUES:
            continue
        line_no = line_number(text, m.start())
        line_text = line_at(text, line_no)
        if looks_placeholder(value) or is_testish(rel, line_text):
            sev = "LOW"
        elif len(value) >= 12 and shannon_entropy(value) >= 3.5:
            sev = "HIGH"
        else:
            sev = "MEDIUM"
        findings.append(Finding(
            sev, "GENERIC_SECRET_ASSIGNMENT", rel, line_no,
            "{} = {}".format(field, redact(value)), value, git))

    for m in IPV4_RE.finditer(text):
        ip = m.group(0)
        if ip in ALLOWED_PUBLIC_IPS:
            continue
        try:
            parsed = ipaddress.ip_address(ip)
        except ValueError:
            continue
        if not all_ips and not parsed.is_global:
            continue
        line_no = line_number(text, m.start())
        line_text = line_at(text, line_no)
        if not all_ips and (not IP_CONTEXT_RE.search(line_text) or "RFC" in line_text):
            continue
        findings.append(Finding(
            "LOW", "PUBLIC_IP" if parsed.is_global else "PRIVATE_IP",
            rel, line_no, "IP 地址: {}".format(ip), ip, git))

    return findings


def walk(root, skip_dirs, max_bytes, all_ips, tracked, ignored, scan_ignored):
    findings = []
    skipped = []
    ignored_dirs = set() if scan_ignored else ignored_prefixes(ignored)
    for dirpath, dirnames, filenames in os.walk(root, followlinks=False):
        dirnames[:] = [
            d for d in dirnames
            if d not in skip_dirs
            and relpath(os.path.join(dirpath, d), root).replace(os.sep, "/") not in ignored_dirs
        ]
        for name in filenames:
            if name == os.path.basename(__file__) or name in SKIP_FILENAMES:
                continue
            path = os.path.join(dirpath, name)
            if not os.path.isfile(path) or os.path.islink(path):
                continue
            if name.endswith(".min.js") or os.path.splitext(name)[1].lower() in SKIP_EXTENSIONS:
                continue
            rel = relpath(path, root)
            if not scan_ignored and rel in ignored:
                continue
            text, err = read_text(path, max_bytes)
            if err:
                skipped.append((rel, err))
                continue

            findings.extend(scan_file(rel, text, tracked, ignored, all_ips))

    return findings, skipped


def print_report(findings, skipped, root):
    order = sorted(findings, key=lambda f: (f.path, f.line, f.kind))
    for f in order:
        print("{}:{}  {}  git={}  {}".format(
            f.path, f.line, f.kind, f.git, f.detail))
    if skipped:
        print("\n跳过文件 {} 个(过大/二进制):".format(len(skipped)))
        for rel, err in skipped[:20]:
            print("  - {} ({})".format(rel, err))
        if len(skipped) > 20:
            print("  ... 其余 {} 个".format(len(skipped) - 20))
    print("\n扫描目录: {}".format(root))
    print("结果: {} 项".format(len(findings)))


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="扫描仓库中的敏感信息(零第三方依赖, 默认脱敏输出)")
    parser.add_argument("root", nargs="?", default=ROOT, help="要扫描的目录, 默认当前仓库根目录")
    parser.add_argument("--skip-dir", action="append", default=[],
                        help="额外跳过的目录名, 可重复; build 默认已跳过")
    parser.add_argument("--scan-ignored", action="store_true",
                        help="包含 Git 忽略的文件和 build 目录(默认不包含)")
    parser.add_argument("--all-ips", action="store_true",
                        help="同时报告私网/回环/保留 IP(默认只报公网 IP)")
    parser.add_argument("--max-file-mb", type=float, default=5.0,
                        help="跳过超过该大小的文件, 默认 5 MB")
    parser.add_argument("--json", dest="json_path", help="将脱敏结果写入 JSON 文件")
    parser.add_argument("--fail-on", choices=("none", "low", "medium", "high"),
                        default="high", help="达到该级别时退出码为 1, 默认 high")
    args = parser.parse_args(argv)

    root = os.path.abspath(args.root)
    if not os.path.isdir(root):
        print("错误: 目录不存在: {}".format(root), file=sys.stderr)
        return 2

    explicit_skip = set(args.skip_dir)
    skip_dirs = set(DEFAULT_SKIP_DIRS) | explicit_skip
    if args.scan_ignored and "build" not in explicit_skip:
        skip_dirs.discard("build")
    tracked, ignored = git_sets(root)
    findings, skipped = walk(
        root, skip_dirs, int(args.max_file_mb * 1024 * 1024),
        args.all_ips, tracked, ignored, args.scan_ignored)
    try:
        print_report(findings, skipped, root)
    except BrokenPipeError:
        try:
            sys.stdout.close()
        except Exception:
            pass
        return 0

    if args.json_path:
        with open(args.json_path, "w", encoding="utf-8") as f:
            json.dump([asdict(x) for x in findings], f, ensure_ascii=False, indent=2)
        print("JSON 报告: {}".format(args.json_path))

    if args.fail_on != "none":
        threshold = SEVERITY_RANK[args.fail_on.upper()]
        if any(SEVERITY_RANK[f.severity] >= threshold for f in findings):
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
