#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""验证"插队"那一轮。直接读 server 的会话存档 data/ctx/<ctxId>.json(JSONL 追加写)。

为什么不查 /api/tasks/detail 的 history: 插队走 HubPackTaskInput, 不经过 recordContinue,
server 记的 A2A history 里根本没有这条 user 消息; 只有 cli 回传的 context_history 增量会
把它写进 ctx 存档 —— 那才是模型真正看到的东西。

判定要点(对应 server 端 chatDispatchMentions 的插队分支):
1. ctx 里最后一条 user 消息就是插队那句, 出现在上一轮(sleep)之后 = 进了同一上下文;
2. 这段文本 = 「群聊最近的对话」+「请处理这条消息:」+ 一行带说话人的当前消息(JSON);
3. 当前消息只出现一次、拼在最末尾, 群背景只有一层(没被 chatContextualPrompt 二次套壳);
4. 任务链没被改写: meta.prompt 仍是上一轮那句, A2A history 里没有插队这句
   —— 走了"空闲接着说"(recordContinue)的话这两条都会翻转。
"""
import argparse
import glob
import json
import os
import sys
import time

from history_client import Client, VerifyError, require, safe, user_prompts

CASE_MARK = "INTERJECT-SMOKE-CASE"
CUR_HINT = "请处理这条消息"
OLD_HINT = "你手头的任务还没结束"   # 旧措辞: 不该再出现
BG_MARK = "以下是群聊里最近的对话"
NEW_TASK_MARK = "在群里 @ 了你"
BUSY_STATES = ("TASK_STATE_SUBMITTED", "TASK_STATE_WORKING",
               "TASK_STATE_INPUT_REQUIRED", "TASK_STATE_AUTH_REQUIRED")


def msg_text(m):
    """ctx 里 user 消息一般是 content; 兼容 parts 形式。"""
    c = m.get("content")
    if isinstance(c, str) and c:
        return c
    parts = m.get("parts") or []
    return "".join((p.get("text") or "") for p in parts if isinstance(p, dict))


def read_ctx(path):
    users, assistants = [], []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                rec = json.loads(line)
            except ValueError:
                continue        # 崩在写一半的尾行: 跳过(与 server 自愈口径一致)
            if not isinstance(rec, dict) or rec.get("t") != "msg":
                continue
            m = rec.get("m") or {}
            role = m.get("role") or ""
            text = msg_text(m)
            if role == "user":
                users.append(text)
            elif role == "assistant" and text:
                assistants.append(text)
    return users, assistants


def ctx_file(ctx_dir, ctx_id):
    # contextFile() 会对非法字符做替换并加 -hash 后缀, 所以按前缀找(这个用例只有一条 ctx)
    hits = [p for p in glob.glob(os.path.join(ctx_dir, "*.json"))
            if os.path.basename(p).startswith(ctx_id)]
    require(hits, "ctx 存档不存在: %s" % safe(os.path.join(ctx_dir, ctx_id + "*.json")))
    return hits[0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", required=True)
    ap.add_argument("--token", required=True)
    ap.add_argument("--channel", required=True)
    ap.add_argument("--bot", required=True)
    ap.add_argument("--bot-name", required=True)
    ap.add_argument("--space", required=True)
    ap.add_argument("--admin-name", required=True)
    ap.add_argument("--customer-token", required=True)
    ap.add_argument("--customer-id", default="")
    ap.add_argument("--customer-name", required=True)
    ap.add_argument("--root", required=True)
    ap.add_argument("--server-data", required=True)
    ap.add_argument("--timeout", type=int, default=60)
    args = ap.parse_args()

    with open(os.path.join(args.root, "interject_state.json"), "r", encoding="utf-8") as f:
        state = json.load(f)
    require(state.get("busyState") in BUSY_STATES, "setup 没留下 bot 在忙的证据")

    path = ctx_file(os.path.join(args.server_data, "ctx"), state["ctxId"])

    # C++ 是等到 bot 回帖才跑 verify 的, 但 ctx 落盘和群消息回帖是两条路, 留点余量。
    dead_line = time.time() + 20
    users, assistants = [], []
    while time.time() < dead_line:
        users, assistants = read_ctx(path)
        if users and CASE_MARK in users[-1]:
            break
        time.sleep(0.3)

    require(len(users) >= 2, "ctx 里 user 消息只有 %d 条: 插队那句没进上下文" % len(users))
    require(any(state["sleepMark"] in u for u in users[:-1]),
            "ctx 里找不到上一轮(sleep)那句: 上下文断了")
    last = users[-1]

    # ---- 这一轮文本的形态 ----
    require(CASE_MARK in last, "最后一条 user 消息里没有插队那句")
    require(last.count(CASE_MARK) == 1,
            "当前消息在 prompt 里重复了 %d 次" % last.count(CASE_MARK))
    require(last.rstrip().endswith(CASE_MARK + '"}'),
            "prompt 应该以当前消息(JSON 行)结尾")
    require(NEW_TASK_MARK not in last, "这轮出现了新派活措辞(在群里 @ 了你): 走的是派活不是插队")
    require(CUR_HINT in last, "插队文本缺「请处理这条消息」")
    require(last.count(CUR_HINT) == 1,
            "「请处理这条消息」出现 %d 次: 被套了多层群壳" % last.count(CUR_HINT))
    require(OLD_HINT not in last, "还残留「你手头的任务还没结束」: 旧措辞没清干净")
    require('{"user": "%s", "content": ' % state["customerName"] in last,
            "当前消息没带说话人(应是 %s)" % safe(state["customerName"]))

    # ---- 群背景: 上一次派活之后群里说的话要带上 ----
    require(BG_MARK in last, "插队文本缺群聊背景")
    require(last.count(BG_MARK) == 1, "群聊背景重复出现 %d 次" % last.count(BG_MARK))
    require(state["noteMark"] in last, "群背景里缺 setup 留的那句普通消息")

    # ---- 任务链没被改写(插队不提交任务) ----
    c = Client(args.server, args.token, args.channel, args.bot, args.bot_name, args.timeout)
    detail = c.get("/api/tasks/detail?id=" + state["taskId"])
    require(detail.get("contextId") == state["ctxId"], "ctx 换过了: 不是同一条会话")
    meta = detail.get("metadata") or {}
    prompt = meta.get("prompt") or ""
    require(state["sleepMark"] in prompt, "任务 prompt 被改写(插队不该动 prompt)")
    require(CASE_MARK not in prompt, "任务 prompt 变成了插队那句(走了空闲接着说)")
    joined = "\n".join(user_prompts(detail))
    require(CASE_MARK not in joined, "A2A history 里有插队那句(走了续说/新派活)")

    # ---- 整轮跑完了 ----
    require(assistants, "ctx 里没有 assistant 回复: 整轮没跑完")

    print("[verify] 插队 OK: 说话人=%s 背景=%d 字 用户消息=%d 条" % (
        safe(state["customerName"]), len(last) - len(CASE_MARK), len(users)))


if __name__ == "__main__":
    try:
        main()
    except VerifyError as e:
        print("[verify] FAIL: %s" % e, file=sys.stderr)
        sys.exit(1)
    except Exception as e:  # noqa: BLE001
        print("[verify] ERROR: %s" % e, file=sys.stderr)
        sys.exit(2)
