#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_server_test 的历史会话 verify 客户端。

setup 脚本已经在 C++ 提交 case.prompt 之前写过旧消息并重置上下文;
本脚本只在 C++ 派活并收到 bot 回复后, 检查这条新任务的历史是否符合预期。
"""
import argparse
import json
import sys

from history_client import Client, VerifyError, require, safe, user_prompts

CASE_MARK = "早 HISTORY-SMOKE-CASE"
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

    state_path = args.root + "/history_smoke_state.json"
    with open(state_path, "r", encoding="utf-8") as f:
        state = json.load(f)
    require(state.get("nextCtxId"), "setup state has no nextCtxId")

    c = Client(args.server, args.token, args.channel, args.bot, args.bot_name, args.timeout)
    task_id, detail = c.find_chat_task(CASE_MARK)
    prompts = user_prompts(detail)
    require(len(prompts) == 1, "new session should have exactly 1 user_msg, got %d" % len(prompts))
    last = prompts[-1]

    require(last.count(CASE_MARK) == 1,
            "current message duplicated in prompt: count=%d" % last.count(CASE_MARK))
    require(last.rstrip().endswith(CASE_MARK), "new session prompt should end with current message")
    require("在群里 @ 了你" in last, "new session prompt lost the @bot marker")
    require("以下是群聊里最近的对话" not in last, "new session should not replay group background")
    require("在群里继续说了" not in last, "prompt has nested continue marker")
    require(SYSTEM_MARK.lower() not in last.lower(), "system prompt leaked into chat user_msg")
    prompt = c.system_prompt(task_id)
    require(SYSTEM_MARK.lower() in prompt.lower(), "system prompt endpoint returned unexpected text")

    require(task_id != state.get("seedTask"), "reset did not break old task chain")
    require(detail.get("contextId") == state["nextCtxId"],
            "contextId mismatch: %s != %s" % (detail.get("contextId"), state["nextCtxId"]))
    require(detail.get("contextId") != state.get("seedCtx"),
            "new session reused old contextId")
    require(state.get("seedMark") not in last, "old seed message replayed after reset")
    require(args.bot_name + ":" not in last, "old bot reply replayed after reset")

    print("[history-verify] OK task=%s ctx=%s" % (task_id, state["nextCtxId"]))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (VerifyError, OSError, ValueError) as e:
        print("[history-verify] FAIL: " + safe(e), file=sys.stderr)
        sys.exit(1)
