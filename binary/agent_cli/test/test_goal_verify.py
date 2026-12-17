#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Goal 复用 cli verify(LLM sub-agent) 的端到端测试。

链路: POST /api/tasks {verifyMode:"llm", maxVerifyRounds:N} -> server(控制面) -> cli
      -> 主 agent 跑一轮 -> JZVerifySubAgent(非流式 judge) 验收
         -> passed=false: 把 reason/advice 喂回主 agent 继续下一轮
         -> passed=true : 终态 COMPLETED
         -> 达到 maxVerifyRounds 仍未通过: 终态 FAILED(错误含"最大迭代次数")

mock 模型: 流式请求 = 主 agent; 非流式请求 = judge。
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
    HUB_TOKEN, free_port, fwd, http_json, init_admin, kill_all, log, login_admin, register_cli,
    set_cli_token, start_proc, wait_tcp, write_json,
)
from test_task_event_refresh import load_ctx, wait_online, wait_status  # noqa: E402
from test_server_tasks import artifact_text, state  # noqa: E402


class GoalLlm(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    main_calls = 0
    judge_calls = 0
    fail_task = ""          # 回显到主 agent 的 prompt 里含它时, judge 恒 passed=false
    judge_inputs = []       # 每次 judge 请求的 user 文本(evidence)
    judge_systems = []      # 每次 judge 请求的 system prompt
    tool_called = False     # GOAL-TOOL 用例: judge 是否已发出过工具调用
    tool_saw_result = False
    lock = threading.Lock()

    def log_message(self, fmt, *args):
        pass

    def _read_body(self) -> bytes:
        if "chunked" in (self.headers.get("Transfer-Encoding") or "").lower():
            data = b""
            while True:
                line = self.rfile.readline().strip()
                if not line:
                    break
                size = int(line.split(b";")[0], 16)
                if size == 0:
                    self.rfile.readline()
                    break
                data += self.rfile.read(size)
                self.rfile.read(2)
            return data
        n = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(n) if n else b""

    def _send_json_message(self, message: dict, finish: str = "stop") -> None:
        obj = {
            "id": "mock", "object": "chat.completion", "created": 0, "model": "mock",
            "choices": [{"index": 0, "message": message, "finish_reason": finish}],
            "usage": {"prompt_tokens": 10, "completion_tokens": 10, "total_tokens": 20},
        }
        data = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)
        self.wfile.flush()

    def _send_json_reply(self, content: str) -> None:
        self._send_json_message({"role": "assistant", "content": content})

    def do_GET(self):  # noqa: N802
        self.send_response(404)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_POST(self):  # noqa: N802
        raw = self._read_body().decode("utf-8", "replace")
        is_stream = '"stream": true' in raw or '"stream":true' in raw
        if not is_stream:
            use_tool = "GOAL-TOOL" in raw
            sys_txt = usr_txt = ""
            try:
                req = json.loads(raw)
                for m in req.get("messages") or []:
                    if m.get("role") == "system":
                        sys_txt += str(m.get("content") or "")
                    elif m.get("role") == "user":
                        usr_txt += str(m.get("content") or "")
            except Exception:  # noqa: BLE001
                pass
            with GoalLlm.lock:
                GoalLlm.judge_calls += 1
                n = GoalLlm.judge_calls
                GoalLlm.judge_systems.append(sys_txt)
                GoalLlm.judge_inputs.append(usr_txt)
                force_fail = bool(GoalLlm.fail_task) and GoalLlm.fail_task in raw
                need_tool = use_tool and not GoalLlm.tool_called
                if need_tool:
                    GoalLlm.tool_called = True
                elif use_tool and "GOAL-TOOL-EVIDENCE" in raw:
                    GoalLlm.tool_saw_result = True
            # GOAL-TOOL: 评审先调用 read_file 读工作区文件, 再给出最终结论
            if need_tool:
                self._send_json_message({
                    "role": "assistant", "content": "",
                    "tool_calls": [{
                        "id": "verify_read_1", "type": "function",
                        "function": {"name": "read_file",
                                     "arguments": json.dumps({"path": "goal_probe.txt"})},
                    }],
                }, "tool_calls")
                return
            if use_tool:
                self._send_json_reply(json.dumps({
                    "passed": True, "reason": "已读工作区文件核验", "advice": "",
                }, ensure_ascii=False))
                return
            # judge(JZVerifySubAgent, 非流式): 第一轮未通过, 第二轮通过
            if force_fail or n == 1:
                self._send_json_reply(json.dumps({
                    "passed": False, "reason": "目标尚未达成",
                    "advice": "请继续补充结果并自检",
                }, ensure_ascii=False))
            else:
                self._send_json_reply(json.dumps({
                    "passed": True, "reason": "目标已达成", "advice": "",
                }, ensure_ascii=False))
            return

        with GoalLlm.lock:
            GoalLlm.main_calls += 1
            n = GoalLlm.main_calls
        content = "主 agent 第 %d 轮输出：已完成阶段性工作" % n
        chunk = {
            "id": "mock", "object": "chat.completion.chunk", "created": 0, "model": "mock",
            "choices": [{"index": 0, "delta": {"content": content}, "finish_reason": None}],
            "usage": {"prompt_tokens": 5, "completion_tokens": 5, "total_tokens": 10},
        }
        final = {
            "id": "mock", "object": "chat.completion.chunk", "created": 0, "model": "mock",
            "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
        }
        head = ("data: " + json.dumps(chunk, ensure_ascii=False) + "\n\n").encode("utf-8")
        tail = ("data: " + json.dumps(final) + "\n\n" + "data: [DONE]\n\n").encode("utf-8")

        def write_chunk(data: bytes) -> None:
            self.wfile.write(("%x\r\n" % len(data)).encode("ascii") + data + b"\r\n")
            self.wfile.flush()

        try:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            write_chunk(head)
            write_chunk(tail)
            self.wfile.write(b"0\r\n\r\n")
            self.wfile.flush()
        except OSError:
            pass


