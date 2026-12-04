#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""modify_file 专项 verify: 只比对最终文件字节。

期望: alpha/beta 两行之间插入 inserted = 9, 其它内容保持原样。
beta 行原有的行尾空格属于被替换片段, 允许被 new_str 去掉。
"""
import argparse
import os
import sys

EXPECTED = (
    b"# demo config\r\n"
    b"class Config\r\n"
    b"{\r\n"
    b"    alpha = 1\r\n"
    b"    inserted = 9\r\n"
    b"    beta = 2\r\n"
    b"}\r\n"
)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True)
    args, _ = ap.parse_known_args()

    path = os.path.join(args.root, "src", "config_demo.txt")
    if not os.path.isfile(path):
        print("[modify_file_verify] 缺少文件: %s" % path)
        return 1
    with open(path, "rb") as f:
        actual = f.read()
    if actual == EXPECTED:
        print("[modify_file_verify] OK: 多行替换完成, CRLF 保持")
        return 0
    print("[modify_file_verify] 文件内容不符")
    print("expected: %r" % EXPECTED)
    print("actual  : %r" % actual)
    return 1


if __name__ == "__main__":
    sys.exit(main())
