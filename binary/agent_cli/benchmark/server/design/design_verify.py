#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""page_design 用例的 verify: 检查 ${root}/preview.html 存在、非空、含基础结构。
打分不在这里做(那是 judge_agent 的活), 本脚本只判"有没有产出可评的页面"。"""
import argparse
import os
import sys


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--root", required=True)
    args = p.parse_args()
    html = os.path.join(args.root, "preview.html")
    if not os.path.isfile(html):
        print("preview.html 不存在: " + html)
        return 1
    text = open(html, encoding="utf-8", errors="replace").read()
    if len(text) < 500:
        print("页面过短(%d 字节), 可能不完整" % len(text))
        return 1
    lower = text.lower()
    for tag in ("<html", "<body", "<style"):
        if tag not in lower:
            print("页面缺少基础结构: " + tag)
            return 1
    print("design ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
