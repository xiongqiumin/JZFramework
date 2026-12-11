#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""并发冒烟的一键跑法: 起假 LLM → 用 agent_server_test 跑 smoke_crowd 用例。

为什么需要它: smoke_crowd 的 setup/verify 只是 HTTP 客户端, 环境(server + cli + bot)由
agent_server_test 构造; 而模型端点走 test_llm.json / --modelUrl, 所以这里把
binary/agent_cli/test/fake_llm.py 起在后台, 再把地址交给 --modelUrl —— 全程离线、确定。

    python binary/agent_cli/benchmark/server/smoke/crowd_run.py                # 30 人 × 2 轮
    python .../crowd_run.py --users 50 --rounds 3
    python .../crowd_run.py --users 20 --llm-delay 0.05                        # 假 LLM 更快回

产物: agent_server_test 自己的临时目录(--keep 时保留现场, 会打印路径)。
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))
TEST_DIR = os.path.join(REPO, "binary", "agent_cli", "test")
BUILD = os.path.join(REPO, "build")

sys.path.insert(0, TEST_DIR)
from fake_llm import start_fake_llm  # noqa: E402

CONFIGS = ("Release", "Debug")


def find_exe(rel_parts):
    for cfg in CONFIGS:
        p = os.path.join(BUILD, *rel_parts[:-1], cfg, rel_parts[-1])
        if os.path.isfile(p):
            return p
    return ""


def main(argv=None):
    ap = argparse.ArgumentParser(description="smoke_crowd 一键并发冒烟(假 LLM)")
    ap.add_argument("--users", type=int, default=0, help="模拟人数 20~50(默认 30)")
    ap.add_argument("--rounds", type=int, default=0, help="每人发几条(默认 2)")
    ap.add_argument("--sse", type=int, default=-1, help="开几条 /api/events 长连接(默认 4)")
    ap.add_argument("--llm-delay", type=float, default=0.1, help="假 LLM 每条回复的人为延迟")
    ap.add_argument("--agent-server", default="", help="agent_cli_server 全路径(默认从 build 探测)")
    ap.add_argument("--agent-server-test", default="", help="agent_server_test 全路径(默认从 build 探测)")
    ap.add_argument("--data", default=os.path.join(REPO, "binary", "agent_cli", "benchmark", "server"),
                    help="评测集目录(默认仓库里的 benchmark/server)")
    args = ap.parse_args(argv)

    server = args.agent_server or find_exe(("binary", "bin", "agent_cli_server.exe"))
    test_exe = args.agent_server_test or find_exe(("test", "bin", "agent_server_test.exe"))
    if not server or not os.path.isfile(server):
        print("[crowd-run] 找不到 agent_cli_server.exe: 传 --agent-server, 或先构建 binary 目标", file=sys.stderr)
        return 2
    if not test_exe or not os.path.isfile(test_exe):
        print("[crowd-run] 找不到 agent_server_test.exe: 传 --agent-server-test, 或先构建 test 目标", file=sys.stderr)
        return 2
    init_db = os.path.join(os.path.dirname(server), "tools", "init_db.py")
    if not os.path.isfile(init_db):
        print("[crowd-run] 找不到 " + init_db + " (init_db.py 应与 agent_cli_server 同目录的 tools/)",
              file=sys.stderr)
        return 2

    env = dict(os.environ)
    if args.users > 0:
        env["JZ_CROWD_USERS"] = str(args.users)
    if args.rounds > 0:
        env["JZ_CROWD_ROUNDS"] = str(args.rounds)
    if args.sse >= 0:
        env["JZ_CROWD_SSE"] = str(args.sse)

    llm, model_url = start_fake_llm(delay=args.llm_delay)
    print("[crowd-run] fake_llm: %s (delay=%.2fs)" % (model_url, args.llm_delay), flush=True)
    cmd = [test_exe, "--cases", "smoke_crowd", "--data", args.data, "--server", server,
           "--modelUrl", model_url, "--modelName", "fake", "--modelToken", "", "--no-color"]
    print("[crowd-run] " + " ".join('"%s"' % c if " " in c else c for c in cmd), flush=True)
    try:
        rc = subprocess.call(cmd, env=env)
    finally:
        llm.shutdown()
    print("[crowd-run] exit=%d" % rc)
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
