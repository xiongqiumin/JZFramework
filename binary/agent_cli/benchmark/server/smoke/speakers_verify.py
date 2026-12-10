#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""验证 C++ 提交后的上下文能正确区分 admin / customer 各自说过的话。"""
import argparse
import json
import sys

from history_client import Client, VerifyError, require, safe, user_prompts

CASE_MARK = "继续 SPEAKER-SMOKE-CASE"
SYSTEM_MARK = "autonomous coding agent"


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
    ap.add_argument("--timeout", type=int, default=120)
    args = ap.parse_args()

    with open(args.root + "/speaker_smoke_state.json", "r", encoding="utf-8") as f:
        state = json.load(f)

    c = Client(args.server, args.token, args.channel, args.bot, args.bot_name, args.timeout)
    task_id, detail = c.find_chat_task(CASE_MARK)
    prompts = user_prompts(detail)
    require(prompts, "task has no user_msg")
    last = prompts[-1]

    # 群背景格式: 当前是 JSON 行 {"user":name,"content":text}; 旧版是 "name: text"。
    # 两种都认, 但归属必须正确(不能把 admin 的话挂到 customer 名下)。
    admin_line = state["adminName"] + ": " + state["adminMark"]
    customer_line = state["customerName"] + ": " + state["customerMark"]
    admin_json = '"user": "%s", "content": "%s"' % (state["adminName"], state["adminMark"])
    customer_json = '"user": "%s", "content": "%s"' % (state["customerName"], state["customerMark"])

    require(admin_line in last or admin_json in last,
            "context missing admin line: %s" % safe(admin_line))
    require(customer_line in last or customer_json in last,
            "context missing customer line: %s" % safe(customer_line))
    require(state["customerName"] + ": " + state["adminMark"] not in last,
            "admin message attributed to customer")
    require(state["adminName"] + ": " + state["customerMark"] not in last,
            "customer message attributed to admin")
    require("以下是群聊里最近的对话" in last, "context should contain group background block")
    require(last.count(CASE_MARK) == 1, "current message duplicated")
    require(last.rstrip().endswith(CASE_MARK), "prompt should end with current message")
    require(SYSTEM_MARK.lower() not in last.lower(), "system prompt leaked into chat user_msg")
    c.system_prompt(task_id)

    require(task_id == state.get("seedTask"), "continuation should reuse the same task chain")
    require(detail.get("contextId") == state.get("seedCtx"), "continuation changed contextId")

    print("[speaker-verify] OK task=%s admin=%s customer=%s" %
          (task_id, state["adminName"], state["customerName"]))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (VerifyError, OSError, ValueError) as e:
        print("[speaker-verify] FAIL: " + safe(e), file=sys.stderr)
        sys.exit(1)
