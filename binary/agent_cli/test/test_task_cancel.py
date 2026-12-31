#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""任务池取消/reset 回归。

覆盖:
  1. queues=1 时, 在跑任务与排队任务 reset 后都必须回 cancelled;
  2. queues=2 时同样成立, 且取消不能漏掉任一在跑任务 / 排队任务;
  3. 两个并发任务对象的 reply 事件都到 master 的 SSE(2026-11-11 起本地事件统一 queue=0,
     没有常驻 q0/q1 下标), /info.recent 在**运行期间**同时汇总两条;
  4. 远端命令启动后取消, node 进程必须真停, 不能只留下 CANCELED 回包
     (远端节点由 server 下发 ⇒ 这条走 managed: server + /api/admin/clis + /api/tasks/cancel)。
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sim_client  # noqa: E402
from test_remote_ssh_nodes import (  # noqa: E402
    HUB_TOKEN, MockLlm, client_of, free_port, fwd, init_admin, kill_all, log, login_admin,
    register_cli, set_cli_nodes, set_cli_token, start_proc, wait_server_agent,
    wait_server_nodes_online, wait_tcp, write_json,
)
from test_task_queues import SlowLlm  # noqa: E402
from http.server import ThreadingHTTPServer  # noqa: E402


class QuietSlowLlm(SlowLlm):
    def do_POST(self):  # 取消用例会主动断开 LLM 连接, 不让预期断连刷异常日志
        try:
            super().do_POST()
        except OSError:
            pass


class QuietMockLlm(MockLlm):
    def do_POST(self):
        try:
            super().do_POST()
        except OSError:
            pass


def submit(url: str, prompt: str, out: dict, key: str) -> None:
    """提交一条任务(阻塞到终态) —— url 形如 http://127.0.0.1:PORT/task。"""
    try:
        out[key] = sim_client.http_json(url, {"prompt": prompt, "use_memory": False}, 15.0)
    except Exception as e:                    # noqa: BLE001
        out[key] = {"error": repr(e)}


def submit_server(base: str, agent_id: str, prompt: str, out: dict) -> None:
    """经 server 同步提交(A2A SendMessage): 回包在终态/取消时到达。"""
    try:
        out["task"] = client_of(base).submit_task(agent_id, prompt, timeout=30.0)
    except Exception as e:                    # noqa: BLE001
        out["task"] = {"error": repr(e)}


def read_sse(port: int, events: list, holder: dict) -> None:
    """收 cli standalone /events(旧本地 SSE)的 data 帧 —— Q1/Q2 用例只关心 reply 文本。

    ⚠ /events 不是 /api/*, 客户端这里只借用它的 SSE 解析(GET /events); 由 holder['stop']
       置位或对端关流时结束。
    """
    c = client_of("http://127.0.0.1:%d" % port)
    try:
        for ev in c.iter_stream("/events"):
            try:
                events.append(json.loads(ev.data))
            except Exception:                 # noqa: BLE001
                continue
            if holder.get("stop"):
                break
    except Exception:                             # noqa: BLE001
        pass


def wait_pending(port: int, pending: int, timeout: float = 5.0) -> dict:
    deadline = time.time() + timeout
    last = {}
    while time.time() < deadline:
        last = client_of("http://127.0.0.1:%d" % port).request("GET", "/info", timeout=2.0)
        if last.get("pendingTasks", 0) >= pending:
            return last
        time.sleep(0.05)
    raise AssertionError("排队状态未达到预期: " + json.dumps(last, ensure_ascii=False))


