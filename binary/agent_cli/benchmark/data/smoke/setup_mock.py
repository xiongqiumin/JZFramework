#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""启动有状态假 LLM(max_round 冒烟专供)。setup 脚本, 立即返回。

argv 由 agent_cli_test 固定传 --root/--input/--data(值可能为空), 全部声明以免 argparse 拒收。
"""
import argparse
import os
import subprocess
import sys
import tempfile
import time
import urllib.request

PORT = 18741
HERE = os.path.dirname(os.path.abspath(__file__))
MOCK = os.path.join(HERE, "mock_llm.py")
STATE = os.path.join(tempfile.gettempdir(), "jz_maxround_mock")
PID_FILE = os.path.join(tempfile.gettempdir(), "jz_maxround_mock.pid")
WRAP_MARK = "总结当前任务状态"


def _alive(pid):
    if not pid:
        return False
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default="")
    ap.add_argument("--input", default="")
    ap.add_argument("--input-dir", default="")
    ap.add_argument("--data", default="")
    ap.parse_args()

    if os.path.isfile(PID_FILE):
        try:
            old = int(open(PID_FILE).read().strip() or "0")
        except ValueError:
            old = 0
        try:
            urllib.request.urlopen("http://127.0.0.1:%d/health" % PORT, timeout=1).read()
            print("mock already ready", flush=True)
            return 0
        except Exception:
            if _alive(old):
                os.kill(old, 9)
            os.remove(PID_FILE)

    os.makedirs(STATE, exist_ok=True)
    log = open(os.path.join(STATE, "mock.log"), "ab", buffering=0)
    flags = 0
    if os.name == "nt":
        flags = 0x00000008 | 0x00000200   # DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP
    p = subprocess.Popen([sys.executable, MOCK, str(PORT), STATE, WRAP_MARK],
                         stdout=log, stderr=subprocess.STDOUT, creationflags=flags)
    with open(PID_FILE, "w") as f:
        f.write(str(p.pid))

    for _ in range(50):
        try:
            urllib.request.urlopen("http://127.0.0.1:%d/health" % PORT, timeout=1).read()
            print("mock ready on %d pid=%d" % (PORT, p.pid), flush=True)
            return 0
        except Exception:
            time.sleep(0.1)
    print("mock failed to start", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
