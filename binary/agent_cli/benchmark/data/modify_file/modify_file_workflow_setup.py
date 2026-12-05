#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Shared setup for modify_file workflow benchmark cases.

The runner passes --input=<case id>; this writes the fixture for that case.
Fixtures are bytes so CRLF/LF and trailing spaces are exact.
"""
import argparse
import os
import sys

CASES = {
    "workflow_lf": (
        "src/config.txt",
        b"# demo config\n"
        b"class Config\n"
        b"{\n"
        b"    alpha = 1\n"
        b"    beta = 2\n"
        b"}\n",
    ),
    "workflow_crlf": (
        "src/config.txt",
        b"# demo config\r\n"
        b"class Config\r\n"
        b"{\r\n"
        b"    alpha = 1\r\n"
        b"    beta = 2   \r\n"
        b"}\r\n",
    ),
    "workflow_symbol": (
        "src/App.java",
        b"class App {\n"
        b"    Settings oldName = new Settings();\n"
        b"\n"
        b"    void run() {\n"
        b"        oldName.load();\n"
        b"        oldName.save();\n"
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
        b"    beta = 2\n"
        b"}\n",
    ),
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True)
    ap.add_argument("--input", default="")
    ap.add_argument("--data", default="")
    ap.add_argument("--input-dir", default="")
    args, _ = ap.parse_known_args()

    case = (args.input or "").strip()
    if case not in CASES:
        print("[modify_file_setup] unknown case: %s" % case)
        return 1
    rel, data = CASES[case]
    dst = os.path.join(args.root, rel)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    with open(dst, "wb") as f:
        f.write(data)
    print("[modify_file_setup] wrote %s (%d bytes, case=%s)" % (dst, len(data), case))
    return 0


if __name__ == "__main__":
    sys.exit(main())
