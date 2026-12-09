#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""插队冒烟的 setup: 先把 bot 弄成"正在干活", 再留一条普通群消息当群背景。

顺序(每一步都要保证 C++ 那条 @ 打进来时 bot 还在跑):
1. 客户 @bot, 让它用 terminal_run 真跑一条 sleep 10 的命令 —— 这轮慢, 就是插队窗口;
2. 等 server 的任务记录进入 SUBMITTED/WORKING: 说明这轮真在跑, 后面那条 @ 才会走
   "插队"而不是"空闲接着说";
3. 客户再发一条普通群消息(不 @): 它落在"上次派活之后、本次 @ 之前"的窗口里, 会被插队
   文本的群聊背景带进去 —— verify 靠它证明背景不是空的;
4. 复核 bot 仍在跑: 若它已经秒回, 说明 sleep 没被执行, 这轮测不到插队, 直接报错。

状态写到 <root>/interject_state.json 交给 verify。
"""
import argparse
import json
import os
import sys
import time

from history_client import Client, VerifyError, http_json, require, safe

SLEEP_MARK = "INTERJECT-SLEEP-CASE"
# terminal 工具是自研 bash 子集, 命令走 JZShellPolicy 审核; python 不在程序黑名单里,
# 且用 __import__ 避开分号 —— 自研解析器对引号内的 ';' 不保证按字面处理。
SLEEP_CMD = "python -c \"__import__('time').sleep(10)\""
NOTE_MARK = "插队备注 INTERJECT-SMOKE-NOTE"

BUSY_STATES = ("TASK_STATE_SUBMITTED", "TASK_STATE_WORKING",
               "TASK_STATE_INPUT_REQUIRED", "TASK_STATE_AUTH_REQUIRED")


def post_mention_as(c, text, token):
    """以指定账号 @bot(Client.post_mention 固定用 admin token)。返回群消息 seq。"""
    st, j = http_json("POST", c.base + "/api/messages", {
        "channelId": c.channel,
        "text": text,
        "mentions": [{"kind": "bot", "id": c.bot_key, "name": c.bot_name}],
    }, token=token, timeout=15)
    require(st == 200, "post mention -> %s %s" % (st, safe(j)))
    seq = (j.get("message") or {}).get("seq")
    require(seq, "message response has no seq")
    return int(seq)


def sleep_prompt():
    return ("【评测固定指令】立刻调用 terminal_run 工具执行下面这条命令，真实地等满 10 秒：\n"
            + SLEEP_CMD + "\n"
            "要求：直接调工具，不要先解释、不要自己数秒、不要跳过；命令返回后用一句话回复「等完了」。 "
            + SLEEP_MARK)


def find_sleep_task(c):
    data = c.get("/api/tasks?limit=20&origin=chat")
    for t in data.get("tasks") or []:
        meta = t.get("metadata") or {}
        if SLEEP_MARK in (meta.get("prompt") or ""):
            return t
    return None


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
    ap.add_argument("--data", required=True)
    ap.add_argument("--timeout", type=int, default=60)
    args = ap.parse_args()

    os.makedirs(args.root, exist_ok=True)
    c = Client(args.server, args.token, args.channel, args.bot, args.bot_name, args.timeout)

    # 1. 派一条慢活: 客户 @bot 跑 sleep 10(故意用客户, 与 C++ 那条同一个人)
    post_mention_as(c, sleep_prompt(), args.customer_token)

    # 2. 等这轮真的跑起来
    dead_line = time.time() + 20
    task = None
    while time.time() < dead_line:
        t = find_sleep_task(c)
        st = ((t or {}).get("status") or {}).get("state") or ""
        if t and st in BUSY_STATES:
            task = t
            break
        time.sleep(0.3)
    require(task is not None, "bot 没有进入执行态: sleep 那条没跑起来")
    task_id = task.get("id") or ""
    ctx_id = task.get("contextId") or ""
    require(task_id, "sleep 任务没有 id")
    require(ctx_id, "sleep 任务没有 contextId")

    # 3. 群背景: 不 @bot, 只落群消息, 等着被插队文本带进上下文
    c.post_text_as(NOTE_MARK, args.customer_token)

    # 4. 复核仍在跑(给 C++ 留 ~8s 窗口; 秒回说明 sleep 没执行)
    time.sleep(1.5)
    d = c.get("/api/tasks/detail?id=" + task_id)
    st = ((d.get("status") or {}).get("state") or "")
    require(st in BUSY_STATES,
            "bot 提前结束(状态 %s): sleep 10 没被执行, 这轮测不到插队" % safe(st))

    state = {
        "taskId": task_id,
        "ctxId": ctx_id,
        "sleepMark": SLEEP_MARK,
        "noteMark": NOTE_MARK,
        "adminName": args.admin_name,
        "customerName": args.customer_name,
        "busyState": st,
    }
    with open(os.path.join(args.root, "interject_state.json"), "w", encoding="utf-8") as f:
        json.dump(state, f, ensure_ascii=False)
    print("[setup] 插队窗口已就绪: task=%s ctx=%s state=%s" % (task_id, ctx_id, st))


if __name__ == "__main__":
    try:
        main()
    except VerifyError as e:
        print("[setup] FAIL: %s" % e, file=sys.stderr)
        sys.exit(1)
    except Exception as e:  # noqa: BLE001
        print("[setup] ERROR: %s" % e, file=sys.stderr)
        sys.exit(2)
