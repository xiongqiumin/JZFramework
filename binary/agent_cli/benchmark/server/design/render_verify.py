#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""page_render 用例的 verify: 用**真实无头浏览器**渲染 preview.html, 断言"页面里的 JS 真的跑了"。

与 design_verify.py 的区别:
  design_verify.py  只读源码, 只能证明"文件像页面"(有 <html>/<style>);
  render_verify.py  真跑一遍浏览器, 能证明"内联 JS 执行了、DOM 被改写了、算出来的数是对的"。
                    这也是"server 侧挂无头浏览器"路线的可行性探针: 先用 dump-dom 在本机跑通。

除 DOM 之外还能拿到 console/异常(实测有效, 不用 CDP):
  chrome/edge 加 `--enable-logging=stderr --log-level=0` 后, 会把页面 console 与未捕获异常
  打到 stderr:  INFO:CONSOLE:26] "Uncaught Error: boom", source: file:///… (26)
  所以"页面报错"能被归因成"第 26 行 Uncaught Error", 而不是只看到一句"JS 没跑"。

断言(全部来自 prompt 里写死的要求, 不靠猜):
  1) 页面没有 Uncaught 异常          —— 报错就该判失败, 且要能报出行号
  2) body 上有 data-render="ok"       —— 证明 DOMContentLoaded 里的 JS 执行了
  3) #sum 的文本是 "合计 3 项，总和 6"  —— 证明 JS 真做了长度/求和计算(不是写死的静态文案)
  4) DOM 里不再有 "正在加载"           —— 证明初始文案被替换掉(JS 没跑就会留着)
  5) 至少 3 个 class="card" 的卡片      —— 证明结构在渲染后仍然存在
  6) 源文件不含外部资源(http/https)      —— 自包含, 换机器也能开

退出码: 0 = 通过; 1 = 不通过(含"环境里没有浏览器", 消息里会明确区分)。
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

CANDS = [
    # Windows
    r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe",
    r"C:\Program Files\Microsoft\Edge\Application\msedge.exe",
    r"C:\Program Files\Google\Chrome\Application\chrome.exe",
    r"C:\Program Files (x86)\Google\Chrome\Application\chrome.exe",
    # Linux
    "chromium",
    "chromium-browser",
    "google-chrome",
    "google-chrome-stable",
    "chrome-headless-shell",
]

# INFO:CONSOLE:26] "Uncaught Error: boom", source: file:///…/preview.html (26)
CONSOLE_RE = re.compile(r'INFO:CONSOLE:(\d+)\]\s+"(.*?)",\s*source:\s*(\S+)\s*\((\d+)\)', re.S)


class Fail(Exception):
    pass


def find_browser(explicit):
    if explicit:
        if os.path.isfile(explicit):
            return explicit
        raise Fail("--browser 指向的文件不存在: " + explicit)
    env = os.environ.get("JZ_HEADLESS_BROWSER", "").strip()
    if env and os.path.isfile(env):
        return env
    for c in CANDS:
        if os.path.isabs(c):
            if os.path.isfile(c):
                return c
        else:
            hit = shutil.which(c)
            if hit:
                return hit
    raise Fail("没有可用的浏览器(msedge/chrome/chromium 都没找到)。"
               "这是**环境问题**, 不是页面问题: 装一个, 或用 --browser 指定, 或设 JZ_HEADLESS_BROWSER。")


def run_dump_dom(bin_path, url, profile_dir, budget_ms=3000, timeout_s=40):
    """dump-dom: 浏览器加载完(virtual time 快进)后把最终 DOM 打到 stdout, console 打到 stderr。
    先试 --headless=new, 老版本再退到 --headless。返回 (stdout, stderr, argv)。"""
    common = [
        "--disable-gpu",
        "--no-first-run",
        "--no-default-browser-check",
        "--disable-extensions",
        "--hide-scrollbars",
        "--user-data-dir=" + profile_dir,
        "--virtual-time-budget=%d" % budget_ms,
        "--enable-logging=stderr",   # 页面 console / 未捕获异常 → stderr
        "--log-level=0",
        "--dump-dom",
        url,
    ]
    last = (b"", b"", [])
    for mode in ("--headless=new", "--headless"):
        argv = [bin_path, mode] + common
        try:
            p = subprocess.run(argv, capture_output=True, timeout=timeout_s)
        except subprocess.TimeoutExpired:
            last = (b"", b"browser timeout", argv)
            continue
        out = p.stdout or b""
        err = p.stderr or b""
        if p.returncode == 0 and b"<html" in out.lower():
            return out, err, argv
        last = (out, err, argv)
    return last


def norm_text(s):
    """比较时忽略空白与全角/半角标点差异(模型经常把「，」写成「,」或加空格)。"""
    return re.sub(r"\s+", "", s).replace("，", ",").replace("：", ":")


def card_count(html):
    """数 class="card"(含 class="card x")的卡片; 别把 class="cards" 容器算进去。"""
    return len(re.findall(r'class=["\']card[\s"\']', html))


def visible_text(html):
    """DOM → 人能读的可见文本(去掉 script/style/标签): 失败反馈里给这个, 比甩 2000 字 HTML 有用。"""
    s = re.sub(r"(?is)<(script|style)\b.*?</\1>", " ", html)
    s = re.sub(r"(?s)<[^>]+>", " ", s)
    s = re.sub(r"&nbsp;", " ", s)
    s = re.sub(r"\s+", " ", s).strip()
    return s


