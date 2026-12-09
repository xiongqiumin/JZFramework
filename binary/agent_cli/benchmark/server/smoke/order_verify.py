#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""定餐统计冒烟(纯 python 全流程): 造数据 + 提交 + 断言都在本脚本里, 不用 setup。

场景(用户给的时序, 真实发生 3 次提交):
    chat(a..d, "+1")                 <- 用 db_edit.py 灌 4 条(食客 1..4)
    call_bot_async(统计一下有几个人)   <- 提交第一次, **不等回复**
    chat(e..f, "+1")                 <- bot 干活期间群里继续 +1(食客 5..6)
    wait_bot_reply                   <- 断言回复 = 4 人; 且本次 prompt 看不到 e/f(快照定格)
    chat(g..h, "+1")                 <- 再灌 2 条(食客 7..8)
    call_bot(再统计一下有几个人)       <- 同步提交第二次, 断言回复 = 8 人
    call_bot(提交到回复之间 / 回复之后到本次提交, 各新来了几个人订餐)
                                     <- 第三问, 断言食客5/6 归"提交之后、回复之前",
                                        食客7/8 归"回复之后"(判归属, 不判累计口径)

顺带验证群聊背景格式(2026-12-09 规则):
  · 派活窗口 = 上次 @ 之后的消息, 窗口开头是自己上一轮回复;
  · 第一次: 回复在窗口最前面(后面没人插话) ⇒ 不输出锚点;
  · 第二次: bot 的回复在时间线上夹在食客5/6 与食客7/8 之间 ⇒ 输出三行锚点
      [以上是你执行上一轮任务期间收到的消息] / <bot> 在此给出上一轮的回复 /
      [以上回复之后收到的消息], 段头时间精确到秒(分钟级分不出先后);
  · 第三次: 窗口里只有自己上一轮回复 ⇒ 又不输出锚点;
  · 回复正文不会被当背景复述一遍(它已经在 ctx 的 assistant 位)。
