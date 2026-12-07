#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_server_test 的 setup 客户端。

在 C++ 提交 case.prompt 之前:
  1. 先 @bot 写一条旧消息并等它回复;
  2. 重置该 (群 × bot) 上下文;
  3. 把旧任务 id / 新 ctxId 写到 --root 下的 state 文件, 供 verify 脚本核对。
"""
import argparse
import json
import os
import sys

from history_client import Client, VerifyError, safe

SEED_MARK = "早 HISTORY-SMOKE-SEED"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", required=True)
    ap.add_argument("--token", required=True)
    ap.add_argument("--channel", required=True)
    ap.add_argument("--bot", required=True)
    ap.add_argument("--bot-name", required=True)
    ap.add_argument("--space", required=True)
    ap.add_argument("--admin-name", default="admin")
    ap.add_argument("--customer-token", default="")
    ap.add_argument("--customer-id", default="")
    ap.add_argument("--customer-name", default="")
    ap.add_argument("--root", required=True)
    ap.add_argument("--data", required=True)
    ap.add_argument("--timeout", type=int, default=120)
    args = ap.parse_args()

    c = Client(args.server, args.token, args.channel, args.bot, args.bot_name, args.timeout)
    seed_task, seed_detail, _, reply = c.chat(SEED_MARK)
    next_ctx = c.reset_context()

    state = {
        "seedTask": seed_task,
        "seedCtx": seed_detail.get("contextId") or "",
        "seedMark": SEED_MARK,
        "nextCtxId": next_ctx,
    }
    os.makedirs(args.root, exist_ok=True)
    with open(args.root + "/history_smoke_state.json", "w", encoding="utf-8") as f:
        json.dump(state, f, ensure_ascii=False)

    print("[history-setup] seed_task=%s ctx=%s" % (seed_task, next_ctx))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (VerifyError, OSError, ValueError) as e:
        print("[history-setup] FAIL: " + safe(e), file=sys.stderr)
        sys.exit(1)
