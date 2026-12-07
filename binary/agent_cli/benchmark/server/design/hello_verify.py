#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""server_hello 用例的 verify: 检查 ${root}/preview.html 存在且正文含 Hello(不区分大小写)。"""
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
    if "hello" not in text.lower():
        print("页面正文缺少 Hello")
        return 1
    print("hello ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
