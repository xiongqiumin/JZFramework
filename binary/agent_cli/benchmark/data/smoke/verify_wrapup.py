#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""断言 maxRoundPolicy=wrapUp 生效: mock 见过总结收尾提示, 且工具调用停在 10 轮附近。"""
import argparse
import json
import sys
import urllib.error
import urllib.request


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, required=True)
    args = ap.parse_args()

    try:
        raw = urllib.request.urlopen(
            "http://127.0.0.1:%d/health" % args.port, timeout=5).read()
        st = json.loads(raw.decode("utf-8"))
    except Exception as e:
        print("GET /health failed: %s" % e)
        return 1

    print("mock state: %s" % json.dumps(st, ensure_ascii=False))
    if not st.get("sawWrap"):
        print("FAIL: mock 没收到总结收尾提示(wrapUp 未触发)")
        return 1
    if st.get("toolCalls", 0) < 8:
        print("FAIL: 工具调用次数太少(%s), 没走到轮数上限" % st.get("toolCalls"))
        return 1
    if st.get("agentCalls", 0) < st.get("toolCalls", 0):
        print("FAIL: agentCalls < toolCalls, 状态不自洽")
        return 1
    print("OK: 见到总结收尾提示, 工具调用 %d 次后正常收尾" % st["toolCalls"])
    return 0


if __name__ == "__main__":
    sys.exit(main())