"""
import argparse
import json
import os
import re
import sqlite3
import subprocess
import sys
import tempfile
import time

from history_client import Client, VerifyError, require, safe, user_prompts

DINERS = ["食客%d" % i for i in range(1, 9)]
PASSWORD = "123456"
FIRST_ASK = "统计一下有几个人"
SECOND_ASK = "再统计一下有几个人"
# 不提具体人数: 第一次可能答 4 也可能答 6(实时查群), 引用人数会让模型去纠错而跑题
THIRD_ASK = ("我说「%s」的那次(第一次统计): 从任务提交到你回复我之间, 又新来了几个人订餐? "
             "你回复之后, 到我这次提交之前, 又新来了几个人订餐?" % FIRST_ASK)
PLACEHOLDER = "在此给出上一轮的回复"
CN_NUM = {2: "两", 4: "四", 8: "八"}
CN_NUM_REV = {v: k for k, v in CN_NUM.items()}
CN_NUM_REV["二"] = 2


def now_ms():
    return int(time.time() * 1000)


def find_db_edit(explicit):
    """db_edit.py 要找得到: 显式参数 > 用例目录(tools/) > 源码树(agent_cli/tools/)。"""
    if explicit:
        p = os.path.abspath(explicit)
        require(os.path.isfile(p), "db_edit.py 不存在: " + p)
        return p
    here = os.path.dirname(os.path.abspath(__file__))
    for rel in ("../tools/db_edit.py", "../../../tools/db_edit.py"):
        p = os.path.abspath(os.path.join(here, rel))
        if os.path.isfile(p):
            return p
    raise VerifyError("找不到 db_edit.py(用 --db-edit 指定), 用例目录=%s" % here)


def last_message_ms(data_dir, channel):
    """群内最后一条消息的时间: 造的消息不能早于它, 否则时间线倒挂(db_edit 会直接报错)。"""
    db = os.path.join(data_dir, "chat.db")
    require(os.path.isfile(db), "server 数据库不存在: " + db)
    conn = sqlite3.connect(db)
    try:
        row = conn.execute('SELECT MAX(created_at) FROM "msg_%s"' % channel).fetchone()
    except sqlite3.Error:
        return 0
    finally:
        conn.close()
    return int(row[0] or 0) if row else 0


def run_db_edit(script, data_dir, doc):
    fd, path = tempfile.mkstemp(suffix=".json", prefix="order_smoke_")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(doc, f, ensure_ascii=False)
        p = subprocess.run([sys.executable, script, "--input", path, "--data", data_dir],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        raw = p.stdout
        try:
            out = raw.decode("utf-8")
        except UnicodeDecodeError:
            out = raw.decode("gbk", "replace")
        return p.returncode, out
    finally:
        try:
            os.remove(path)
        except OSError:
            pass


def seed(script, data_dir, channel, space, users, texts, base_ms, bot_id=""):
    """写一批用户/群消息。users 为空 = 只追加消息(用户已建)。

    texts 每项 (who, text) 或 (who, text, "bot"); bot 那条 who 忽略, 用 bot_id
    当 user_id(bot 也是 users 一行, 与真实落库一致, 背景里会被认成"自己")。
    """
    doc = {"messages": []}
    if users:
        doc["users"] = [{"name": n, "password": PASSWORD, "role": "member",
                         "spaces": [space]} for n in users]
    for i, item in enumerate(texts):
        who, text = item[0], item[1]
        kind = item[2] if len(item) > 2 else "user"
        doc["messages"].append({"channelId": channel, "sender": bot_id if kind == "bot" else who,
                                "sender_kind": kind, "text": text,
                                "created_at": base_ms + i * 1000})
    rc, out = run_db_edit(script, data_dir, doc)
    require(rc == 0, "db_edit 失败(rc=%d): %s" % (rc, safe(out[-800:])))
    return out


_DUMP = {}


def wait_task_started(c, marker, timeout=45):
    """等这次 @ 对应的 chat 任务落库 = 派活 prompt 已经在 server 侧定格。

    提交后马上灌新消息会和"构 prompt / 派活"抢跑: 抢输了新消息就进了本轮快照。
    任务出现即视为快照已定, 之后再往群里写才是"bot 干活期间用户接着说"。
    """
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        try:
            return c.find_chat_task(marker)
        except VerifyError as e:
            last = e
        time.sleep(0.3)
    raise VerifyError("任务未在 %ds 内启动: %s" % (timeout, safe(last)))


def has_number(text, n):
    for m in re.findall(r"\d+", text or ""):
        if int(m) == n:
            return True
    cn = CN_NUM.get(n)
    return bool(cn) and cn in text


def people_counts(text):
    """抓回复里"N 人/位/个"的数字(阿拉伯 + 中文), 用来数它给的每一段人数。"""
    out = []
    for m in re.findall(r"([0-9]+|[零一二两三四五六七八九十]+)\s*(?:人|位|个)", text or ""):
        if m.isdigit():
            out.append(int(m))
        elif m in CN_NUM_REV:
            out.append(CN_NUM_REV[m])
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", required=True)
    ap.add_argument("--token", required=True)
    ap.add_argument("--channel", required=True)
    ap.add_argument("--space", required=True)
    ap.add_argument("--bot", required=True)
    ap.add_argument("--bot-name", required=True)
    ap.add_argument("--server-data", required=True)
    ap.add_argument("--db-edit", default="")
    ap.add_argument("--timeout", type=int, default=240)
    args = ap.parse_args()

    script = find_db_edit(args.db_edit)
    c = Client(args.server, args.token, args.channel, args.bot, args.bot_name, args.timeout)

    # ---- 1) 注册 8 个用户 + 食客 1..4 各 +1 ----
    base = max(now_ms(), last_message_ms(args.server_data, args.channel) + 1000)
    seed(script, args.server_data, args.channel, args.space, DINERS,
         [(DINERS[i], "+1") for i in range(4)], base)
    print("[order-verify] 已注册 %d 个用户, 写入 4 条 +1" % len(DINERS))

    # ---- 2) 异步提交第一次(不等回复); 等任务启动 = prompt 快照已定格 ----
    seq1 = c.post_mention(FIRST_ASK)
    _, detail1 = wait_task_started(c, FIRST_ASK)
    prompt1 = user_prompts(detail1)[-1]
    _DUMP["prompt1"] = prompt1
    print("[order-verify] 已提交「%s」, 任务已启动(prompt 已定格), 接着灌食客5/6" % FIRST_ASK)

    # ---- 3) bot 干活期间群里继续 +1(晚于快照, 不该进本轮 prompt) ----
    base2 = max(now_ms(), last_message_ms(args.server_data, args.channel) + 1000)
    seed(script, args.server_data, args.channel, args.space, [],
         [(DINERS[4], "+1"), (DINERS[5], "+1")], base2)

    # ---- 4) 等第一次回复: 应回答 4 ----
    reply1 = c.wait_reply(seq1)
    _DUMP["reply1"] = reply1
    print("[order-verify] 第一次回复: " + safe(reply1))
    # 只要求"看到了 4 条 +1"。放宽到 4/6: bot 干活时会调 group_info 实时查群, 能读到提交后
    # 才灌进来的 5/6(实测 deepseek-flash 就答 6 人), 那是它的选择, 不是背景泄漏 ——
    # "快照定格"由下面 prompt1 不含食客5 的断言保证。
    require(has_number(reply1, 4) or has_number(reply1, 6),
            "第一次统计既没答 4 也没答 6, 实际: " + safe(reply1))
    require(prompt1.count('"+1"') >= 4, "第一次派活的背景里看不到 4 条 +1: " + safe(prompt1[:400]))
    require(PLACEHOLDER not in prompt1,
            "窗口里的回复在开头(没人插话), 不该输出「任务完成」占位: " + safe(prompt1[:400]))
    late = '"%s", "content"' % DINERS[4]
    require(late not in prompt1,
            "任务启动后才发的 +1 混进了本次派活背景(不是快照定格): " + safe(prompt1[:600]))

    # ---- 4) 食客 7..8 再 +1, 同步提交第二次: 应回答 8 ----
    base3 = max(now_ms(), last_message_ms(args.server_data, args.channel) + 1000)
    seed(script, args.server_data, args.channel, args.space, [],
         [(DINERS[6], "+1"), (DINERS[7], "+1")], base3)

    seq2 = c.post_mention(SECOND_ASK)
    reply2 = c.wait_reply(seq2)
    _DUMP["reply2"] = reply2
    print("[order-verify] 第二次回复: " + safe(reply2))
    require(has_number(reply2, 8), "第二次统计应回答 8 人, 实际: " + safe(reply2))

    _, detail2 = c.find_chat_task(SECOND_ASK)
    prompt2 = user_prompts(detail2)[-1]
    _DUMP["prompt2"] = prompt2
    require("以下是群聊里最近的对话" in prompt2, "第二次派活丢了群聊背景")
    require(prompt2.count('"+1"') >= 4, "第二次派活的背景里看不到新写的 4 条 +1")
    # 时序真相: 食客5/6 在 bot 干活时说, bot 的回复落在它们之后、食客7/8 之前
    # ⇒ 回复被夹在发言中间, 正好是"有人插话"的那种, 应恰好输出 1 行「<名字> 任务完成」
    require(prompt2.count(PLACEHOLDER) == 1,
            "回复被夹在中间(前后都有人说话), 应恰好输出 1 行「<名字> 任务完成」, 实际 %d 次: "
            % prompt2.count(PLACEHOLDER) + safe(prompt2[:600]))
    feat = reply1.strip()[:16]
    if len(feat) >= 6:
        require(feat not in prompt2, "上一轮回复正文又被当背景复述了一遍")

    # ---- 5) 第三问: 按"提交->回复之间" / "回复->本次提交之间"分两段数人 ----
    # 时序真相: 食客5/6 落在第一次任务的"提交到回复"之间, 食客7/8 落在"回复之后到本次提交"之间
    # ⇒ 期望它答 2 人(食客5/6) + 2 人(食客7/8), 靠的就是 prompt2 里占位行夹在中间那个位置信息
    seq3 = c.post_mention(THIRD_ASK)
    reply3 = c.wait_reply(seq3)
    _DUMP["reply3"] = reply3
    print("[order-verify] 第三次回复: " + safe(reply3))

    named = [n for n in (DINERS[4], DINERS[5], DINERS[6], DINERS[7]) if n in reply3]
    require(len(named) >= 3, "时序问答没把食客5~8 点出来(只提到 %s): %s"
            % (safe(str(named)), safe(reply3)))
    # 判"归属"而不是数字: 说"回复前累计 6 人"是合法的累计口径, 但把 5/6 归到
    # "我回复之后"就是完全没理解时序 —— 5/6 是任务执行期间发出的, 只是那轮快照没带上
    misplaced = re.search(r"回复(?:之后|以后|后)[\s\S]{0,40}食客[56]", reply3)
    require(not misplaced,
            "把食客5/6 归到了「我回复之后」: " + safe(misplaced.group(0) if misplaced else ""))
    # 后段必须点出 7/8: "回复之后…食客7、食客8"(不卡词序, 模型常说"从提交到回复之间"这类)
    after78 = re.search(r"回复(?:之后|以后|后)[\s\S]{0,60}食客[78]", reply3)
    require(after78, "没把食客7/8 落到「我回复之后」这段: " + safe(reply3[:800]))
    require(2 in people_counts(reply3),
            "回复之后那段的人数是 2, 回复里没给出 2: " + safe(reply3))

    _, detail3 = c.find_chat_task(THIRD_ASK)
    prompt3 = user_prompts(detail3)[-1]
    _DUMP["prompt3"] = prompt3
    require(PLACEHOLDER not in prompt3,
            "第三次派活的窗口里只有自己上一轮回复(没人插话), 不该输出占位: " + safe(prompt3[:600]))

    print("[order-verify] OK 首次统计 -> 8 人 -> 时序 2+2, 新消息没进第一轮快照, 背景锚点 1 处/无重复正文")
    return 0


if __name__ == "__main__":
    rc = 0
    try:
        rc = main()
    except (VerifyError, OSError, ValueError) as e:
        print("[order-verify] FAIL: " + safe(e), file=sys.stderr)
        # 测试框架会把 stderr 截断(中文转义后膨胀), 失败原因 + 两轮 prompt/回复另存一份
        _DUMP["error"] = str(e)
        rc = 1
    try:
        with open(os.path.join(tempfile.gettempdir(), "order_verify_dump.json"),
                  "w", encoding="utf-8") as f:
            json.dump(_DUMP, f, ensure_ascii=False, indent=1)
    except OSError:
        pass
    sys.exit(rc)