def main(argv=None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--agent-cli", required=True)
    ap.add_argument("--agent-server", required=True)
    args = ap.parse_args(argv)
    agent_cli = os.path.abspath(args.agent_cli)
    agent_server = os.path.abspath(args.agent_server)

    tmp = tempfile.mkdtemp(prefix="jz_goal_verify_")
    ws, logs = os.path.join(tmp, "ws"), os.path.join(tmp, "logs")
    data_dir = os.path.join(tmp, "data")
    for d in (ws, logs, data_dir):
        os.makedirs(d, exist_ok=True)

    llm = ThreadingHTTPServer(("127.0.0.1", 0), GoalLlm)
    threading.Thread(target=llm.serve_forever, daemon=True).start()
    model_url = "http://127.0.0.1:%d/v1/chat/completions" % llm.server_address[1]
    port_http, port_hub = free_port(), free_port()

    cfg_cli = os.path.join(tmp, "cli.json")
    cfg_server = os.path.join(tmp, "server.json")
    write_json(cfg_cli, {
        "agentName": "agent_cli", "logFile": fwd(os.path.join(logs, "cli.log")),
        "llm": {"models": [{"name": "mock", "url": model_url, "contextWindow": 160000}],
                "maxRounds": 10, "maxRetries": 0, "maxFixRetries": 0, "netTimeoutMs": 30000},
        "task": {"queues": 1, "maxPending": 4},
        "terminal": {"rootDir": fwd(ws), "allowTerminal": True, "allowFileTools": True},
        "network": {"enabled": False},
        "server": {"host": "127.0.0.1", "port": port_hub, "hubToken": HUB_TOKEN,
                   "token": "", "agentId": "a1"},
    })
    write_json(cfg_server, {
        "dataDir": fwd(data_dir),
        "http": {"bind": "127.0.0.1", "port": port_http, "ssl": {"enabled": False}},
        "hub": {"bind": "127.0.0.1", "port": port_hub, "token": HUB_TOKEN},
        "agents": [],
    })
    init_admin(data_dir)

    procs = []
    try:
        procs.append(start_proc(agent_server, cfg_server, os.path.join(logs, "server.out.txt"),
                                os.path.dirname(agent_server)))
        assert wait_tcp(port_http, 20) and wait_tcp(port_hub, 20)
        base = "http://127.0.0.1:%d" % port_http
        login_admin(base)
        set_cli_token(cfg_cli, register_cli(base, "a1", "goal-verify"))
        procs.append(start_proc(agent_cli, cfg_cli, os.path.join(logs, "cli.out.txt"),
                                os.path.dirname(agent_cli)))
        wait_online(port_http, "a1")

        with open(os.path.join(ws, "goal_probe.txt"), "w", encoding="utf-8") as f:
            f.write("GOAL-TOOL-EVIDENCE")

        # 1) Goal 成功路径: 第一次 judge 未通过 -> 喂回建议 -> 主 agent 第二轮 -> judge 通过
        GoalLlm.main_calls = 0
        GoalLlm.judge_calls = 0
        GoalLlm.judge_inputs = []
        GoalLlm.judge_systems = []
        GoalLlm.tool_called = False
        GoalLlm.tool_saw_result = False
        GoalLlm.fail_task = ""
        goal_prompt = "GOAL-OK 目标：完成一件事并验收通过"
        body = http_json(base + "/api/tasks", {
            "agentId": "a1",
            "message": {"role": "ROLE_USER", "parts": [{"text": goal_prompt}]},
            "verifyMode": "llm",
            "maxVerifyRounds": 4,
            "rootDir": fwd(ws),
            "project": fwd(ws),
            "returnImmediately": True,
            "taskTimeoutMs": 60000,
        }, 10.0)
        tid = body.get("id", "")
        assert tid, body
        done = wait_status(port_http, tid, {"TASK_STATE_COMPLETED", "TASK_STATE_FAILED"}, 20.0)
        assert state(done) == "TASK_STATE_COMPLETED", (
            "Goal 任务未完成: state=%s meta=%s" % (state(done), json.dumps(done.get("metadata"), ensure_ascii=False)))
        assert GoalLlm.judge_calls >= 2, "judge 只被调用 %d 次, 没走 verify 续跑" % GoalLlm.judge_calls
        assert GoalLlm.main_calls >= 2, "主 agent 只被调用 %d 次, 未收到 verifier 反馈续跑" % GoalLlm.main_calls
        meta = done.get("metadata") or {}
        assert meta.get("verifyMode") == "llm", "任务 metadata 应带 verifyMode=llm(控制台据此显示 Goal): %s" % meta.get("verifyMode")
        assert int(meta.get("rounds") or 0) == 1, "verify_rounds 应为 1: %s" % meta.get("rounds")
        reply_evs = [e for e in (meta.get("events") or []) if e.get("type") == "verify"]
        assert len(reply_evs) >= 2, "缺少 verify 事件: %s" % [e.get("type") for e in (meta.get("events") or [])]
        assert "主 agent 第 2 轮输出" in artifact_text(done), artifact_text(done)[:300]
        # 评审输入增强: 运行信息(轮次/时间/耗时/工具调用) + 评审拿到与主 agent 相同的工具
        ev_all = "\n".join(GoalLlm.judge_inputs)
        assert len(GoalLlm.judge_inputs) >= 2, GoalLlm.judge_inputs
        assert "【运行信息】" in ev_all, ev_all[:400]
        assert "轮次: 第 1/4 轮" in GoalLlm.judge_inputs[0], GoalLlm.judge_inputs[0][:300]
        assert "轮次: 第 2/4 轮" in GoalLlm.judge_inputs[1], GoalLlm.judge_inputs[1][:300]
        for key in ("任务开始:", "本轮开始:", "本轮耗时:", "任务累计耗时:", "本轮回复时间:"):
            assert key in GoalLlm.judge_inputs[0], (key, GoalLlm.judge_inputs[0][:500])
        assert "本轮工具调用: 0 次（本轮未调用任何工具）" in GoalLlm.judge_inputs[0], (
            GoalLlm.judge_inputs[0][:800])
        assert "【上一次验证输出(若有)】" in GoalLlm.judge_inputs[1], GoalLlm.judge_inputs[1][:800]
        assert any("相同的工具" in s for s in GoalLlm.judge_systems), (
            "评审 system prompt 未进入带工具契约: %s" % (GoalLlm.judge_systems[:1],))
        log("Goal 成功路径通过: main_calls=%d judge_calls=%d rounds=%s" % (
            GoalLlm.main_calls, GoalLlm.judge_calls, meta.get("rounds")))

        # 2) 最大迭代次数上限: maxVerifyRounds=1, judge 恒 false -> 终态失败且提示最大迭代次数
        GoalLlm.main_calls = 0
        GoalLlm.judge_calls = 0
        GoalLlm.judge_inputs = []
        GoalLlm.judge_systems = []
        GoalLlm.fail_task = "MAXFAIL"
        body2 = http_json(base + "/api/tasks", {
            "agentId": "a1",
            "message": {"role": "ROLE_USER", "parts": [{"text": "GOAL-MAXFAIL 永远达不到的目标"}]},
            "verifyMode": "llm",
            "maxVerifyRounds": 1,
            "rootDir": fwd(ws),
            "project": fwd(ws),
            "returnImmediately": True,
            "taskTimeoutMs": 60000,
        }, 10.0)
        tid2 = body2.get("id", "")
        assert tid2, body2
        done2 = wait_status(port_http, tid2, {"TASK_STATE_COMPLETED", "TASK_STATE_FAILED"}, 20.0)
        assert state(done2) == "TASK_STATE_FAILED", "达到最大迭代次数应为失败: %s" % state(done2)
        assert int(done2.get("metadata", {}).get("rounds") or 0) == 1, done2.get("metadata", {}).get("rounds")
        err2 = artifact_text(done2)
        assert "最大迭代次数" in json.dumps(done2, ensure_ascii=False) or "最大迭代次数" in err2, (
            "失败原因应说明达到最大迭代次数: %s" % json.dumps(done2.get("status"), ensure_ascii=False))
        log("最大迭代次数限制通过: judge_calls=%d state=%s" % (
            GoalLlm.judge_calls, state(done2)))

        # 3) 评审 sub-agent 与主 agent 一致的工具/工作区: judge 自己调用 read_file 读工作区文件
        GoalLlm.main_calls = 0
        GoalLlm.judge_calls = 0
        GoalLlm.judge_inputs = []
        GoalLlm.judge_systems = []
        GoalLlm.tool_called = False
        GoalLlm.tool_saw_result = False
        GoalLlm.fail_task = ""
        body3 = http_json(base + "/api/tasks", {
            "agentId": "a1",
            "message": {"role": "ROLE_USER", "parts": [{"text": "GOAL-TOOL 读工作区文件核验"}]},
            "verifyMode": "llm",
            "maxVerifyRounds": 3,
            "rootDir": fwd(ws),
            "project": fwd(ws),
            "returnImmediately": True,
            "taskTimeoutMs": 60000,
        }, 10.0)
        tid3 = body3.get("id", "")
        assert tid3, body3
        done3 = wait_status(port_http, tid3, {"TASK_STATE_COMPLETED", "TASK_STATE_FAILED"}, 20.0)
        assert state(done3) == "TASK_STATE_COMPLETED", (
            "评审用工具的 Goal 任务未完成: %s" % json.dumps(done3.get("metadata"), ensure_ascii=False))
        assert GoalLlm.tool_called, "评审没有调用 read_file 工具"
        assert GoalLlm.tool_saw_result, "评审工具结果没有回给模型(第二次 judge 请求未带文件内容)"
        assert GoalLlm.judge_calls >= 2, GoalLlm.judge_calls
        log("评审工具/工作区对齐通过: judge_calls=%d main_calls=%d" % (
            GoalLlm.judge_calls, GoalLlm.main_calls))
        return 0
    finally:
        kill_all(procs)
        llm.shutdown()


if __name__ == "__main__":
    sys.exit(main())
