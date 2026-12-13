#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""cli 接入注册表回归: server 只认注册过的 cli, 每台 cli 用自己的 token。

背景(与旧行为的分界):
  · 以前所有 cli 共用一个 hub.token, 谁连上就自动记进 agents.json;
  · 现在传输层只有一份 hub.token(只加密通道), 每台 cli 另有独立 token + enabled 开关
    (管理台「CLI」页注册), 随 hello 上报, server 按 agentId 查注册表核对:
    未注册/停用/token 不对 → helloAck 失败并断开(上不了线)。

断言(硬):
  1. 未注册的 cli(随便填个 token)连不上去: /api/status 的 online[] 里没有它;
  2. 注册后把它发的 token 写进配置(重启 cli)就能上线;
  3. 重置 token: 在线连接被踢, 旧 token 连不回来; 换成新 token 又能上线;
  4. 停用: 在线连接被踢, token 正确也连不上; 启用后恢复;
  5. 注销: 记录消失, 用原 token 连不上。

用法:
    python test_cli_register.py --agent-cli <agent_cli.exe> --agent-server <agent_cli_server.exe>
"""
from __future__ import annotations

import argparse
import json
import os
import secrets
import shutil
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_remote_ssh_nodes import (  # noqa: E402
    HUB_TOKEN, free_port, fwd, http_json, init_admin, kill_all, log, login_admin, register_cli,
    set_cli_token, start_proc, wait_tcp, write_json,
)

AGENT_ID = "reg-1"


def clis_of(base: str) -> list:
    return http_json(base + "/api/admin/clis", None, 5.0).get("clis") or []


def cli_row(base: str, agent_id: str) -> dict:
    for c in clis_of(base):
        if c.get("agentId") == agent_id:
            return c
    return {}


def online_of(base: str, agent_id: str) -> dict:
    st = http_json(base + "/api/status", None, 5.0)
    for a in st.get("online") or []:
        if a.get("agentId") == agent_id:
            return a
    return {}


def wait_online(base: str, agent_id: str, timeout: float) -> dict:
    """等它上线(这台没有远端节点, 所以不能直接用 wait_server_agent: 那个要等 nodes 上报)。"""
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            a = online_of(base, agent_id)
            if a:
                return a
        except Exception:                      # noqa: BLE001
            pass
        time.sleep(0.3)
    return {}


def wait_offline(base: str, agent_id: str, timeout: float) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if not online_of(base, agent_id):
            return True
        time.sleep(0.2)
    return False


def start_cli(agent_cli: str, cfg_cli: str, logs: str) -> "object":
    return start_proc(agent_cli, cfg_cli, os.path.join(logs, "cli.out.txt"),
                      os.path.dirname(agent_cli))


def stop_cli(proc) -> None:
    try:
        proc.terminate()
        proc.wait(timeout=10)
    except Exception:                          # noqa: BLE001
        try:
            proc.kill()
        except Exception:                      # noqa: BLE001
            pass


def run_case(agent_cli: str, agent_server: str, root: str) -> None:
    ws_cli = os.path.join(root, "ws")
    logs = os.path.join(root, "logs")
    data_dir = os.path.join(root, "data")
    for d in (ws_cli, logs):
        os.makedirs(d, exist_ok=True)

    port_http, port_hub = free_port(), free_port()
    cfg_cli = os.path.join(root, "cli.json")
    cfg_server = os.path.join(root, "server.json")

    # cli 先用一个"看起来正常但其实没人认"的 token: 未注册就该被 hello 拒
    write_json(cfg_cli, {
        "agentName": "agent_cli",
        "logFile": fwd(os.path.join(logs, "cli.log")),
        "llm": {"models": [{"name": "mock", "url": "http://127.0.0.1:1/v1/chat/completions",
                            "contextWindow": 160000}], "maxRounds": 2},
        "terminal": {"rootDir": fwd(ws_cli), "allowTerminal": True, "allowFileTools": True},
        "network": {"enabled": False},
        "server": {"host": "127.0.0.1", "port": port_hub, "hubToken": HUB_TOKEN,
                   "token": "not-registered-yet", "agentId": AGENT_ID},
    })
    write_json(cfg_server, {
        "dataDir": fwd(data_dir),
        "logFile": fwd(os.path.join(logs, "server.log")),
        "http": {"bind": "127.0.0.1", "port": port_http, "ssl": {"enabled": False}},
        "hub": {"bind": "127.0.0.1", "port": port_hub, "token": HUB_TOKEN},
        "agents": [],
    })
    init_admin(data_dir)

    base = "http://127.0.0.1:%d" % port_http
    procs = []
    cli = None
    try:
        procs.append(start_proc(agent_server, cfg_server, os.path.join(logs, "server.out.txt"),
                                os.path.dirname(agent_server)))
        if not wait_tcp(port_http, 20) or not wait_tcp(port_hub, 20):
            raise AssertionError("server 没起来(看 logs/server.out.txt)")
        login_admin(base)
        log("server 已起来: " + base)

        # ---- 1) 未注册: 连不上 ----
        cli = start_cli(agent_cli, cfg_cli, logs)
        procs.append(cli)
        if wait_online(base, AGENT_ID, 8):
            raise AssertionError("未注册的 cli 竟然上线了(server 没有校验注册表)")
        if cli_row(base, AGENT_ID):
            raise AssertionError("未注册的 cli 不该被自动记进 agents.json")
        srv_log = open(os.path.join(logs, "server.log"), "rb").read().decode("utf-8", "replace")
        if ("拒绝 " + AGENT_ID) not in srv_log:
            raise AssertionError("server 日志里没有拒绝记录(hello 校验没生效?)\n" + srv_log[-2000:])
        log("[OK] 未注册被拒(server 日志有拒绝记录, 注册表里没有它)")

        # ---- 2) 注册 + 正确 token: 上线 ----
        token = register_cli(base, AGENT_ID, "注册用例")
        set_cli_token(cfg_cli, token)
        stop_cli(cli)
        cli = start_cli(agent_cli, cfg_cli, logs)
        procs.append(cli)
        if not wait_online(base, AGENT_ID, 25):
            raise AssertionError("注册后 cli 仍上不了线(token 没生效?)")
        row = cli_row(base, AGENT_ID)
        if not row.get("enabled") or "token" in row:
            raise AssertionError("注册表状态不对: " + json.dumps(row, ensure_ascii=False))
        log("[OK] 注册后上线, 注册表字段正常")

        # ---- 3) 重置 token: 踢掉在线连接, 旧 token 连不回来 ----
        new_token = secrets.token_hex(32)          # 与页面「随机」同形状(token 由调用方给)
        got = http_json(base + "/api/admin/clis",
                        {"action": "reset", "agentId": AGENT_ID, "token": new_token},
                        10.0).get("token") or ""
        if got != new_token:
            raise AssertionError("重置没有采用调用方给的 token: " + got)
        if not wait_offline(base, AGENT_ID, 15):
            raise AssertionError("重置 token 后在线连接没被断开")
        if wait_online(base, AGENT_ID, 8):
            raise AssertionError("旧 token 仍然能上线(重置没生效)")
        log("[OK] 重置 token: 在线连接被踢, 旧 token 失效")

        # ---- 4) 换新 token: 又上线; 停用后连不上, 启用后恢复 ----
        set_cli_token(cfg_cli, new_token)
        stop_cli(cli)
        cli = start_cli(agent_cli, cfg_cli, logs)
        procs.append(cli)
        if not wait_online(base, AGENT_ID, 25):
            raise AssertionError("新 token 上不了线")

        http_json(base + "/api/admin/clis", {"action": "disable", "agentId": AGENT_ID}, 10.0)
        if not wait_offline(base, AGENT_ID, 15):
            raise AssertionError("停用后在线连接没被断开")
        stop_cli(cli)
        cli = start_cli(agent_cli, cfg_cli, logs)
        procs.append(cli)
        if wait_online(base, AGENT_ID, 8):
            raise AssertionError("停用的 cli 仍然能上线")

        http_json(base + "/api/admin/clis", {"action": "enable", "agentId": AGENT_ID}, 10.0)
        stop_cli(cli)
        cli = start_cli(agent_cli, cfg_cli, logs)
        procs.append(cli)
        if not wait_online(base, AGENT_ID, 25):
            raise AssertionError("启用后 cli 上不了线")
        log("[OK] 停用被拒 / 启用恢复")

        # ---- 5) 注销: 记录消失, 原 token 也进不来 ----
        http_json(base + "/api/admin/clis", {"action": "delete", "agentId": AGENT_ID}, 10.0)
        if cli_row(base, AGENT_ID):
            raise AssertionError("注销后注册表里还有这条")
        stop_cli(cli)
        cli = start_cli(agent_cli, cfg_cli, logs)
        procs.append(cli)
        if wait_online(base, AGENT_ID, 8):
            raise AssertionError("注销后原 token 仍然能上线")
        log("[OK] 注销后记录消失且连不上")
    finally:
        kill_all(procs)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--agent-cli", required=True)
    ap.add_argument("--agent-server", required=True)
    ap.add_argument("--tmp", default="")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args(argv)
    agent_cli = os.path.abspath(args.agent_cli)
    agent_server = os.path.abspath(args.agent_server)
    tmp = os.path.abspath(args.tmp) if args.tmp else tempfile.mkdtemp(prefix="jz_cli_reg_")
    try:
        log("=" * 78)
        log("cli 接入注册表: 未注册被拒 / 注册上线 / 重置 / 停用 / 注销")
        log("  临时目录: " + fwd(tmp))
        log("=" * 78)
        run_case(agent_cli, agent_server, tmp)
        log("PASS: 注册表闸门(case 1~5)全部成立")
        return 0
    except Exception as e:                     # noqa: BLE001
        log("FAIL: %r" % (e,))
        return 1
    finally:
        if not args.keep:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
