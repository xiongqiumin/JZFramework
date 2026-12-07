#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""说话人归属冒烟的 setup: 先建一条任务游标, 再由 admin/customer 各写一句普通群消息。

C++ 随后提交 case.prompt; verify 检查上下文里两句分别挂在正确的人名下。
"""
import argparse
import json
import os
import sys

from history_client import Client, VerifyError, safe

SEED_MARK = "早 SPEAKER-SMOKE-SEED"
ADMIN_MARK = "管理员备注 SPEAKER-SMOKE-A"
CUSTOMER_MARK = "客户备注 SPEAKER-SMOKE-B"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", required=True)
    ap.add_argument("--token", required=True)
    ap.add_argument("--channel", required=True)
    ap.add_argument("--bot", required=True)
    ap.add_argument("--bot-name", required=True)
    ap.add_argument("--space", required=True)
    ap.add_argument("--admin-name", default="admin")
    ap.add_argument("--customer-token", required=True)
    ap.add_argument("--customer-id", default="")
    ap.add_argument("--customer-name", required=True)
    ap.add_argument("--root", required=True)
    ap.add_argument("--data", required=True)
    ap.add_argument("--timeout", type=int, default=120)
    args = ap.parse_args()

    c = Client(args.server, args.token, args.channel, args.bot, args.bot_name, args.timeout)
    seed_task, seed_detail, _, _ = c.chat(SEED_MARK)
    c.post_text_as(ADMIN_MARK, args.token)
    c.post_text_as(CUSTOMER_MARK, args.customer_token)

    state = {
        "seedTask": seed_task,
        "seedCtx": seed_detail.get("contextId") or "",
        "adminMark": ADMIN_MARK,
        "customerMark": CUSTOMER_MARK,
        "adminName": args.admin_name,
        "customerName": args.customer_name,
    }
    os.makedirs(args.root, exist_ok=True)
    with open(args.root + "/speaker_smoke_state.json", "w", encoding="utf-8") as f:
        json.dump(state, f, ensure_ascii=False)

    print("[speaker-setup] seed_task=%s admin=%s customer=%s" %
          (seed_task, args.admin_name, args.customer_name))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (VerifyError, OSError, ValueError) as e:
        print("[speaker-setup] FAIL: " + safe(e), file=sys.stderr)
        sys.exit(1)
