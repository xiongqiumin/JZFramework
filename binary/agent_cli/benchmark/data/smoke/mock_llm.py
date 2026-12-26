#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""有状态假 LLM: 一直给 get_datetime 工具调用, 见到总结收尾提示后改回纯文本。

argv: <port> <state_dir> <wrap_mark>
/health -> {"agentCalls": N, "toolCalls": M, "sawWrap": bool}
"""
import json
import os
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1])
STATE_DIR = sys.argv[2]
WRAP_MARK = sys.argv[3]

def tool_reply(n):
    # 交替调用不同工具(不同 tool 名), 躲开 JZToolLoopDetector 的"同签名重复"检测,
    # 这样才能真正跑到 maxRounds=10 触发 wrapUp, 而不是提前被循环检测中止。
    name = "get_datetime" if n % 2 else "search_file"
    args = "{}" if name == "get_datetime" else '{"patterns": ["none%d"]}' % n
    return {
        "role": "assistant",
        "content": "我先查一下(第 %d 次)。" % n,
        "tool_calls": [{
            "id": "call_%d" % n,
            "type": "function",
            "function": {"name": name, "arguments": args},
        }],
    }
SUMMARY_REPLY = "已按你的要求总结: 任务在轮数上限前正常收尾, 不再调用工具。"
USAGE = {"prompt_tokens": 2, "completion_tokens": 2, "total_tokens": 4}


class State:
    agent_calls = 0
    tool_calls = 0
    saw_wrap = False
    lock = threading.Lock()


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def _read_body(self):
        if "chunked" in (self.headers.get("Transfer-Encoding") or "").lower():
            out = b""
            while True:
                line = self.rfile.readline().strip()
                if not line:
                    break
                n = int(line.split(b";")[0], 16)
                if n == 0:
                    self.rfile.readline()
                    break
                out += self.rfile.read(n)
                self.rfile.read(2)
            return out
        return self.rfile.read(int(self.headers.get("Content-Length") or 0))

    def do_GET(self):
        if self.path.startswith("/health"):
            with State.lock:
                body = json.dumps({"agentCalls": State.agent_calls,
                                   "toolCalls": State.tool_calls,
                                   "sawWrap": State.saw_wrap}).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self.send_response(404)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_POST(self):
        raw = self._read_body()
        try:
            req = json.loads(raw.decode("utf-8")) if raw else {}
        except Exception:
            req = {}
        # 判定是否出现总结收尾提示(任何一条消息里含 WRAP_MARK)
        texts = []
        for m in req.get("messages") or []:
            c = m.get("content")
            if isinstance(c, str):
                texts.append(c)
            elif isinstance(c, list):
                for part in c:
                    if isinstance(part, dict) and isinstance(part.get("text"), str):
                        texts.append(part["text"])
        is_wrap = any(WRAP_MARK in t for t in texts)

        with State.lock:
            State.agent_calls += 1
            if is_wrap:
                State.saw_wrap = True
            use_tool = not State.saw_wrap
            if use_tool:
                State.tool_calls += 1
            reply = tool_reply(State.agent_calls) if use_tool else SUMMARY_REPLY

        print("mock call #%d wrap=%s -> %s" %
              (State.agent_calls, is_wrap, "tool" if use_tool else "summary"), flush=True)

        if not req.get("stream", False):
            data = json.dumps({
                "id": "mock", "object": "chat.completion", "created": 0, "model": "mock",
                "choices": [{"index": 0, "message": reply, "finish_reason": "tool_calls" if use_tool else "stop"}],
                "usage": USAGE}, ensure_ascii=False).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return

        head = {"id": "mock", "object": "chat.completion.chunk", "created": 0, "model": "mock",
                "choices": [{"index": 0, "delta": reply, "finish_reason": None}], "usage": USAGE}
        tail = {"id": "mock", "object": "chat.completion.chunk", "created": 0, "model": "mock",
                "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls" if use_tool else "stop"}]}
        frames = [b"data: " + json.dumps(f, ensure_ascii=False).encode("utf-8") + b"\n\n"
                  for f in (head, tail)] + [b"data: [DONE]\n\n"]
        body = b"".join(b"%x\r\n" % len(f) + f + b"\r\n" for f in frames) + b"0\r\n\r\n"
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream; charset=utf-8")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()
        self.wfile.write(body)


if __name__ == "__main__":
    print("mock llm ready on %d" % PORT, flush=True)
    ThreadingHTTPServer(("127.0.0.1", PORT), H).serve_forever()
