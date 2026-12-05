#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Shared verify for modify_file workflow benchmark cases."""
import argparse
import os
import sys

EXPECTED = {
    "workflow_lf": (
        "src/config.txt",
        b"# demo config\n"
        b"class Config\n"
        b"{\n"
        b"    alpha = 1\n"
        b"    inserted = 9\n"
        b"    beta = 2\n"
        b"}\n",
    ),
    "workflow_crlf": (
        "src/config.txt",
        b"# demo config\r\n"
        b"class Config\r\n"
        b"{\r\n"
        b"    alpha = 1\r\n"
        b"    inserted = 9\r\n"
        b"    beta = 2\r\n"
        b"}\r\n",
    ),
    "workflow_symbol": (
        "src/App.java",
        b"class App {\n"
        b"    Settings config = new Settings();\n"
        b"\n"
        b"    void run() {\n"
        b"        config.load();\n"
        b"        config.save();\n"
        b"    }\n"
        b"}\n",
    ),
    "workflow_scoped": (
        "src/config.txt",
        b"# demo config\n"
        b"class First\n"
        b"{\n"
        b"    alpha = 1\n"
        b"    beta = 2\n"
        b"}\n"
        b"class Second\n"
        b"{\n"
        b"    alpha = 1\n"
        b"    inserted = 9\n"
        b"    beta = 2\n"
        b"}\n",
    ),
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True)
    ap.add_argument("--case", required=True)
    args, _ = ap.parse_known_args()

    if args.case not in EXPECTED:
        print("[modify_file_verify] unknown case: %s" % args.case)
        return 1
    rel, expected = EXPECTED[args.case]
    path = os.path.join(args.root, rel)
    if not os.path.isfile(path):
        print("[modify_file_verify] missing file: %s" % path)
        return 1
    with open(path, "rb") as f:
        actual = f.read()
    if actual == expected:
        print("[modify_file_verify] OK case=%s" % args.case)
        return 0
    print("[modify_file_verify] FAILED case=%s" % args.case)
    print("expected: %r" % expected)
    print("actual  : %r" % actual)
    return 1


if __name__ == "__main__":
    sys.exit(main())