def same_origin(src, page_uri):
    """只保留**页面自己**的 console: 浏览器自带扩展(chrome-extension://…)的日志要滤掉。"""
    if not src or src.startswith(("chrome-extension:", "devtools:", "chrome:")):
        return False
    try:
        from urllib.parse import urlsplit
        a, b = urlsplit(src), urlsplit(page_uri)
        if a.scheme != b.scheme:
            return False
        if a.scheme == "file":
            return os.path.dirname(a.path) == os.path.dirname(b.path)
        return a.netloc == b.netloc
    except ValueError:
        return False


def parse_console(stderr_text, page_uri):
    """从 stderr 里挑出页面 console 记录(过滤掉浏览器自身/扩展的 ERROR/WARNING 噪声)。"""
    msgs = []
    for m in CONSOLE_RE.finditer(stderr_text):
        src = m.group(3).strip()
        if not same_origin(src, page_uri):
            continue
        text = m.group(2).replace("\\n", "\n").strip()
        msgs.append({"text": text, "source": src, "line": int(m.group(4))})
    return msgs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True, help="bot 工作区根目录(preview.html 所在)")
    ap.add_argument("--browser", default="", help="浏览器可执行文件全路径(可选)")
    ap.add_argument("--budget", type=int, default=3000, help="虚拟时间预算 ms")
    ap.add_argument("--dump", action="store_true", help="失败时额外打印原始 DOM(给调试用)")
    args = ap.parse_args()

    # 注意: benchmark 传进来的 --root 是 bot 目录(ws/bot-1), 但内置 cli 的 write_file 目前落在
    # 工作区根(ws/)。所以两个位置都找, 并在日志里说清楚命中了哪个, 避免把"路径差异"误判成
    # "页面没做"而白烧一轮模型。
    root = Path(args.root)
    html = root / "preview.html"
    if not html.is_file() and (root.parent / "preview.html").is_file():
        html = root.parent / "preview.html"
        print("[render-verify] 注意: %s 下没有 preview.html, 回退到 %s" % (root, html))
    if not html.is_file():
        print("preview.html 不存在: " + str(html))
        return 1

    src = html.read_text(encoding="utf-8", errors="replace")
    if len(src) < 500:
        print("页面过短(%d 字节), 可能不完整" % len(src))
        return 1
    low = src.lower()
    for tag in ("<html", "<body", "<script"):
        if tag not in low:
            print("页面缺少基础结构: " + tag)
            return 1
    for ext in ('src="http', "src='http", 'href="http', "href='http", "url(http"):
        if ext in low:
            print("页面引用了外部资源(%r): 要求完全自包含" % ext)
            return 1

    try:
        bin_path = find_browser(args.browser)
    except Fail as e:
        print(str(e))
        return 1

    t0 = time.time()
    page_uri = html.resolve().as_uri()
    with tempfile.TemporaryDirectory(prefix="jz-render-") as prof:
        out, err, argv = run_dump_dom(bin_path, page_uri, prof, args.budget)
    ms = int((time.time() - t0) * 1000)
    dom = out.decode("utf-8", "replace")
    console = parse_console(err.decode("utf-8", "replace"), page_uri)
    if not dom.strip():
        print("浏览器没有输出 DOM(退出异常), 命令: " + " ".join(argv) + "\n"
              + err.decode("utf-8", "replace")[-800:])
        return 1

    def show_console():
        if not console:
            return
        print("[render-verify] 页面 console(%d 条, 前 10):" % len(console))
        for c in console[:10]:
            print("  L%-4d %s" % (c["line"], c["text"]))

    checks = 0

    def need(cond, why):
        nonlocal checks
        checks += 1
        if not cond:
            raise Fail(why)

    try:
        bad = [c for c in console if "uncaught" in c["text"].lower()]
        need(not bad, "页面有未捕获异常: %s" %
             ("; ".join("L%d %s" % (c["line"], c["text"]) for c in bad[:3])))
        need('data-render="ok"' in dom or "data-render='ok'" in dom,
             "body 上没有 data-render=\"ok\": 内联 JS 没执行(或没按写死的要求设置)")
        need("合计3项,总和6" in norm_text(dom),
             "#sum 文本里没有 '合计 3 项，总和 6': 长度/求和结果没写进 DOM(可能写死了静态文案)")
        need("正在加载" not in dom,
             "DOM 里仍有 '正在加载': 初始文案没被 JS 替换")
        need(card_count(dom) >= 3,
             "渲染后的 DOM 里 class=\"card\" 少于 3 个: 三张特性卡片缺失")
    except Fail as e:
        print("[render-verify] FAIL: " + str(e))
        print("[render-verify] 浏览器=%s 耗时=%dms 预算=%dms" % (bin_path, ms, args.budget))
        print("[render-verify] 渲染后自检: data-render=%s  含'合计 3 项，总和 6'=%s  含'正在加载'=%s  card=%d"
              % ("ok" if ('data-render="ok"' in dom or "data-render='ok'" in dom) else "缺失",
                 "是" if "合计3项,总和6" in norm_text(dom) else "否",
                 "是" if "正在加载" in dom else "否",
                 card_count(dom)))
        show_console()
        print("[render-verify] 渲染后的可见文本(前 800 字):\n" + visible_text(dom)[:800])
        if args.dump:
            print("[render-verify] 原始 DOM:\n" + dom)
        return 1

    print("[render-verify] OK  browser=%s  %dms  dom=%d bytes  checks=%d  console=%d"
          % (bin_path, ms, len(dom), checks, len(console)))
    show_console()
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as e:
        print("[render-verify] FAIL: " + str(e).encode("unicode_escape").decode("ascii"),
              file=sys.stderr)
        sys.exit(1)