def run_case(agent_cli: str, queues: int, root: str) -> None:
    ws = os.path.join(root, "ws")
    logs = os.path.join(root, "logs")
    os.makedirs(ws, exist_ok=True)
    os.makedirs(logs, exist_ok=True)

    llm = ThreadingHTTPServer(("127.0.0.1", 0), QuietSlowLlm)
    threading.Thread(target=llm.serve_forever, daemon=True).start()
    model_url = "http://127.0.0.1:%d/v1/chat/completions" % llm.server_address[1]
    port = free_port()
    cfg = os.path.join(root, "cli.json")
    write_json(cfg, {
        "agentName": "agent_cli",
        "logFile": fwd(os.path.join(logs, "agent_cli.log")),
        "llm": {"models": [{"name": "mock", "url": model_url, "token": "",
                             "contextWindow": 160000}],
                "maxRounds": 10, "netTimeoutMs": 60000},
        "verify": {"maxRounds": 1, "timeoutMs": 30000},
        "task": {"queues": queues, "maxPending": 8},
        "terminal": {"rootDir": fwd(ws), "allowTerminal": True, "allowFileTools": True},
        "network": {"enabled": False},
        "http": {"bind": "127.0.0.1", "port": port, "token": ""},
    })

    procs = []
    sse_holder: dict = {}
    try:
        procs.append(start_proc(agent_cli, cfg, os.path.join(logs, "cli.out.txt"),
                                os.path.dirname(agent_cli)))
        if not wait_tcp(port, 20):
            raise AssertionError("agent_cli 未启动")
        url = "http://127.0.0.1:%d/task" % port

        # 两个活动任务并发跑完: 验证事件都到 master SSE、recent 同时看得到两条。
        # ⚠ 2026-11-11 起任务对象按需新建、回包即销毁, 没有常驻的 q0/q1 编号:
        #   本地事件统一 queue=0, /info.queues 是"当前活着的任务对象"数组, recent 也只汇总
        #   还活着的任务 —— 所以 busy / recent 必须在**运行期间**查, 不能在 join 之后查。
        if queues == 2:
            events: list = []
            th_sse = threading.Thread(target=read_sse, args=(port, events, sse_holder), daemon=True)
            th_sse.start()
            out: dict = {}
            threads = [threading.Thread(target=submit, args=(url, "TASK-A", out, "a")),
                       threading.Thread(target=submit, args=(url, "TASK-B", out, "b"))]
            for th in threads:
                th.start()

            cli_c = client_of("http://127.0.0.1:%d" % port)   # 本地 cli 的 /info
            running: dict = {}
            busy, prompts = 0, set()
            deadline = time.time() + 5
            while time.time() < deadline:
                running = cli_c.request("GET", "/info", timeout=2.0)
                busy = sum(1 for q in (running.get("queues") or []) if q.get("busy"))
                prompts = {x.get("prompt") for x in (running.get("recent") or [])}
                if busy >= 2 and {"TASK-A", "TASK-B"} <= prompts:
                    break
                time.sleep(0.05)
            assert busy >= 2, running
            assert {"TASK-A", "TASK-B"} <= prompts, running.get("recent")

            for th in threads:
                th.join()
            assert out["a"].get("status") == "success", out
            assert out["b"].get("status") == "success", out
            time.sleep(0.2)
            replies = [e for e in events if e.get("type") == "reply"]
            reply_text = "".join(t for t in ((e.get("data") or {}).get("text") for e in replies) if t)
            assert "done TASK-A" in reply_text and "done TASK-B" in reply_text, replies
            assert all((e.get("data") or {}).get("queue") == 0 for e in replies), replies
            if "resp" in sse_holder:
                sse_holder["resp"].close()
            th_sse.join(timeout=2)
            log("queues=2: 两个活动任务并发, 两条 reply 都到 master SSE, recent 汇总两条")

        # 每个队列一条在跑, 再排一条; reset 必须给所有提交方明确回 cancelled。
        out = {}
        keys = ["a", "b", "c"][:queues + 1]
        names = ["TASK-A", "TASK-B", "TASK-C"][:queues + 1]
        threads = [threading.Thread(target=submit, args=(url, name, out, key))
                   for key, name in zip(keys, names)]
        for th in threads:
            th.start()
            time.sleep(0.12)
        wait_pending(port, 1)
        reset = client_of("http://127.0.0.1:%d" % port).request(
            "POST", "/reset", json_body={"scope": "task"}, timeout=5.0)
        assert reset.get("cancelled") is True, reset
        for th in threads:
            th.join(timeout=8)
            assert not th.is_alive(), "reset 后提交方仍悬挂"
        for key in keys:
            assert out.get(key, {}).get("status") == "cancelled", out

        info = client_of("http://127.0.0.1:%d" % port).request("GET", "/info", timeout=2.0)
        assert info.get("pendingTasks") == 0, info
        assert not any(q.get("busy") for q in (info.get("queues") or [])), info
        time.sleep(1.8)  # 大于 mock 延迟: 排队任务不得在 reset 后又被悄悄派发
        for key in keys:
            assert out[key].get("status") == "cancelled", out
        log("queues=%d: 在跑 + 排队任务 reset 均回 cancelled, 无重入派发" % queues)
    finally:
        sse_holder["stop"] = True
        if "resp" in sse_holder:
            sse_holder["resp"].close()
        kill_all(procs)
        llm.shutdown()


