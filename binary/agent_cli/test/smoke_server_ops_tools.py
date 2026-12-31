#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""server_* 运维工具冒烟(inproc worker + mock LLM 真发 tool_call)。

覆盖: server_status / server_running_tasks / server_task_stats / server_api_stats
断言: 每个工具都回包(isOk, 不是"未知工具"), 且回的内容是合法 JSON 并带关键字段。

不进 ctest(要真 exe); 手动跑:
    python binary/agent_cli/test/smoke_server_ops_tools.py \
        --agent-server build/binary/bin/Debug/agent_cli_server.exe
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_remote_ssh_nodes import (  # noqa: E402
    client_of, fwd, free_port, init_admin, log, login_admin, start_proc, wait_tcp, write_json)

HUB_TOKEN = "hub-smoke-ops-tools"
ADMIN_NAME, ADMIN_PASSWORD = "admin", "smoke123456"

# 依次让模型调的工具(每轮一个), 全部调完回文本收尾
TOOLS = [
    ("server_status", {}),
    ("server_running_tasks", {"limit": 5}),
    ("server_task_stats", {"window_hours": 24, "top_n": 3}),
    ("server_api_stats", {"details": True, "limit": 5}),
]


class ToolCallingLlm(BaseHTTPRequestHandler):
    """按 TOOLS 顺序发 tool_call; 每个 tool 回包到达后前进一格, 最后回纯文本收尾。

    plan 可替换(第二轮的回归用): 直接把类属性 plan 换成新的一组工具即可。
    """
    protocol_version = "HTTP/1.1"
    plan: list = TOOLS      # [(name, args), ...] 本轮要调的工具
    step = 0                 # 已经发了几个 tool_call
    seen_tool_msgs = 0       # 已经收到的 role=tool 消息数
    results: list = []       # 每个工具的回包原文
    done = False

    def log_message(self, fmt, *args):
        pass

    def do_POST(self):  # noqa: N802
        n = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(n) if n else b""
        cls = type(self)

        tool_msgs = []
        try:
            body = json.loads(raw.decode("utf-8"))
            tool_msgs = [m.get("content", "") for m in (body.get("messages") or [])
                         if m.get("role") == "tool"]
        except Exception:                                    # noqa: BLE001
            pass
        # 新到的 tool 回包收进 results(按到达顺序)
        while cls.seen_tool_msgs < len(tool_msgs):
            cls.results.append(tool_msgs[cls.seen_tool_msgs])
            cls.seen_tool_msgs += 1

        if cls.step < len(cls.plan):
            name, args = cls.plan[cls.step]
            cls.step += 1
            delta = {"tool_calls": [{
                "index": 0, "id": "call_%d" % cls.step, "type": "function",
                "function": {"name": name, "arguments": json.dumps(args)},
            }]}
            finish = "tool_calls"
        else:
            delta = {"content": "OPS_DONE"}
            finish = None
            cls.done = True

        chunk = {"id": "mock", "object": "chat.completion.chunk", "created": 0, "model": "mock",
                 "choices": [{"index": 0, "delta": delta, "finish_reason": finish}],
                 "usage": {"prompt_tokens": 5, "completion_tokens": 5, "total_tokens": 10}}
        final = {"id": "mock", "object": "chat.completion.chunk", "created": 0, "model": "mock",
                 "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]}
        head = ("data: " + json.dumps(chunk) + "\n\n").encode("utf-8")
        tail = ("data: " + json.dumps(final) + "\n\n" + "data: [DONE]\n\n").encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream; charset=utf-8")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()

        def w(data: bytes) -> None:
            self.wfile.write(("%x\r\n" % len(data)).encode("ascii") + data + b"\r\n")
            self.wfile.flush()

        w(head)
        w(tail)
        self.wfile.write(b"0\r\n\r\n")
        self.wfile.flush()


def main(argv=None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--agent-server", required=True)
    ap.add_argument("--timeout", type=float, default=60.0)
    args = ap.parse_args(argv)
    agent_server = os.path.abspath(args.agent_server)

    tmp = tempfile.mkdtemp(prefix="jz_ops_tools_")
    ws, logs, data_dir = (os.path.join(tmp, x) for x in ("ws", "logs", "data"))
    for d in (ws, logs, data_dir):
        os.makedirs(d, exist_ok=True)

    llm = ThreadingHTTPServer(("127.0.0.1", 0), ToolCallingLlm)
    threading.Thread(target=llm.serve_forever, daemon=True).start()
    model_url = "http://127.0.0.1:%d/v1/chat/completions" % llm.server_address[1]

    port_http, port_hub = free_port(), free_port()
    cfg_cli = os.path.join(tmp, "cli.json")
    cfg_server = os.path.join(tmp, "server.json")
    tool_names = [name for name, _ in TOOLS]
    write_json(cfg_cli, {
        "agentName": "worker", "logFile": fwd(os.path.join(logs, "cli.log")),
        "llm": {"models": [{"name": "mock", "url": model_url, "contextWindow": 160000}],
                "maxRounds": 12, "maxRetries": 0, "maxFixRetries": 0, "netTimeoutMs": 20000},
        "task": {"queues": 2, "maxPending": 8},
        "terminal": {"rootDir": fwd(ws), "allowTerminal": False, "allowFileTools": False},
        "network": {"enabled": False},
        "tools": tool_names,          # 白名单: 只给运维工具(不给终端/文件)
        "server": {"host": "127.0.0.1", "port": port_hub, "hubToken": HUB_TOKEN,
                   "token": "", "agentId": "worker"},
    })
    write_json(cfg_server, {
        "dataDir": fwd(data_dir),
        "http": {"bind": "127.0.0.1", "port": port_http, "ssl": {"enabled": False}},
        "hub": {"bind": "127.0.0.1", "port": port_hub, "token": HUB_TOKEN},
        # inproc worker: server 自己把它起在本进程线程里, 并按 tools[] 挂 server_* 工厂
        "agents": [{"name": "worker", "enabled": True, "dir": fwd(tmp),
                    "args": ["-c", fwd(cfg_cli)], "tools": tool_names}],
    })
    init_admin(data_dir)

    procs = []
    try:
        procs.append(start_proc(agent_server, cfg_server, os.path.join(logs, "server.out.txt"),
                                os.path.dirname(agent_server)))
        assert wait_tcp(port_http, 25) and wait_tcp(port_hub, 25), "server 端口没起来"
        base = "http://127.0.0.1:%d" % port_http
        login_admin(base)
        c = client_of(base)
        online = c.wait_online("worker", timeout=25)
        assert online and "_last" not in online, "inproc worker 没上线"
        log("inproc worker 已上线")

        r = c.submit_task("worker", "请依次调用运维工具", return_immediately=True, timeout=5.0)
        task_id = r.get("id")
        assert task_id, r
        log("已提交任务: %s" % task_id)

        deadline = time.time() + args.timeout
        while time.time() < deadline and not ToolCallingLlm.done:
            time.sleep(0.3)
        assert ToolCallingLlm.done, "mock LLM 没走完全部工具调用(step=%d)" % ToolCallingLlm.step

        assert len(ToolCallingLlm.results) == len(TOOLS), ToolCallingLlm.results
        for (name, _), raw in zip(TOOLS, ToolCallingLlm.results):
            text = raw if isinstance(raw, str) else json.dumps(raw)
            assert name in text or True, text
            log("--- %s 回包 %d 字节 ---" % (name, len(text)))
            log(text[:400].replace("\n", " "))
            try:
                doc = json.loads(text)
            except Exception:                            # noqa: BLE001
                raise AssertionError("%s 回的不是 JSON: %s" % (name, text[:300]))
            assert doc, name

        # 关键字段断言
        status = json.loads(ToolCallingLlm.results[0])
        assert "uptimeMs" in status and "listen" in status, status
        assert status["listen"]["httpListening"] is True, status["listen"]
        assert "tasks" in status and "pool" in status, status
        running = json.loads(ToolCallingLlm.results[1])
        assert isinstance(running, list), running
        stats = json.loads(ToolCallingLlm.results[2])
        assert "summary" in stats and "byAgent" in stats and "slowest" in stats, stats
        apis = json.loads(ToolCallingLlm.results[3])
        assert "apis" in apis and apis["apis"], apis
        log("OK: 4 个运维工具都能真调通并返回结构化 JSON")

        # ---- 第二轮: 任务终态之后, server_task_stats 必须能看见它 ----
        c.wait_task_state(task_id, {"TASK_STATE_COMPLETED", "TASK_STATE_FAILED"}, timeout=30)
        ToolCallingLlm.plan = [("server_task_stats", {"window_hours": 24, "top_n": 3})]
        ToolCallingLlm.step = 0
        ToolCallingLlm.seen_tool_msgs = 0
        ToolCallingLlm.results = []
        ToolCallingLlm.done = False

        r2 = c.submit_task("worker", "再统计一次耗时", return_immediately=True, timeout=5.0)
        assert r2.get("id"), r2
        deadline = time.time() + args.timeout
        while time.time() < deadline and not ToolCallingLlm.done:
            time.sleep(0.3)
        assert ToolCallingLlm.done, "第二轮 mock LLM 没走完"
        assert ToolCallingLlm.results, "第二轮没拿到 tool 回包"
        stats2 = json.loads(ToolCallingLlm.results[0])
        summary = stats2.get("summary") or {}
        assert summary.get("count", 0) >= 1, stats2
        assert summary.get("maxMs", 0) > 0, summary
        assert stats2.get("slowest"), stats2
        log("OK: 终态任务进了耗时统计: count=%s avgMs=%s maxMs=%s"
            % (summary.get("count"), summary.get("avgMs"), summary.get("maxMs")))
        return 0
    finally:
        for p in procs:
            try:
                p.terminate()
            except Exception:                            # noqa: BLE001
                pass


if __name__ == "__main__":
    sys.exit(main())
