#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""手测 env 工具: 起 server + cli + 2 个 link 模式 node, 从后台下发节点清单, 提交一条
任务, 把**模型实际看到的工具回包**打出来 —— env 的正文只在回包里(不进日志), 所以这是
唯一能肉眼确认"可用节点"那几行长什么样的办法。

不进 run_all: 它要人看输出, 不做硬断言。两种跑法:
    python probe_env.py                        # mock 模型: 固定 4 轮回包, 秒级
    REAL=1 python probe_env.py                 # 真模型(读 exe 同目录 test_llm.json):
                                               #   让它自己决定何时调 env / remote_ssh
    LATE_NODES=1 python probe_env.py           # 节点清单在任务开始**之后**才下发 ——
                                               #   用来看 [连接中] / [离线: …] 这些状态列
                                               #   (否则任务开始时节点已连好, 只能看到 [已连接])
"""
import glob
import os
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.abspath(".")
sys.path.insert(0, HERE)
from test_remote_ssh_nodes import (JZ_MOCK_DUMP, HUB_TOKEN, MockLlm, client_of, free_port, fwd, init_admin,
                                   kill_all, login_admin, register_cli, set_cli_token,
                                   start_mock_llm, start_proc, wait_tcp, write_json)

exe_dir = "../../../build/binary/bin/Debug"
real_url, real_tok, real_model = "", "", ""
if os.environ.get("REAL") == "1":
    import json as _json
    _p = os.path.join(exe_dir, "test_llm.json")
    if os.path.isfile(_p):
        _j = _json.load(open(_p, encoding="utf-8")).get("llm", {})
        real_url, real_tok = _j.get("url", ""), _j.get("token", "")
        real_model = _j.get("name", "") or "real"
agent_cli = os.path.abspath(exe_dir + "/agent_cli.exe")
agent_node = os.path.abspath(exe_dir + "/agent_node.exe")
agent_server = os.path.abspath(exe_dir + "/agent_cli_server.exe")

tmp = tempfile.mkdtemp(prefix="envdump_")
ws_a = os.path.join(tmp, "nodeA")
ws_b = os.path.join(tmp, "nodeB")
ws_cli = os.path.join(tmp, "cli")
logs = os.path.join(tmp, "logs")
for d in (ws_a, ws_b, ws_cli, logs):
    os.makedirs(d, exist_ok=True)

secret = "JZ-ENVPROBE"
open(os.path.join(ws_a, "secret.txt"), "w", newline="\n").write(secret + "\n")
port_a, port_b, port_hub, port_http, port_cli_http = (free_port() for _ in range(5))
tok_a, tok_b = "tok-a", "tok-b"
USE_REAL = os.environ.get("REAL") == "1"
srv, url = start_mock_llm(secret)
from test_remote_ssh_nodes import MockLlm as _M
MockLlm.rounds = [("text", "done")]     # 真模型: 轮数由模型自己决定
seen = []
_orig = MockLlm.do_POST


def _do_POST(self):
    _orig(self)
    seen.append(JZ_MOCK_DUMP["text"])


MockLlm.do_POST = _do_POST  # 记录每轮 tool 结果, 供最后打印

# ⚠ 真模型跑时**不能**用 MockLlm: 它的 do_POST 只会按固定 rounds 回包, 模型想多调一轮就卡住。
#   REAL=1 时换成"把请求交给真模型"的 handler(与 test_remote_ssh_nodes --real-llm 同思路)。
if USE_REAL:
    import urllib.request as _u

    class RealLlm(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def do_POST(self):                                    # noqa: N802
            raw = self.rfile.read(int(self.headers.get("Content-Length") or 0))
            body = json.loads(raw.decode("utf-8"))
            payload = {"model": real_model, "messages": body.get("messages") or [],
                       "tools": body.get("tools") or [], "stream": True}
            req = _u.Request(real_url, data=json.dumps(payload).encode("utf-8"),
                             headers={"Content-Type": "application/json",
                                      "Authorization": "Bearer " + real_tok})
            with _u.urlopen(req, timeout=120) as resp:
                data = resp.read()
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    srv2 = ThreadingHTTPServer(("127.0.0.1", 0), RealLlm)
    threading.Thread(target=srv2.serve_forever, daemon=True).start()
    url = "http://127.0.0.1:%d/v1/chat/completions" % srv2.server_address[1]
MockLlm.expects = [None, None, None, None]
JZ_MOCK_DUMP["on"] = True

procs = []
try:
    for path, name, port, tok, w in ((os.path.join(tmp, "nA.json"), "nodeA", port_a, tok_a, ws_a),
                                     (os.path.join(tmp, "nB.json"), "nodeB", port_b, tok_b, ws_b)):
        write_json(path, {"nodeName": name, "mode": "link", "host": "127.0.0.1", "port": port,
                          "token": tok, "rootDir": fwd(w), "allowTerminal": True,
                          "maxConcurrent": 1, "recycleSec": 0,
                          "logFile": fwd(os.path.join(logs, name + ".log"))})

    for path, name, port in ((os.path.join(tmp, "nA.json"), "nodeA", port_a),
                             (os.path.join(tmp, "nB.json"), "nodeB", port_b)):
        procs.append(start_proc(agent_node, path, os.path.join(logs, name + ".out.txt"),
                                os.path.dirname(agent_node)))
    wait_tcp(port_a, 20)
    wait_tcp(port_b, 20)

    data_dir = os.path.join(tmp, "data")
    write_json(os.path.join(tmp, "server.json"), {
        "dataDir": fwd(data_dir), "logFile": fwd(os.path.join(logs, "server.log")),
        "http": {"bind": "127.0.0.1", "port": port_http, "ssl": {"enabled": False}},
        "hub": {"bind": "127.0.0.1", "port": port_hub, "token": HUB_TOKEN}, "agents": []})
    init_admin(data_dir)
    procs.append(start_proc(agent_server, os.path.join(tmp, "server.json"),
                            os.path.join(logs, "server.out.txt"), os.path.dirname(agent_server)))
    wait_tcp(port_http, 20)
    wait_tcp(port_hub, 20)

    base = "http://127.0.0.1:%d" % port_http
    login_admin(base)
    # ⚠ rootDir 故意留空: 看 env 是否还能打出节点实际上报的工作目录
    cli_path = os.path.join(tmp, "cli.json")
    write_json(cli_path, {
        "agentName": "agent_cli", "logFile": fwd(os.path.join(logs, "cli.log")),
        "llm": {"models": [{"name": real_model, "url": (real_url or url), "token": real_tok, "contextWindow": 160000}],
                "maxRounds": 5, "netTimeoutMs": 60000},
        "terminal": {"rootDir": fwd(ws_cli), "allowTerminal": True, "allowFileTools": True},
        "network": {"enabled": False},
        "server": {"host": "127.0.0.1", "port": port_hub, "hubToken": HUB_TOKEN,
                   "token": "", "agentId": "probe"},
        "http": {"bind": "127.0.0.1", "port": port_cli_http, "token": ""}})
    set_cli_token(cli_path, register_cli(base, "probe", "cli"))
    procs.append(start_proc(agent_cli, cli_path,
                            os.path.join(logs, "cli.out.txt"), os.path.dirname(agent_cli)))
    time.sleep(2.0)

    c = client_of(base)
    if not os.environ.get("LATE_NODES"):
        c.admin_cli_nodes("probe", [
            {"name": "nodeA", "host": "127.0.0.1", "port": port_a, "token": tok_a, "rootDir": ""},
            {"name": "nodeB", "host": "127.0.0.1", "port": port_b, "token": tok_b, "rootDir": ""},
        ])
        time.sleep(2.0)
    # ⚠ env 正文只在**工具回包**里, 日志看不到: 让 mock 模型第 2 轮调 remote_ssh 跑
    #   `env` 之外的办法 —— 直接把 cli 的 tools 定义打出来不现实, 所以这里改成让模型
    #   先 remote_ssh pwd(验证链路), 再由人肉跑一次真模型看 env。这里只断言任务不炸。
    prompt = ("先调 env(action=read) 看环境说明, 再调 remote_ssh(host=nodeA, command=\"pwd\") "
              "确认节点可用, 最后一句话说结果。")
    try:
        if os.environ.get("LATE_NODES"):
            c.admin_cli_nodes("probe", [
                {"name": "nodeA", "host": "127.0.0.1", "port": port_a, "token": tok_a, "rootDir": ""},
            ])
        r = c.submit_task("probe", prompt, max_verify_rounds=1, max_retries=0, timeout=90)
        print("task state:", (r or {}).get("status", {}).get("state"))
    except Exception as e:                                    # noqa: BLE001
        print("submit failed:", e)
    time.sleep(1.0)
    print("==== 每轮 tool 结果 ====")
    for i, x in enumerate(seen):
        print("SEEN[%d]>>> %s" % (i, x), flush=True)
    for f in sorted(glob.glob(os.path.join(logs, "*"))):
        print("---- " + os.path.basename(f) + " ----")
        t = open(f, encoding="utf-8", errors="replace").read()
        k = t.find("env(read") 
        if k < 0:
            k = t.find("已连接")
        print((">>> " + t[max(0,k-200):k+600]) if k >= 0 else "(no nodes section)")

finally:
    kill_all(procs)
    srv.shutdown()
