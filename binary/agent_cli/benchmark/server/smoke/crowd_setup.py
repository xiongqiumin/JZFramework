#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""并发冒烟(smoke_crowd)的 setup: 造 20~50 个人 + 让所有人同时发言。

做的事:
  1) 管理员逐个生成注册邀请 → 自助注册 N-1 个新用户(加上评测自带的客户 = N 个人);
  2) 一批 /api/admin/space/members 把他们全部拉进同一个群;
  3) 开几条 SSE 长连接(/api/events, 管理员 + 头几个用户), 记下广播到了哪些消息;
  4) threading.Barrier 让 N 个人**同时**发第一批, 再各发 ROUNDS 轮; 逐条记录耗时/状态/seq;
  5) 结果写 <root>/crowd_state.json 给 verify 核对。

人数/轮数/SSE 条数用环境变量调(不占用例参数, 与其它 smoke 的 setup 同一套入参):
    JZ_CROWD_USERS=20..50 (默认 30)  JZ_CROWD_ROUNDS=1..5 (默认 2)  JZ_CROWD_SSE=0..8 (默认 4)

⚠ 这里只发普通群消息, 不 @bot: 派活由 C++ 用用例 prompt 走(它才是"真实一条 @ 链路")。
"""
import argparse
import json
import os
import sys
import threading
import time

from history_client import VerifyError, http_json, require, safe

CASE_MARK = "CROWD-SMOKE"


def env_int(name, default, lo, hi):
    try:
        v = int(os.environ.get(name, "") or default)
    except ValueError:
        v = default
    return max(lo, min(hi, v))


def pct(sorted_ms, p):
    if not sorted_ms:
        return 0.0
    k = min(len(sorted_ms) - 1, int(round((len(sorted_ms) - 1) * p)))
    return sorted_ms[k]


class SseListener(threading.Thread):
    """一条 /api/events 长连接: 只数 chat 事件里的消息 id(去重), 不做业务判断。"""

    def __init__(self, server, token, who, stop, deadline):
        threading.Thread.__init__(self, daemon=True)
        self.server = server.rstrip("/")
        self.token = token
        self.who = who
        self.stop = stop
        self.deadline = deadline
        self.ids = set()
        self.error = ""
        self.open_ok = False

    def run(self):
        import http.client
        from urllib.parse import urlparse
        u = urlparse(self.server)
        try:
            conn = http.client.HTTPConnection(u.hostname, u.port or 80, timeout=2.0)
            conn.request("GET", "/api/events", headers={
                "Authorization": "Bearer " + self.token,
                "Accept": "text/event-stream",
            })
            resp = conn.getresponse()
            if resp.status != 200:
                self.error = "HTTP %d" % resp.status
                return
            self.open_ok = True
            ev, data = "", []
            while not self.stop.is_set() and time.time() < self.deadline:
                try:
                    line = resp.readline()
                except Exception:   # noqa: BLE001  socket 超时: 继续等 stop
                    if self.stop.is_set():
                        break
                    continue
                if not line:
                    break
                s = line.decode("utf-8", "replace").rstrip("\r\n")
                if s == "":
                    if ev == "chat" and data:
                        try:
                            m = json.loads("\n".join(data))
                            if m.get("id"):
                                self.ids.add(m["id"])
                        except ValueError:
                            pass
                    ev, data = "", []
                elif s.startswith("event: "):
                    ev = s[7:]
                elif s.startswith("data: "):
                    data.append(s[6:])
                elif s.startswith(":"):
                    pass          # keepalive 注释
            conn.close()
        except Exception as e:  # noqa: BLE001
            self.error = str(e)


def main():
    ap = argparse.ArgumentParser()
    # 与 agent_server_test 的 setup 入参固定清单对齐(用不到也必须有, 否则 argparse 直接报错)
    ap.add_argument("--server", required=True)
    ap.add_argument("--token", required=True)
    ap.add_argument("--channel", required=True)
    ap.add_argument("--space", required=True)
    ap.add_argument("--bot", default="")
    ap.add_argument("--bot-name", default="")
    ap.add_argument("--admin-name", default="admin")
    ap.add_argument("--customer-token", default="")
    ap.add_argument("--customer-id", default="")
    ap.add_argument("--customer-name", default="")
    ap.add_argument("--root", required=True)
    ap.add_argument("--data", default="")
    args = ap.parse_args()

    base = args.server.rstrip("/")
    users   = env_int("JZ_CROWD_USERS", 30, 20, 50)   # 20~50 人(需求范围)
    rounds  = env_int("JZ_CROWD_ROUNDS", 2, 1, 5)
    sse_n   = env_int("JZ_CROWD_SSE", 4, 0, 8)
    timeout = 60.0

    def api(method, path, body=None, token=args.token, tmo=30):
        st, j = http_json(method, base + path, body=body, token=token, timeout=tmo)
        require(st == 200, "%s %s -> %s %s" % (method, path, st, safe(j)))
        return j

    # ---- 1) 造人: 客户已存在, 再注册 users-1 个 ---------------------------------
    people = []
    if args.customer_token and args.customer_id:
        people.append({"idx": 0, "id": args.customer_id,
                       "name": args.customer_name or "客户", "token": args.customer_token})
    need = users - len(people)
    for i in range(need):
        idx = len(people)
        inv = api("POST", "/api/admin/invites", {"expiresDays": 7})
        code = inv.get("code") or ""
        require(code, "邀请码为空: %s" % safe(inv))
        st, j = http_json("POST", base + "/api/auth/register", body={
            "code": code,
            "name": "压测用户%02d" % (idx + 1),
            "password": "crowd-test-123456",
        }, timeout=timeout)
        require(st == 200 and isinstance(j, dict) and j.get("token") and j.get("id"),
                "注册第 %d 个用户失败: HTTP %s %s" % (idx + 1, st, safe(j)))
        people.append({"idx": idx, "id": j["id"], "name": "压测用户%02d" % (idx + 1),
                       "token": j["token"]})
    require(len(people) == users, "只造出 %d 人(要 %d)" % (len(people), users))

    # ---- 2) 一批拉进同一个群(评测自带客户已在群里, 跳过) -------------------------
    newcomers = [{"kind": "user", "id": p["id"]} for p in people
                 if p["id"] != args.customer_id]
    for i in range(0, len(newcomers), 20):        # 20 个一批, 别指望单请求无上限
        api("POST", "/api/admin/space/members", {
            "spaceId": args.space, "add": newcomers[i:i + 20]})
    members = api("GET", "/api/space/members?spaceId=" + args.space)
    ids = set()
    for m in members.get("members") or []:
        # /api/space/members 的字段是 userId(不是 refId/id); bot 行的 userId 是 bot 的 users.id
        if isinstance(m, dict) and m.get("kind") == "user":
            ids.add(m.get("userId") or "")
    missing = [p["name"] for p in people if p["id"] not in ids]
    require(not missing, "这些人没进群: %s" % ", ".join(missing[:8]))

    # ---- 3) 几条 SSE 长连接, 记录广播是否送到每个人 ------------------------------
    deadline = time.time() + max(timeout, 30.0)
    stop = threading.Event()
    listeners = []
    picks = [("admin", args.token)] + [("u%02d" % p["idx"], p["token"]) for p in people[:sse_n]]
    for who, tk in picks[:1 + sse_n]:
        th = SseListener(base, tk, who, stop, deadline)
        th.start()
        listeners.append(th)
    time.sleep(0.5)                                # 让连接先建立, 免得漏掉第一批

    # ---- 4) 所有人同时发第一批, 再各发 rounds 轮 --------------------------------
    barrier = threading.Barrier(len(people))
    lock = threading.Lock()
    latencies, failures, markers = [], [], []

    def post_one(p, r):
        text = "%s u%02d r%d" % (CASE_MARK, p["idx"], r)
        t0 = time.time()
        try:
            st, j = http_json("POST", base + "/api/messages", body={
                "channelId": args.channel, "text": text, "mentions": [],
            }, token=p["token"], timeout=timeout)
            dt = (time.time() - t0) * 1000.0
            with lock:
                if st == 200 and isinstance(j, dict) and (j.get("message") or {}).get("seq"):
                    latencies.append(dt)
                    markers.append({"text": text, "userId": p["id"], "idx": p["idx"],
                                    "seq": int(j["message"]["seq"]), "ms": round(dt, 1)})
                else:
                    failures.append({"text": text, "status": st, "resp": safe(j)[:200],
                                     "ms": round(dt, 1)})
        except Exception as e:  # noqa: BLE001  超时/断连都记成失败, 不中断其它人
            with lock:
                failures.append({"text": text, "status": 0, "resp": str(e)[:200]})

    def worker(p):
        try:
            barrier.wait(timeout=30)
        except threading.BrokenBarrierError:
            with lock:
                failures.append({"text": "barrier-broken u%02d" % p["idx"], "status": 0,
                                 "resp": "barrier"})
            return
        for r in range(rounds):
            post_one(p, r)

    t0 = time.time()
    threads = [threading.Thread(target=worker, args=(p,)) for p in people]
    for t in threads:
        t.start()
    for t in threads:
        t.join(timeout=max(timeout, 60) + rounds * 10)
    burst_s = time.time() - t0

    # ---- 5) 收尾: 停 SSE, 落状态 -------------------------------------------------
    time.sleep(0.6)
    stop.set()
    for th in listeners:
        th.join(timeout=5)

    sse = [{"who": th.who, "open": th.open_ok, "count": len(th.ids), "error": th.error}
           for th in listeners]
    lat = sorted(latencies)
    state = {
        "users": users, "rounds": rounds, "channel": args.channel, "space": args.space,
        "mark": CASE_MARK,
        "people": [{"idx": p["idx"], "id": p["id"], "name": p["name"]} for p in people],
        "markers": markers, "failures": failures,
        "latency": {"n": len(lat), "p50": round(pct(lat, 0.50), 1),
                    "p95": round(pct(lat, 0.95), 1),
                    "max": round(lat[-1], 1) if lat else 0.0},
        "sse": sse, "burstSeconds": round(burst_s, 2),
    }
    os.makedirs(args.root, exist_ok=True)
    with open(os.path.join(args.root, "crowd_state.json"), "w", encoding="utf-8") as f:
        json.dump(state, f, ensure_ascii=False)

    print("[crowd-setup] users=%d rounds=%d posted=%d failed=%d p50=%.0fms p95=%.0fms "
          "max=%.0fms burst=%.1fs sse=%s"
          % (users, rounds, len(markers), len(failures),
             state["latency"]["p50"], state["latency"]["p95"], state["latency"]["max"],
             burst_s, ",".join("%s:%d%s" % (s["who"], s["count"], "" if s["open"] else "!")
                               for s in sse)))
    if failures:
        print("[crowd-setup] FAIL: %d 条发言失败, 例: %s"
              % (len(failures), safe(failures[0])), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (VerifyError, OSError, ValueError) as e:
        print("[crowd-setup] FAIL: " + safe(e), file=sys.stderr)
        sys.exit(1)
