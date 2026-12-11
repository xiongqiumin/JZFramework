#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""并发冒烟(smoke_crowd)的 verify: 核对 "20~50 个人同时发言" 有没有丢消息/串作者/乱 seq。

判据(全部必须成立):
  1) crowd_setup 记下的每条发言, 在 /api/messages 里**恰好一条**, kind=user, 作者是那个人;
  2) seq 在整个群里唯一且严格递增(并发写不重号、不乱序);
  3) 群里的用户消息条数 >= 人数×轮数(多出来的是 C++ 自己那条 @bot);
  4) /api/channels 的 messageCount >= 同一条数(列表页/详情页同源);
  5) 每条 SSE 长连接都收齐了全部发言(广播没有漏给谁);
  6) setup 里零失败; 延迟 p95 <= JZ_CROWD_P95_MS(默认 3000ms), max <= 10000ms。

阈值只是"别慢到明显不正常"的下限, 具体数值随机器走, 变慢先看这里打印的分布。
"""
import argparse
import json
import os
import sys

from history_client import VerifyError, http_json, require, safe

P95_MS = int(os.environ.get("JZ_CROWD_P95_MS", "3000"))
MAX_MS = int(os.environ.get("JZ_CROWD_MAX_MS", "10000"))


def list_all(base, token, channel, timeout=30):
    """按 after 翻页拉全量消息(接口的 limit 是变动的, 不猜上限)。"""
    out, after = [], 0
    for _ in range(200):
        st, j = http_json("GET", "%s/api/messages?channelId=%s&after=%d&limit=200"
                          % (base, channel, after), token=token, timeout=timeout)
        require(st == 200, "拉消息失败: HTTP %s %s" % (st, safe(j)))
        msgs = j.get("messages") or []
        if not msgs:
            break
        out.extend(msgs)
        nxt = int(msgs[-1].get("seq") or 0)
        if nxt <= after:
            break
        after = nxt
        if len(msgs) < 200:
            break
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", required=True)
    ap.add_argument("--token", required=True)
    ap.add_argument("--channel", required=True)
    ap.add_argument("--space", default="")
    ap.add_argument("--bot", default="")
    ap.add_argument("--bot-name", default="")
    ap.add_argument("--admin-name", default="admin")
    ap.add_argument("--customer-token", default="")
    ap.add_argument("--customer-id", default="")
    ap.add_argument("--customer-name", default="")
    ap.add_argument("--root", required=True)
    ap.add_argument("--data", default="")
    ap.add_argument("--timeout", type=int, default=120)
    args = ap.parse_args()

    base = args.server.rstrip("/")
    state_path = os.path.join(args.root, "crowd_state.json")
    require(os.path.isfile(state_path), "找不到 setup 的现场状态: " + state_path)
    with open(state_path, "r", encoding="utf-8") as f:
        state = json.load(f)

    users = state["users"]
    rounds = state["rounds"]
    channel = state["channel"] or args.channel
    expected = users * rounds

    # ---- 6a) setup 侧: 发言本身零失败 ----------------------------------------
    # ⚠ 消息参数是**立刻求值**的: 空列表时 failures[0] 会先抛 IndexError, 所以这里用切片
    failures = state.get("failures") or []
    require(not failures, "setup 里有 %d 条发言失败: %s" % (len(failures), safe(failures[:1])))

    # ---- 1) 全量消息里逐条核对作者与唯一性 -----------------------------------
    msgs = list_all(base, args.token, channel)
    require(msgs, "群里一条消息都没有")
    by_text = {}
    for m in msgs:
        by_text.setdefault(m.get("text") or "", []).append(m)

    missing, wrong_owner, dup = [], [], []
    for mk in state["markers"]:
        hits = by_text.get(mk["text"]) or []
        if not hits:
            missing.append(mk["text"])
        elif len(hits) > 1:
            dup.append(mk["text"])
        else:
            m = hits[0]
            if m.get("kind") != "user" or (m.get("userId") or "") != mk["userId"]:
                wrong_owner.append("%s -> kind=%s userId=%s(应 user/%s)"
                                   % (mk["text"], m.get("kind"), m.get("userId"), mk["userId"]))
    require(not missing, "%d 条发言丢了(共 %d), 例: %s"
            % (len(missing), len(state["markers"]), safe(missing[:3])))
    require(not dup, "%d 条发言重复落库, 例: %s" % (len(dup), safe(dup[:3])))
    require(not wrong_owner, "作者归属不对: %s" % safe(wrong_owner[:3]))

    # ---- 2) seq 唯一且严格递增 ------------------------------------------------
    seqs = [int(m.get("seq") or 0) for m in msgs]
    require(all(s > 0 for s in seqs), "有消息 seq<=0: %s" % seqs[:5])
    require(len(set(seqs)) == len(seqs), "seq 有重复(并发写重号): %d 条里 %d 个不同"
            % (len(seqs), len(set(seqs))))
    require(seqs == sorted(seqs), "seq 不是递增返回(接口顺序乱了)")

    # ---- 3) 条数下限 ----------------------------------------------------------
    user_msgs = [m for m in msgs if m.get("kind") == "user"]
    require(len(user_msgs) >= expected,
            "用户消息只有 %d 条(应 >= 人数×轮数 = %d)" % (len(user_msgs), expected))

    # ---- 4) 群列表里的计数同源 ------------------------------------------------
    st, j = http_json("GET", base + "/api/channels", token=args.token, timeout=30)
    require(st == 200, "拉群列表失败: HTTP %s" % st)
    count = -1
    for sp in j.get("spaces") or []:
        for ch in sp.get("channels") or []:
            if ch.get("id") == channel:
                count = int(ch.get("messageCount") or 0)
    require(count >= expected, "群列表 messageCount=%d, 小于人数×轮数 %d" % (count, expected))

    # ---- 5) SSE 广播: 每条连接都要收齐 ----------------------------------------
    sse = state.get("sse") or []
    require(sse, "setup 没开任何 SSE 连接(状态文件里 sse 为空)")
    for s in sse:
        require(s.get("open"), "SSE %s 没连上: %s" % (s.get("who"), safe(s.get("error"))))
        require(int(s.get("count") or 0) >= expected,
                "SSE %s 只收到 %d 条(应 >= %d): 广播漏了" % (s.get("who"), s.get("count"), expected))

    # ---- 6b) 延迟分布 ---------------------------------------------------------
    lat = state.get("latency") or {}
    require(float(lat.get("p95") or 0) <= P95_MS,
            "p95=%.0fms 超过阈值 %dms(并发下明显变慢)" % (lat.get("p95") or 0, P95_MS))
    require(float(lat.get("max") or 0) <= MAX_MS,
            "max=%.0fms 超过阈值 %dms(有请求被拖住)" % (lat.get("max") or 0, MAX_MS))

    print("[crowd-verify] OK users=%d rounds=%d posted=%d total=%d userMsgs=%d "
          "p50=%.0fms p95=%.0fms max=%.0fms burst=%.1fs sse=%s"
          % (users, rounds, len(state["markers"]), len(msgs), len(user_msgs),
             lat.get("p50") or 0, lat.get("p95") or 0, lat.get("max") or 0,
             state.get("burstSeconds") or 0,
             ",".join("%s:%d" % (s["who"], s.get("count") or 0) for s in sse)))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (VerifyError, OSError, ValueError, KeyError, IndexError, TypeError) as e:
        print("[crowd-verify] FAIL: " + safe(e), file=sys.stderr)
        sys.exit(1)
