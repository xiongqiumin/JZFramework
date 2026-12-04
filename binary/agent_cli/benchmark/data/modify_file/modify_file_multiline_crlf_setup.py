#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""modify_file 专项 setup: 写入 CRLF + 行尾空格的样例文件。

file 里的 beta 行故意带 3 个行尾空格; 提示词里看不到它们, 用来驱动
modify_file 的多行 old_str 归一化(CRLF/LF + 行尾空白)能力。
"""
import argparse
import os
import sys

BASE = (
    b"# demo config\r\n"
    b"class Config\r\n"
    b"{\r\n"
    b"    alpha = 1\r\n"
    b"    beta = 2   \r\n"
    b"}\r\n"
)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True)
    ap.add_argument("--input", default="")
    ap.add_argument("--data", default="")
    ap.add_argument("--input-dir", default="")
    args, _ = ap.parse_known_args()

    dst = os.path.join(args.root, "src", "config_demo.txt")
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    with open(dst, "wb") as f:
        f.write(BASE)
    print("[modify_file_setup] wrote %s (%d bytes, CRLF)" % (dst, len(BASE)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
