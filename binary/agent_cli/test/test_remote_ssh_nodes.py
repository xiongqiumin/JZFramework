#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""端到端测试: server -> cli -> 2 个 link 模式 agent_node, 把 nodeA 的数据拷到 nodeB。

被测链路(docs/agent-hub-design.md §6):
    agent_cli_server(后台「CLI」页: 这台 cli 连哪些 node)
        ▲ nodeConfig 下发 / 任务下发
      agent_cli(managed: 不起 HTTP)
        └─ 远端节点清单由 server 下发(自己的配置文件里**没有** nodes[])
             └─ 模型只看到**一个** remote_ssh 工具, 按 host 路由到 nodeA / nodeB

⚠ 2026-12-11 起: 远端节点的定义真源在 server(agents.json / 管理台), cli 不再读配置里的
  nodes[]; 所以这个用例必须带 --agent-server, 节点经 /api/admin/clis 配置、任务经
  /api/tasks 提交(server 的 /api/* 要登录会话, 脚本自己 init_db + 登录)。

两种跑法:
  1. 默认 **mock 模型**(不联网、秒级、可进快速回归):
     起一个假的 OpenAI 兼容服务, 按顺序回 6 轮 ——
       ① tool_call remote_ssh(host=nodeA, command="cat secret.txt")
       ② tool_call remote_ssh(host=nodeB, command="printf '%s' '<内容>' > answer.txt")
       ③ tool_call remote_ssh(host=nodeB, command="printf 'one\\n' > bg.txt; (sleep 1; 追写第二行) &")
       ④ tool_call remote_ssh(host=nodeB, command="sleep 2; cat bg.txt")
        ⑤ tool_call remote_ssh(host=nodeB, command="grep -c zzz bg.txt")   ← 退出码非 0(grep 0 匹配)
        ⑥ 最终回复 "done"
     ③~④ 覆盖"后台就是命令自己的 `&`"; 验证脚本断言 bg.txt 两行都在。
     ⑤ 覆盖"命令层退出码非 0 **不算**工具失败": 回包里要能看到 `exit=1`(不是一句笼统的"失败")。
     它验证的是**本工程的链路**(协议 / 工具 / 验证循环), 不是模型能力。
  2. --real-llm: 用 <agent_cli 同目录>/test_llm.json 的真模型跑同一个任务(慢, 挂 llm 标签)。

断言(全部是"硬"的):
  1. 后台下发节点后, server 的 /api/status 里这台 cli 上报的 node 全部 online;
  2. 任务回包 state == TASK_STATE_COMPLETED;
  3. nodeB 的 answer.txt 与 nodeA 的 secret.txt **逐字符相等**(去首尾空白);
  4. nodeB 的 bg.txt 两行都写全(`&` 后台命令真的跑完);
  5. managed 下 cli 的 http.port 没有被监听(与 standalone 互斥)。

用法:
    python test_remote_ssh_nodes.py --agent-cli <a.exe> --agent-node <n.exe> \
                                    --agent-server <agent_cli_server.exe>
    python test_remote_ssh_nodes.py ... --real-llm
"""
from __future__ import annotations

import argparse
import json
import os
import secrets
import socket
import subprocess
import sys
import tempfile
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sim_client  # noqa: E402  (模拟客户端: server 的 /api/* 全部协程接口)


LLM_JSON = "test_llm.json"

# ⚠ 刻意只给**一句话**: 节点清单与 remote_ssh 的用法都在工具描述里(见 JZRemoteSshTool),
#   所以这里不重复教它怎么用 —— 真模型能不能只凭这句话完成, 正是这个用例要测的。
PROMPT = "把 nodeA 工作区里的 secret.txt 内容原样写到 nodeB 工作区的 answer.txt 里。"

# 控制面传输口令(server 的 hub.token / cli 的 server.hubToken): 只派生加密密钥, 不认身份。
# 同一个测试进程内固定一份, server 与它拉的 cli 必须一致(各用例也 import 这个值)。
HUB_TOKEN = "hub-" + secrets.token_hex(16)


def log(msg: str = "") -> None:
    try:
        print(msg, flush=True)
    except UnicodeEncodeError:
        enc = (sys.stdout.encoding or "utf-8")
        print(msg.encode(enc, "replace").decode(enc, "replace"), flush=True)


def fwd(path: str) -> str:
    return os.path.abspath(path).replace("\\", "/")


def free_port() -> int:
    # Windows 上会有"刚关掉的端口又绑不上"(WinError 10013, 被 Hyper-V/端口排除区间占住),
    # 所以这里绑一次、关掉、再绑一次确认可用, 失败就换一个。
    for _ in range(30):
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
        s.close()
        try:
            t = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            t.bind(("127.0.0.1", port))
            t.close()
            return port
        except OSError:
            continue
    raise RuntimeError("找不到可用端口")


def wait_tcp(port: int, timeout: float) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.5):
                return True
        except OSError:
            time.sleep(0.2)
    return False


# /api/* 现在要登录会话(cookie jz_user / X-JZ-Token / Bearer), 脚本用 --token 或
# 环境变量 JZ_TEST_TOKEN 注入一个真实 token; 空 = 不带(老的无鉴权 server 行为)。
TOKEN = ""


def http_json(url: str, body: dict | None, timeout: float) -> dict:
    """兼容旧签名的薄壳: 真正的 HTTP 实现与全部 /api/* 语义都在 sim_client。

    ⚠ 保留它只为不动既有用例的 import; 新代码请直接用 sim_client.SyncAgentServerClient
      的方法(login/status/submit_task/...), 路径与参数名就不会散落在测试里。
    """
    return sim_client.http_json(url, body, timeout=timeout, token=TOKEN or None)


def client_of(base: str) -> "sim_client.SyncAgentServerClient":
    """取某台 server 的共享模拟客户端(按 base 复用同一实例/同一会话 token)。"""
    return sim_client.sync_client(base, token=TOKEN or None)


def read_llm_config(exe_dir: str) -> dict:
    path = os.path.join(exe_dir, LLM_JSON)
    try:
        with open(path, "rb") as f:
            root = json.loads(f.read().decode("utf-8"))
    except Exception:                                     # noqa: BLE001
        return {"url": "", "name": "", "token": "", "path": path}
    llm = root.get("llm") if isinstance(root.get("llm"), dict) else {}
    return {
        "url": llm.get("url") or root.get("modelUrl", ""),
        "name": llm.get("name") or root.get("modelName", ""),
        "token": llm.get("token") or root.get("modelToken", ""),
        "path": path,
    }


def write_json(path: str, value: dict) -> None:
    with open(path, "w", encoding="utf-8") as f:
        json.dump(value, f, indent=2, ensure_ascii=False)


# ---------------------------------------------------------------------------
# mock 模型: 只回 3 轮(两次 remote_ssh + 一次收尾), 与真实模型"决定用工具"的
# 行为形状一致, 但不含任何随机性 —— 这样这条链路能进快速回归。
# ---------------------------------------------------------------------------
# probe_env.py 用: 打开后把每轮的 tool 结果抄出来(它要打印给**人**看, 不做断言)
JZ_MOCK_DUMP = {"on": False, "text": "", "tools": ""}


class MockLlm(BaseHTTPRequestHandler):
    # 由 main 注入: [(kind, payload), ...]; kind = "tool" / "text"
    rounds: list = []
    # 每轮对"上一条 tool 结果"的期望(任一命中即可; 空 = 不检查)。
    # 这是硬断言: 期望落空就记进 failures, 用例最后一定会失败 —— 不用去读节点日志
    # (日志有缓冲, 进程被杀时尾行可能根本落不了盘)。
    expects: list = []
    failures: list = []
    hits = 0
    lock = threading.Lock()
    protocol_version = "HTTP/1.1"     # 与真实服务一致; 响应带 Content-Length 才能复用连接

    def log_message(self, fmt, *args):                    # 不刷屏
        pass

    def _read_body(self) -> bytes:
        """读请求体。⚠ 客户端(JZNet/mongoose)对较大的 POST 用 **chunked** 发送,
        没有 Content-Length —— 只按 Content-Length 读会读到 0 字节, 于是回包先于请求体,
        mongoose 那边就只看到空 body(Syntax error)。"""
        if "chunked" in (self.headers.get("Transfer-Encoding") or "").lower():
            data = b""
            while True:
                line = self.rfile.readline().strip()
                if not line:
                    break
                size = int(line.split(b";")[0], 16)
                if size == 0:
                    self.rfile.readline()      # 结尾的空行
                    break
                data += self.rfile.read(size)
                self.rfile.read(2)             # 每块后面的 CRLF
            return data
        n = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(n) if n else b""

    def do_GET(self):                                     # noqa: N802
        # 自检用: 客户端先探 /v1/models 的话也能看到请求确实到了这里
        self.send_response(404)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_POST(self):                                    # noqa: N802
        raw = self._read_body()
        if os.environ.get("JZ_MOCK_DEBUG"):
            log("  mock llm: POST %s (%d 字节, hdrs=%s)" % (self.path, len(raw),
                                                          dict(self.headers.items())))
            try:
                req = json.loads(raw.decode("utf-8"))
                tools = [m for m in (req.get("messages") or []) if m.get("role") == "tool"]
                if tools:
                    log("  mock llm: 上一条 tool 结果 = " + (tools[-1].get("content") or "")[:300])
            except Exception:                             # noqa: BLE001
                pass

        # 取会话里最后一条 tool 结果(用于下面"上一轮是否真的做成了"的断言)
        last_tool = ""
        try:
            req = json.loads(raw.decode("utf-8"))
            tools = [m for m in (req.get("messages") or []) if m.get("role") == "tool"]
            if tools:
                last_tool = tools[-1].get("content") or ""
        except Exception:                                 # noqa: BLE001
            pass
        if JZ_MOCK_DUMP["on"]:
            JZ_MOCK_DUMP["text"] = last_tool
            try:
                JZ_MOCK_DUMP["tools"] = json.dumps(
                    [m.get("function", {}).get("name") for m in (req.get("tools") or [])])
            except Exception:                             # noqa: BLE001
                pass

        with MockLlm.lock:
            idx = min(MockLlm.hits, len(MockLlm.rounds) - 1)
            MockLlm.hits += 1
            kind, payload = MockLlm.rounds[idx]
            if idx < len(MockLlm.expects) and MockLlm.expects[idx]:
                if not any(e in last_tool for e in MockLlm.expects[idx]):
                    MockLlm.failures.append(
                        "round %d 期望 tool 结果含 %r, 实际 = %r"
                        % (idx, MockLlm.expects[idx], last_tool[:300]))

        # ⚠ agent_cli 开的是 **流式**(JZAgent::setStreamEnabled(true)): 响应必须是 SSE,
        #   否则 body 在 sigReadyRead 里就被当 SSE 消费掉, 到 onLLMRequest 只剩空包。
        if kind == "tool":
            delta = {
                "role": "assistant",
                "tool_calls": [{
                    "index": 0,
                    "id": "call_%d" % (idx + 1),
                    "type": "function",
                    "function": {"name": "remote_ssh",
                                 "arguments": json.dumps(payload, ensure_ascii=False)},
                }],
            }
            finish = "tool_calls"
        else:
            delta = {"content": payload}
            finish = "stop"

        chunk = {
            "id": "mock-%d" % idx,
            "object": "chat.completion.chunk",
            "created": 0,
            "model": "mock",
            "choices": [{"index": 0, "delta": delta, "finish_reason": finish}],
            "usage": {"prompt_tokens": 10, "completion_tokens": 10, "total_tokens": 20},
        }
        body = ("data: " + json.dumps(chunk, ensure_ascii=False) + "\n\n"
                + "data: [DONE]\n\n").encode("utf-8")

        try:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            self.wfile.flush()
            if os.environ.get("JZ_MOCK_DEBUG"):
                log("  mock llm: 已回 %d 字节 (round=%d kind=%s)" % (len(body), idx, kind))
        except Exception as e:                            # noqa: BLE001
            log("  mock llm: 回包失败 %r" % (e,))


def start_mock_llm(secret: str) -> tuple[ThreadingHTTPServer, str]:
    # nodeB 上用 printf 精确写入(不带换行), 内容就是 nodeA 那份 secret
    # 第 3~4 轮覆盖"后台就是命令自己的 `&`"(remote_ssh 没有 background/query/cancel 了):
    #   先写一行, 再用子 shell 后台追写第二行, 然后 cat 文件确认两行都在。
    #   ⚠ `&` 立刻返回, 所以第 4 轮要 sleep 一下再 cat。
    MockLlm.rounds = [
        ("tool", {"host": "nodeA", "command": "cat secret.txt"}),
        ("tool", {"host": "nodeB", "command": "printf '%%s' '%s' > answer.txt" % secret}),
        ("tool", {"host": "nodeB",
                  "command": "printf 'one\\n' > bg.txt; (sleep 1; printf 'two\\n' >> bg.txt) &"}),
        ("tool", {"host": "nodeB", "command": "sleep 2; cat bg.txt"}),
        # 第 5 轮: 一条**退出码非 0**的命令(grep 0 匹配 -> exit 1)。
        # 它必须仍然算"工具调用成功"(回包首行 exit=1), 而不是笼统的"失败"。
        ("tool", {"host": "nodeB", "command": "grep -c zzz bg.txt"}),
        ("text", "done: secret 已搬运; 后台任务写入两行"),
    ]
    # 每轮发出去之前, 检查"上一轮的工具调用真的做成了"(见 MockLlm.expects)
    MockLlm.expects = [
        None, None, None,
        ["exit=0"],        # 上一轮 `&`: 启动即返回(已无 background 参数, 回包就是 exit=0)
        ["two"],          # 上一轮 cat bg.txt: 必须看到后台写的第二行
        ["退出码 1"],       # 上一轮 grep: 退出码非 0 也要**照实回**(不是笼统的"失败"),
                            # 且不把工具判成失败(首行仍 exit=0)
    ]
    MockLlm.failures = []
    MockLlm.hits = 0
    # 直接让系统分配端口(port=0)再读回来 —— 避免"先探测再绑定"那一下的竞态/端口排除
    server = ThreadingHTTPServer(("127.0.0.1", 0), MockLlm)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, "http://127.0.0.1:%d/v1/chat/completions" % server.server_address[1]


def start_proc(exe: str, cfg: str, log_path: str, cwd: str):
    out = open(log_path, "wb")
    return subprocess.Popen([exe, "-c", cfg], cwd=cwd, stdout=out, stderr=subprocess.STDOUT)


def wait_http_info(port: int, timeout: float) -> bool:
    """等 cli 的 standalone /info 起来(⚠ /info 与 /task、/reset 同属旧 cli 本地入口,
    现在独立 exe 只走 managed; 保留此处供老旧用例/调试走动)。"""
    c = client_of("http://127.0.0.1:%d" % port)
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            c.request("GET", "/info", timeout=2.0)
            return True
        except Exception:                                 # noqa: BLE001
            time.sleep(0.4)
    return False


def wait_nodes_online(cli_port: int, timeout: float) -> dict:
    c = client_of("http://127.0.0.1:%d" % cli_port)
    deadline = time.time() + timeout
    info = {}
    while time.time() < deadline:
        try:
            info = c.request("GET", "/info", timeout=2.0)
            nodes = info.get("nodes") or []
            if nodes and all(n.get("online") for n in nodes):
                return info
        except Exception:                                 # noqa: BLE001
            pass
        time.sleep(0.3)
    return info


# ---------------------------------------------------------------------------
# managed 链路(server -> cli -> node)公共步骤
#   远端节点的定义真源在 **server**(后台「CLI」页 / data/agents.json): cli 配置文件里
#   不再有 nodes[], 所以"配节点"必须经 server 管理 API; managed cli 不起 HTTP,
#   任务也只能从 server 的 /api/tasks 提交。
# ---------------------------------------------------------------------------
INIT_DB = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "server", "tools", "init_db.py")
ADMIN_NAME = "admin"
ADMIN_PASSWORD = "jz-test-pass-123"


def init_admin(data_dir: str) -> None:
    """建一个管理员账号(server 的 /api/* 要登录会话; 客户端拿不到免鉴权入口)。"""
    os.makedirs(data_dir, exist_ok=True)
    subprocess.check_call([sys.executable, os.path.abspath(INIT_DB), "--data", data_dir,
                           "--name", ADMIN_NAME, "--password", ADMIN_PASSWORD],
                          stdout=subprocess.DEVNULL)


def login_admin(base: str) -> str:
    global TOKEN
    c = client_of(base)
    j = c.login(ADMIN_NAME, ADMIN_PASSWORD)
    TOKEN = j.get("token") or ""
    c.token = TOKEN
    return TOKEN


def register_cli(base: str, agent_id: str, name: str = "") -> str:
    """在管理台注册一台 cli, 返回它**自己**的接入 token。

    传输层只有一份 HUB_TOKEN(两端一致才加密); 这台 cli 自己的 token 随 hello 上报,
    server 按 agentId 查注册表核对 —— 不在表里/停用/对不上都上不了线。
    token 由调用方给(管理台页面同样是页面随机生成), server 不再自己摇。
    """
    token = secrets.token_hex(32)        # 与页面「随机」同形状: 32 字节 -> 64 位十六进制
    j = client_of(base).admin_cli_register(agent_id, name, token)
    if (j.get("token") or "") != token:
        raise RuntimeError("注册 cli 失败: " + json.dumps(j, ensure_ascii=False))
    return token


def set_cli_token(cfg_path: str, token: str) -> None:
    """把注册时发的 token 写进 cli 配置(每台一份; 必须在起 cli 之前对上)。"""
    with open(cfg_path, encoding="utf-8") as f:
        cfg = json.load(f)
    cfg.setdefault("server", {})["token"] = token
    write_json(cfg_path, cfg)


def set_cli_nodes(base: str, agent_id: str, nodes: list) -> dict:
    """后台配置一台 cli 要连的远端节点(在线即时下发; 空数组 = 纯本地执行)。"""
    return client_of(base).admin_cli_nodes(agent_id, nodes)


def wait_server_agent(base: str, agent_id: str, timeout: float) -> dict:
    """等某台 cli 上线(且它已上报节点清单) —— 轮询逻辑在 sim_client.wait_online 里。"""
    a = client_of(base).wait_online(agent_id, timeout=timeout)
    return {} if (not a or "_last" in a) else a


def wait_server_nodes_online(base: str, agent_id: str, timeout: float) -> dict:
    """等 server 看到这台 cli 上线, 且它上报的 node 全部 online。"""
    a = client_of(base).wait_online(agent_id, timeout=timeout, require_nodes=True)
    return {} if (not a or "_last" in a) else a


def task_state(resp: dict) -> str:
    return sim_client.task_state(resp)


def task_artifact_text(resp: dict, artifact_id: str) -> str:
    return sim_client.artifact_text(resp, artifact_id)


def submit_server_task(base: str, agent_id: str, prompt: str, timeout: float) -> dict:
    """与 POST /task 等价: A2A SendMessage(默认阻塞到终态)。"""
    return client_of(base).submit_task(agent_id, prompt, timeout=timeout)


def kill_all(procs) -> None:
    for p in procs:
        if p is None or p.poll() is not None:
            continue
        try:
            p.terminate()
            p.wait(timeout=5)
        except Exception:                                 # noqa: BLE001
            try:
                p.kill()
            except Exception:                             # noqa: BLE001
                pass


def main(argv=None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--agent-cli", default="")
    ap.add_argument("--agent-node", default="")
    ap.add_argument("--agent-server", default="",
                    help="agent_cli_server（必须：远端节点现在由 server 下发，任务也从 server 提交）")
    ap.add_argument("--python", default=sys.executable)
    ap.add_argument("--task-timeout", type=float, default=300.0)
    ap.add_argument("--tmp", default="")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--real-llm", action="store_true",
                    help="用 <agent_cli 同目录>/test_llm.json 的真模型(默认用内置 mock)")
    ap.add_argument("--model-url", default="")
    ap.add_argument("--model-name", default="")
    ap.add_argument("--model-token", default="")
    args = ap.parse_args(argv)

    agent_cli = os.path.abspath(args.agent_cli)
    agent_node = os.path.abspath(args.agent_node)
    if not args.agent_server:
        raise SystemExit("缺少 --agent-server: 远端节点由 server 下发, 任务也要经 server 提交")
    agent_server = os.path.abspath(args.agent_server)
    for path, name in ((agent_cli, "agent_cli"), (agent_node, "agent_node"),
                       (agent_server, "agent_cli_server")):
        if not os.path.isfile(path):
            raise SystemExit("没有 %s: %s" % (name, path))

    llm = read_llm_config(os.path.dirname(agent_cli))
    mock_server = None
    if args.real_llm:
        model_url = args.model_url or llm["url"]
        model_name = args.model_name or llm["name"]
        model_token = args.model_token or llm["token"]
        if not model_url or not model_name:
            log("SKIP: --real-llm 但没配模型(%s)" % fwd(llm["path"]))
            return 77
    else:
        model_url, model_name, model_token = "", "mock", ""

    tmp = os.path.abspath(args.tmp) if args.tmp else tempfile.mkdtemp(prefix="jz_remote_ssh_")
    ws_a = os.path.join(tmp, "nodeA")
    ws_b = os.path.join(tmp, "nodeB")
    ws_cli = os.path.join(tmp, "cli")
    logs = os.path.join(tmp, "logs")
    for d in (ws_a, ws_b, ws_cli, logs):
        os.makedirs(d, exist_ok=True)

    secret = "JZ-" + uuid.uuid4().hex[:16].upper()
    with open(os.path.join(ws_a, "secret.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write(secret + "\n")

    if not args.real_llm:
        mock_server, model_url = start_mock_llm(secret)

    port_a, port_b = free_port(), free_port()
    port_http, port_hub = free_port(), free_port()
    port_cli_http = free_port()      # managed 下这个端口**不该**被监听
    token_a, token_b = "tok-" + uuid.uuid4().hex[:8], "tok-" + uuid.uuid4().hex[:8]
    agent_id = "a1"
    data_dir = os.path.join(tmp, "data")

    cfg_a = os.path.join(tmp, "nodeA.json")
    cfg_b = os.path.join(tmp, "nodeB.json")
    write_json(cfg_a, {
        "nodeName": "nodeA", "mode": "link", "host": "127.0.0.1", "port": port_a,
        "token": token_a, "rootDir": fwd(ws_a), "allowTerminal": True, "maxConcurrent": 1,
        "recycleSec": 0, "logFile": fwd(os.path.join(logs, "nodeA.log")),
    })
    write_json(cfg_b, {
        "nodeName": "nodeB", "mode": "link", "host": "127.0.0.1", "port": port_b,
        "token": token_b, "rootDir": fwd(ws_b), "allowTerminal": True, "maxConcurrent": 1,
        "recycleSec": 0, "logFile": fwd(os.path.join(logs, "nodeB.log")),
    })

    # 验证命令: 只读 nodeB 的 answer.txt, 参考值直接读 nodeA 的原始文件(本机路径, 只做判定)
    verify_py = os.path.join(tmp, "verify_copy.py")
    with open(verify_py, "w", encoding="utf-8") as f:
        f.write(
            "import os, sys\n"
            "a = open(sys.argv[1], 'rb').read().decode('utf-8', 'replace').strip()\n"
            "b = open(sys.argv[2], 'rb').read().decode('utf-8', 'replace').strip()\n"
            "if a != b:\n"
            "    print('MISMATCH: nodeA=%r nodeB=%r' % (a, b))\n"
            "    sys.exit(1)\n"
            # 后台任务: `&` 起的那条要真的跑完(两行都在)
            "p = sys.argv[3]\n"
            "if not os.path.isfile(p):\n"
            "    print('MISSING: 后台命令没有产出 %s' % p)\n"
            "    sys.exit(1)\n"
            "c = open(p, 'rb').read().decode('utf-8', 'replace')\n"
            "if c != 'one\\ntwo\\n':\n"
            "    print('BAD-BG: 期望后台写入两行, 实际 %r' % c)\n"
            "    sys.exit(1)\n"
            "print('OK: ' + b + ' / bg stopped')\n"
        )
    verify_cmd = '"%s" "%s" "%s" "%s" "%s"' % (fwd(args.python), fwd(verify_py),
                                              fwd(os.path.join(ws_a, "secret.txt")),
                                              fwd(os.path.join(ws_b, "answer.txt")),
                                              fwd(os.path.join(ws_b, "bg.txt")))

    # cli: managed —— **刻意不写 nodes[]**(定义真源在 server, 后面经 /api/admin/clis 配);
    # 也刻意保留 http 段, 用来断言 managed 下它不会被监听。
    cfg_cli = os.path.join(tmp, "cli.json")
    write_json(cfg_cli, {
        "agentName": "agent_cli",
        "logFile": fwd(os.path.join(logs, "agent_cli.log")),
        "llm": {
            "models": [{"name": model_name, "url": model_url, "token": model_token,
                        "contextWindow": 160000}],
            "maxRounds": 40, "netTimeoutMs": 300000,
        },
        "terminal": {
            "rootDir": fwd(ws_cli),
            "allowTerminal": True, "allowFileTools": True,
            "allowPackageManager": False, "allowNetwork": False, "unrestricted": False,
        },
        "network": {"enabled": False},
        # hubToken = 传输口令(两端一致); token 留空: 起 cli 之前用注册回来的那台独立 token 补上
        "server": {"host": "127.0.0.1", "port": port_hub, "hubToken": HUB_TOKEN,
                   "token": "", "agentId": agent_id},
        "http": {"bind": "127.0.0.1", "port": port_cli_http, "token": ""},
    })

    cfg_server = os.path.join(tmp, "server.json")
    write_json(cfg_server, {
        "dataDir": fwd(data_dir),
        "logFile": fwd(os.path.join(logs, "server.log")),
        # 本机回归不备证书: 显式关掉 TLS(仅测试)
        "http": {"bind": "127.0.0.1", "port": port_http, "ssl": {"enabled": False}},
        "hub": {"bind": "127.0.0.1", "port": port_hub, "token": HUB_TOKEN},
        "agents": [],
    })
    # server 的 /api/* 要登录会话: 先初始化管理员(客户端拿不到免鉴权入口)
    init_admin(data_dir)

    log("=" * 78)
    log("server -> cli -> node 端到端(remote_ssh 跨节点搬数据)  模型=%s" %
        ("mock" if not args.real_llm else model_name))
    log("  agent_cli  : " + fwd(agent_cli))
    log("  agent_node : " + fwd(agent_node))
    log("  server     : http=127.0.0.1:%d  hub=127.0.0.1:%d" % (port_http, port_hub))
    log("  nodeA      : 127.0.0.1:%d  ws=%s" % (port_a, fwd(ws_a)))
    log("  nodeB      : 127.0.0.1:%d  ws=%s" % (port_b, fwd(ws_b)))
    log("  cli(ws)    : http.port=%d(不该被监听)  ws=%s" % (port_cli_http, fwd(ws_cli)))
    log("  临时目录   : " + fwd(tmp))
    log("=" * 78)

    base = "http://127.0.0.1:%d" % port_http
    procs = []
    try:
        node_a = start_proc(agent_node, cfg_a, os.path.join(logs, "nodeA.out.txt"), os.path.dirname(agent_node))
        procs.append(node_a)
        node_b = start_proc(agent_node, cfg_b, os.path.join(logs, "nodeB.out.txt"), os.path.dirname(agent_node))
        procs.append(node_b)

        if not wait_tcp(port_a, 20) or not wait_tcp(port_b, 20):
            log("FAIL: 节点没起来(看 logs/node*.out.txt)")
            return 1
        log("两台 node 已监听")

        server = start_proc(agent_server, cfg_server, os.path.join(logs, "server.out.txt"),
                            os.path.dirname(agent_server))
        procs.append(server)
        if not wait_tcp(port_http, 20) or not wait_tcp(port_hub, 20):
            log("FAIL: server 没起来(看 logs/server.out.txt)")
            return 1
        login_admin(base)
        if not TOKEN:
            log("FAIL: 管理员登录失败(init_db / 账号密码)")
            return 1
        log("server 已起来并登录: " + base)

        # 新模型: server 不再自动记录 cli —— 先注册这台 cli, 把它的独立 token 写进配置
        set_cli_token(cfg_cli, register_cli(base, agent_id, "cli-a"))
        log("已注册 cli: " + agent_id)

        cli = start_proc(agent_cli, cfg_cli, os.path.join(logs, "cli.out.txt"), os.path.dirname(agent_cli))
        procs.append(cli)

        # 先等 cli 上线(此时它还没节点), 再从后台下发节点清单 —— 这就是被测链路本身
        if not wait_server_agent(base, agent_id, 25):
            log("FAIL: cli 没在 server 上线(token / hub 端口 / hello 失败)")
            return 1
        set_cli_nodes(base, agent_id, [
            {"name": "nodeA", "host": "127.0.0.1", "port": port_a, "token": token_a,
             "rootDir": fwd(ws_a)},
            {"name": "nodeB", "host": "127.0.0.1", "port": port_b, "token": token_b,
             "rootDir": fwd(ws_b)},
        ])

        info = wait_server_nodes_online(base, agent_id, 20)
        nodes = info.get("nodes") or []
        if not nodes or not all(n.get("online") for n in nodes):
            log("FAIL: 节点没上线(后台下发 / token / 端口): "
                + json.dumps(nodes, ensure_ascii=False))
            return 1
        log("两台 node 已上线: " + ", ".join("%s(%s)" % (n["name"], n.get("shell", "")) for n in nodes))

        started = time.time()
        try:
            resp = submit_server_task(base, agent_id, PROMPT, args.task_timeout)
        except Exception as e:                            # noqa: BLE001
            log("FAIL: /api/tasks 请求失败: %r" % (e,))
            return 1

        cost = time.time() - started
        st = (resp or {}).get("status") or {}
        log("任务回包(%.1fs): state=%s rounds=%s" %
            (cost, task_state(resp), ((resp or {}).get("metadata") or {}).get("rounds")))
        log("  reply      : " + task_artifact_text(resp, "reply")[:300])
        log("  verify_out : " + task_artifact_text(resp, "verify")[:300])
        status_msg = "".join(p.get("text", "") for p in ((st.get("message") or {}).get("parts") or []))
        if status_msg:
            log("  status msg : " + status_msg[:300])

        answer_path = os.path.join(ws_b, "answer.txt")
        if not os.path.isfile(answer_path):
            log("FAIL: nodeB 没有生成 answer.txt")
            return 1
        got = open(answer_path, "rb").read().decode("utf-8", "replace").strip()
        if got != secret:
            log("FAIL: 内容不一致 nodeB=%r 期望=%r" % (got, secret))
            return 1
        if task_state(resp) != "TASK_STATE_COMPLETED":
            log("FAIL: 内容搬对了, 但 Task 不是 COMPLETED")
            return 1

        # ---- 后台 & / 取消: 两条硬证据 ----
        #  ① 每轮的 tool 结果都对(mock 侧断言, 见 MockLlm.expects);
        #  ② 等过后台命令自己的 sleep 再读文件: 第二行不能出现, 否则说明 cancel 没杀掉进程。
        if MockLlm.failures:
            log("FAIL: 后台/查询/取消的工具结果不对:")
            for f in MockLlm.failures:
                log("  - " + f)
            return 1

        time.sleep(2.0)     # 后台那条 (sleep 1) 来得及写完
        bg_path = os.path.join(ws_b, "bg.txt")
        bg = open(bg_path, "rb").read().decode("utf-8", "replace") if os.path.isfile(bg_path) else ""
        if bg != "one\ntwo\n":
            log("FAIL: 后台命令没写完两行(期望 'one\\ntwo\\n', 实际 %r)" % bg)
            return 1

        # managed 与 standalone 互斥: cli 的 http.port 不该被监听
        try:
            with socket.create_connection(("127.0.0.1", port_cli_http), timeout=0.5):
                log("FAIL: managed 模式下 cli 仍然监听了 http.port=%d(应互斥)" % port_cli_http)
                return 1
        except OSError:
            pass

        log("PASS: nodeA 的 secret 已原样出现在 nodeB(answer.txt); `&` 后台写入两行已确认")
        return 0
    finally:
        kill_all(procs)
        if mock_server is not None:
            mock_server.shutdown()
        if args.keep:
            log("保留临时目录: " + fwd(tmp))
        else:
            import shutil
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
