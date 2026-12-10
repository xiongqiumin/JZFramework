# -*- coding: utf-8 -*-
"""history_setup.py / history_verify.py 共用的 HTTP 客户端。

环境由 agent_server_test.cpp 构造, 这里只按传入的 server/token/channel/bot 调 API。
"""
import json
import time
import urllib.error
import urllib.parse
import urllib.request

ROLE_USER = ("ROLE_USER", "user")


class VerifyError(Exception):
    pass


def safe(text):
    """JZProcess 管道按本地编码读, 输出统一转义成 ASCII。"""
    return str(text).encode("unicode_escape").decode("ascii")


def require(cond, msg):
    if not cond:
        raise VerifyError(msg)


def http_json(method, url, body=None, token=None, timeout=15):
    data = None
    headers = {"Accept": "application/json"}
    if body is not None:
        data = json.dumps(body, ensure_ascii=False).encode("utf-8")
        headers["Content-Type"] = "application/json; charset=utf-8"
    if token:
        headers["Authorization"] = "Bearer " + token
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            raw = r.read().decode("utf-8", "replace")
            status = r.status
    except urllib.error.HTTPError as e:
        raw = e.read().decode("utf-8", "replace")
        status = e.code
    except urllib.error.URLError as e:
        raise VerifyError("request failed %s %s: %s" % (method, url, e))
    obj = json.loads(raw) if raw else None
    return status, obj


def user_prompts(detail):
    out = []
    for m in detail.get("history") or []:
        if not isinstance(m, dict) or m.get("role") not in ROLE_USER:
            continue
        parts = m.get("parts") or []
        text = "".join((p.get("text") or "") for p in parts if isinstance(p, dict))
        if text:
            out.append(text)
    return out


class Client:
    def __init__(self, base, token, channel, bot_key, bot_name, timeout=120):
        self.base = base.rstrip("/")
        self.token = token
        self.channel = channel
        self.bot_key = bot_key
        self.bot_name = bot_name
        self.timeout = timeout

    def get(self, path, timeout=15):
        st, j = http_json("GET", self.base + path, token=self.token, timeout=timeout)
        require(st == 200, "GET %s -> %s %s" % (path, st, safe(j)))
        return j

    def post(self, path, body, timeout=15):
        st, j = http_json("POST", self.base + path, body=body, token=self.token, timeout=timeout)
        require(st == 200, "POST %s -> %s %s" % (path, st, safe(j)))
        return j

    def find_chat_task(self, marker):
        data = self.get("/api/tasks?limit=100&origin=chat")
        for t in data.get("tasks") or []:
            tid = t.get("id")
            if not tid:
                continue
            try:
                d = self.get("/api/tasks/detail?id=" + urllib.parse.quote(tid))
            except VerifyError:
                continue
            if any(marker in p for p in user_prompts(d)):
                return tid, d
        raise VerifyError("chat task not found: %s" % safe(marker))

    def system_prompt(self, task_id):
        j = self.get("/api/agent/system-prompt?taskId=" + urllib.parse.quote(task_id))
        prompt = j.get("systemPrompt") if isinstance(j, dict) else ""
        require(prompt, "system prompt is empty")
        return prompt

    def debug_task(self, task_id):
        """admin 排障快照: A2A task + ctx 历史 + system prompt(只读)。"""
        st, j = http_json("GET", self.base + "/api/admin/debug/task?brief=1&taskId="
                          + urllib.parse.quote(task_id), token=self.token, timeout=15)
        return st, j

    def post_text_as(self, text, token):
        st, j = http_json("POST", self.base + "/api/messages", {
            "channelId": self.channel,
            "text": text,
            "mentions": [],
        }, token=token, timeout=15)
        require(st == 200, "post message -> %s %s" % (st, safe(j)))
        return j

    def post_mention(self, text):
        j = self.post("/api/messages", {
            "channelId": self.channel,
            "text": text,
            "mentions": [{"kind": "bot", "id": self.bot_key, "name": self.bot_name}],
        })
        seq = (j.get("message") or {}).get("seq")
        require(seq, "message response has no seq")
        return int(seq)

    def wait_reply(self, after_seq):
        path = "/api/messages?channelId=%s&after=%d" % (
            urllib.parse.quote(self.channel), after_seq)
        deadline = time.time() + self.timeout
        while time.time() < deadline:
            j = self.get(path)
            for m in j.get("messages") or []:
                if m.get("kind") == "bot" and m.get("text"):
                    return m["text"]
            time.sleep(0.4)
        raise VerifyError("bot did not reply in %ds" % self.timeout)

    def chat(self, marker):
        seq = self.post_mention(marker)
        reply = self.wait_reply(seq)
        task_id, detail = self.find_chat_task(marker)
        prompts = user_prompts(detail)
        require(prompts, "task has no user_msg")
        last = prompts[-1]
        require(last.count(marker) == 1,
                "current message duplicated in prompt: count=%d" % last.count(marker))
        require("在群里继续说了" not in last, "prompt has nested continue marker")
        return task_id, detail, last, reply

    def reset_context(self):
        j = self.post("/api/admin/chat/context", {
            "action": "reset",
            "channelId": self.channel,
            "botKey": self.bot_key,
        })
        nxt = j.get("nextCtxId") if isinstance(j, dict) else ""
        require(nxt, "reset context has no nextCtxId")
        return nxt