def run_remote_case(agent_cli: str, agent_node: str, agent_server: str, root: str) -> None:
    """远端命令已经启动后取消: node 进程必须停, 不能只留下 CANCELED 回包。

    远端节点现在由 server 下发(cli 配置里没有 nodes[]), 所以这条路是 managed:
    server 起 nodeConfig + 任务, cli 不起 HTTP, 取消走 /api/tasks/cancel。
    """
    ws_node = os.path.join(root, "node")
    ws_cli = os.path.join(root, "cli")
    logs = os.path.join(root, "logs")
    data_dir = os.path.join(root, "data")
    for d in (ws_node, ws_cli, logs):
        os.makedirs(d, exist_ok=True)
    started = os.path.join(ws_node, "started.txt")
    finished = os.path.join(ws_node, "finished.txt")
    with open(os.path.join(ws_node, "sleeper.py"), "w", encoding="utf-8") as f:
        f.write("import time\n"
                "open('started.txt', 'w').write('started')\n"
                "time.sleep(3)\n"
                "open('finished.txt', 'w').write('finished')\n")

    MockLlm.rounds = [
        ("tool", {"host": "nodeA", "command": "python sleeper.py", "timeout_ms": 60000}),
        ("text", "remote command unexpectedly completed"),
    ]
    MockLlm.hits = 0
    llm = ThreadingHTTPServer(("127.0.0.1", 0), QuietMockLlm)
    threading.Thread(target=llm.serve_forever, daemon=True).start()
    model_url = "http://127.0.0.1:%d/v1/chat/completions" % llm.server_address[1]
    port_node, port_http, port_hub = free_port(), free_port(), free_port()
    port_cli_http = free_port()
    token = "node-cancel"
    agent_id = "a1"
    cfg_node = os.path.join(root, "node.json")
    cfg_cli = os.path.join(root, "cli.json")
    cfg_server = os.path.join(root, "server.json")
    write_json(cfg_node, {
        "nodeName": "nodeA", "mode": "link", "host": "127.0.0.1", "port": port_node,
        "token": token, "rootDir": fwd(ws_node), "allowTerminal": True,
        "maxConcurrent": 1, "recycleSec": 0, "logFile": fwd(os.path.join(logs, "node.log")),
    })
    write_json(cfg_cli, {
        "agentName": "agent_cli", "logFile": fwd(os.path.join(logs, "cli.log")),
        "llm": {"models": [{"name": "mock", "url": model_url, "contextWindow": 160000}],
                "maxRounds": 5, "maxRetries": 0},
        "task": {"queues": 1, "maxPending": 2},
        "terminal": {"rootDir": fwd(ws_cli), "allowTerminal": True, "allowFileTools": True},
        "network": {"enabled": False},
        # hubToken = 传输口令(两端一致); token 留空: 起 cli 之前用注册回来的那台独立 token 补上
        "server": {"host": "127.0.0.1", "port": port_hub, "hubToken": HUB_TOKEN,
                   "token": "", "agentId": agent_id},
        "http": {"bind": "127.0.0.1", "port": port_cli_http, "token": ""},
    })
    write_json(cfg_server, {
        "dataDir": fwd(data_dir),
        "http": {"bind": "127.0.0.1", "port": port_http, "ssl": {"enabled": False}},
        "hub": {"bind": "127.0.0.1", "port": port_hub, "token": HUB_TOKEN},
        "agents": [],
    })
    init_admin(data_dir)

    base = "http://127.0.0.1:%d" % port_http
    procs = []
    try:
        procs.append(start_proc(agent_node, cfg_node, os.path.join(logs, "node.out.txt"),
                                os.path.dirname(agent_node)))
        assert wait_tcp(port_node, 20)
        procs.append(start_proc(agent_server, cfg_server, os.path.join(logs, "server.out.txt"),
                                os.path.dirname(agent_server)))
        assert wait_tcp(port_http, 20) and wait_tcp(port_hub, 20)
        login_admin(base)
        # 新模型: server 不再自动记录 cli —— 先注册这台, 把独立 token 写进配置再起进程
        set_cli_token(cfg_cli, register_cli(base, agent_id, "cli-cancel"))
        procs.append(start_proc(agent_cli, cfg_cli, os.path.join(logs, "cli.out.txt"),
                                os.path.dirname(agent_cli)))
        assert wait_server_agent(base, agent_id, 25), "cli 没在 server 上线"
        set_cli_nodes(base, agent_id, [
            {"name": "nodeA", "host": "127.0.0.1", "port": port_node, "token": token}])
        info = wait_server_nodes_online(base, agent_id, 20)
        nodes = info.get("nodes") or []
        assert nodes and nodes[0].get("online"), info

        # 同步提交(server 只有 sync waiter 才可取消), 从 /api/status 拿当前任务 id
        out: dict = {}
        th = threading.Thread(target=lambda: submit_server(base, agent_id,
                                                           "run remote sleeper", out))
        th.start()
        deadline = time.time() + 8
        while time.time() < deadline and not os.path.isfile(started):
            time.sleep(0.05)
        assert os.path.isfile(started), "远端脚本未启动"

        task_id = ""
        deadline = time.time() + 8
        while time.time() < deadline and not task_id:
            st = client_of(base).status()
            for a in st.get("online") or []:
                if a.get("agentId") == agent_id:
                    task_id = a.get("taskId") or ""
            if not task_id:
                time.sleep(0.1)
        assert task_id, "拿不到在跑任务的 id"

        client_of(base).task_cancel(task_id)
        th.join(timeout=15)
        state = ((out.get("task") or {}).get("status") or {}).get("state")
        assert not th.is_alive() and state == "TASK_STATE_CANCELED", out
        time.sleep(3.5)
        assert not os.path.isfile(finished), "取消后远端进程仍运行并写出了完成文件"
        log("remote_ssh: 取消真正停止 node 进程")
    finally:
        kill_all(procs)
        llm.shutdown()


def main(argv=None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--agent-cli", required=True)
    ap.add_argument("--agent-node", default="")
    ap.add_argument("--agent-server", default="",
                    help="远端节点用例需要: 节点由 server 下发, 任务也从 server 提交")
    ap.add_argument("--tmp", default="")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args(argv)
    agent_cli = os.path.abspath(args.agent_cli)
    tmp = os.path.abspath(args.tmp) if args.tmp else tempfile.mkdtemp(prefix="jz_task_cancel_")
    try:
        run_case(agent_cli, 1, os.path.join(tmp, "q1"))
        run_case(agent_cli, 2, os.path.join(tmp, "q2"))
        if args.agent_node and args.agent_server:
            run_remote_case(agent_cli, os.path.abspath(args.agent_node),
                            os.path.abspath(args.agent_server), os.path.join(tmp, "remote"))
        log("PASS: 队列取消/事件/历史/远端进程回归")
        return 0
    except Exception as e:
        log("FAIL: %r" % (e,))
        return 1
    finally:
        if not args.keep:
            import shutil
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
