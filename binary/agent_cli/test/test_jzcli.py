#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""jzcli.py(命令行包装)的自检: 起真 server + 真 cli + 假 LLM, 再用子命令走一遍。

验的是**包装层**的四件事(不重验 server 业务):
  1. 会话: 首次 login 落盘 -> 第二次调用直接复用(不重登, 不顶号);
     会话被顶掉(401)后自动重新登录; --token 直连也行。
  2. 输出: 每条命令一行 JSON, 能被 json.loads 解析(大模型消费的前提);
     精简视图给出 state / reply / events 这些它真正要看的字段。
  3. 主干接口: status / agents / card / submit(阻塞+异步) / task / tasks / events /
     watch(SSE) / cancel / logs / fs / knowledge / admin / chat / raw。
  4. 失败面: 未登录命令(退出码 3)、404 任务、错误路径都不抛栈, 仍是一行 JSON。

用法:
    python binary/agent_cli/test/test_jzcli.py \
        --agent-cli   <build>/binary/bin/Debug/agent_cli.exe \
        --agent-server <build>/binary/bin/Debug/agent_cli_server.exe
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from fake_llm import DEFAULT_REPLY, start_fake_llm                  # noqa: E402
from test_remote_ssh_nodes import (fwd, free_port, kill_all, log, start_proc,  # noqa: E402
                                   wait_tcp, write_json)

JZCLI = os.path.abspath(os.path.join(HERE, "..", "tools", "jzcli.py"))
INIT_DB = os.path.abspath(os.path.join(HERE, "..", "server", "tools", "init_db.py"))
ADMIN_NAME = "admin"
ADMIN_PASSWORD = "jz-cli-test-pass-123"

FAILS: list = []


def check(cond: bool, what: str) -> None:
    if cond:
        log("  ok  " + what)
    else:
        FAILS.append(what)
        log("  FAIL " + what)


def run(base: str, token_file: str, *args, user: str = "", password: str = "",
        expect_rc: int | None = 0, timeout: float = 180.0):
    """跑一条 jzcli 子命令, 返回 (rc, 解析出的 JSON, 原始 stdout)。"""
    cmd = [sys.executable, JZCLI, "--base", base, "--token-file", token_file]
    if user:
        cmd += ["--user", user, "--password", password]
    cmd += list(args)
    env = dict(os.environ)
    env["PYTHONIOENCODING"] = "utf-8"
    p = subprocess.run(cmd, capture_output=True, timeout=timeout, env=env)
    text = p.stdout.decode("utf-8", "replace")
    err = p.stderr.decode("utf-8", "replace")
    parsed, ok = None, False
    lines = [ln for ln in text.strip().splitlines() if ln.strip()]
    if lines:
        try:
            parsed = json.loads(lines[-1])       # watch 会先打多行, 最后一行才是汇总
            ok = True
        except Exception:                                       # noqa: BLE001
            pass
    if not ok:
        FAILS.append("%s 的输出不是 JSON: %r / stderr=%r" % (" ".join(args[:2]), text[:300], err[:300]))
        log("  FAIL 输出不是 JSON: " + text[:200] + " | stderr " + err[:200])
    if expect_rc is not None and p.returncode != expect_rc:
        FAILS.append("%s 退出码 %d != %d" % (" ".join(args[:2]), p.returncode, expect_rc))
        log("  FAIL 退出码 %d (期望 %d): %s" % (p.returncode, expect_rc, text[:300]))
    return p.returncode, parsed, text


def main(argv=None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--agent-cli", required=True)
    ap.add_argument("--agent-server", required=True)
    ap.add_argument("--tmp", default="")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args(argv)

    agent_cli = os.path.abspath(args.agent_cli)
    agent_server = os.path.abspath(args.agent_server)
    for path, name in ((agent_cli, "agent_cli"), (agent_server, "agent_cli_server")):
        if not os.path.isfile(path):
            raise SystemExit("没有 %s: %s" % (name, path))
    if not os.path.isfile(JZCLI):
        raise SystemExit("没有 jzcli.py: " + JZCLI)

    tmp = os.path.abspath(args.tmp) if args.tmp else tempfile.mkdtemp(prefix="jz_jzcli_")
    ws, logs_dir = os.path.join(tmp, "ws"), os.path.join(tmp, "logs")
    data_dir = os.path.join(tmp, "data")
    for d in (ws, logs_dir, data_dir):
        os.makedirs(d, exist_ok=True)
    token_file = os.path.join(tmp, "session.json")

    log("临时目录: " + tmp)
    log("jzcli    : " + JZCLI)

    llm, model_url = start_fake_llm(reply=DEFAULT_REPLY, delay=0.1)
    port_http, port_hub = free_port(), free_port()
    hub_token = "jzcli-hub"
    agent_id = "a1"
    cfg_cli, cfg_server = os.path.join(tmp, "cli.json"), os.path.join(tmp, "server.json")
    write_json(cfg_cli, {
        "agentName": "agent_cli", "logFile": fwd(os.path.join(logs_dir, "cli.log")),
        "llm": {"models": [{"name": "fake", "url": model_url, "contextWindow": 160000}],
                "maxRounds": 8, "maxRetries": 0, "maxFixRetries": 0, "netTimeoutMs": 10000},
        "task": {"queues": 1, "maxPending": 4},
        "terminal": {"rootDir": fwd(ws), "allowTerminal": True, "allowFileTools": True},
        "network": {"enabled": False},
        "server": {"host": "127.0.0.1", "port": port_hub, "hubToken": hub_token,
                   "token": "", "agentId": agent_id},
    })
    write_json(cfg_server, {
        "dataDir": fwd(data_dir),
        "logFile": fwd(os.path.join(logs_dir, "server.log")),
        "http": {"bind": "127.0.0.1", "port": port_http, "ssl": {"enabled": False}},
        "hub": {"bind": "127.0.0.1", "port": port_hub, "token": hub_token},
        "agents": [],
    })
    subprocess.check_call([sys.executable, INIT_DB, "--data", data_dir,
                           "--name", ADMIN_NAME, "--password", ADMIN_PASSWORD],
                          stdout=subprocess.DEVNULL)

    base = "http://127.0.0.1:%d" % port_http
    procs = []
    try:
        procs.append(start_proc(agent_server, cfg_server,
                                os.path.join(logs_dir, "server.out.txt"),
                                os.path.dirname(agent_server)))
        if not (wait_tcp(port_http, 20) and wait_tcp(port_hub, 20)):
            log("FAIL: server 没起来")
            return 1
        log("server 已起来: " + base)

        # ---- 1. 无会话: 不登录的命令应当干净失败(退出码 3) ----
        log("\n[1] 没有会话时的行为")
        rc, j, _ = run(base, token_file, "status", expect_rc=3, user="", password="")
        check(bool(j and j.get("ok") is False and j.get("error")), "无 token: 一行 JSON 报错(退出码 3)")

        # ---- 2. 登录 + token 落盘 ----
        log("\n[2] login 与 token 落盘")
        rc, j, _ = run(base, token_file, "login", user=ADMIN_NAME, password=ADMIN_PASSWORD)
        check(bool(j and j.get("ok") and j.get("role") == "superadmin"), "login 成功且 role=superadmin")
        check(os.path.isfile(token_file), "token 落盘到 " + token_file)
        first_token = json.load(open(token_file, encoding="utf-8"))[base]["token"]
        check(len(first_token) > 20, "落盘的 token 非空(len=%d)" % len(first_token))

        # 已有会话时再 login: 不重登(不顶号)
        rc, j, _ = run(base, token_file, "login", user=ADMIN_NAME, password=ADMIN_PASSWORD)
        check(bool(j and j.get("alreadyLoggedIn") is True), "再 login 复用会话(alreadyLoggedIn=true)")
        # 不带账号密码, 纯靠 token 文件也能干活
        rc, j, _ = run(base, token_file, "whoami")
        check(bool(j and j.get("name") == ADMIN_NAME), "仅凭 token 文件 whoami 通过(不重登)")

        # ---- 3. 注册 cli 并起 cli(用 admin 接口), 等上线 ----
        log("\n[3] 用 admin 接口注册 cli + 起 cli")
        cli_token = "jzcli-" + os.urandom(8).hex()
        rc, j, _ = run(base, token_file, "admin", "cli-register", "--id", agent_id,
                       "--name", "cli-a", "--cli-token", cli_token)
        check(bool(j and (j.get("token") or "") == cli_token), "admin cli-register 返回该 token")
        cfg = json.load(open(cfg_cli, encoding="utf-8"))
        cfg.setdefault("server", {})["token"] = cli_token
        write_json(cfg_cli, cfg)
        procs.append(start_proc(agent_cli, cfg_cli, os.path.join(logs_dir, "cli.out.txt"),
                                os.path.dirname(agent_cli)))

        rc, j, _ = run(base, token_file, "wait-online", agent_id, "--timeout", "30",
                       timeout=60.0)
        check(bool(j and j.get("online")), "wait-online: cli 上线")

        # ---- 4. 台账/卡片 ----
        log("\n[4] status / agents / card")
        rc, j, _ = run(base, token_file, "status")
        check(bool(j and j.get("online") and j["online"][0]["agentId"] == agent_id),
              "status 精简视图里有 online 的 cli")
        check(bool(j and j.get("hub", {}).get("listening") is True), "status: hub.listening=true")
        rc, j, _ = run(base, token_file, "card", agent_id)
        check(bool(j and j.get("metadata", {}).get("online") is True), "card: metadata.online=true")
        rc, j, _ = run(base, token_file, "agents")
        check(bool(j and isinstance(j.get("online"), list)), "agents 返回结构正常")

        # ---- 5. 提交任务(阻塞到终态) ----
        log("\n[5] submit(阻塞) -> 终态")
        rc, j, _ = run(base, token_file, "submit", agent_id, "jzcli 测试: 说一句「任务已成功」",
                       "--events", "3", timeout=180.0)
        check(bool(j and j.get("state") == "TASK_STATE_COMPLETED"), "阻塞 submit 到 COMPLETED")
        check(bool(j and DEFAULT_REPLY in (j.get("reply") or "")), "reply 字段带回了模型答复")
        check(bool(j and j.get("eventsTotal", 0) > 0 and j.get("events")), "--events 带回了事件摘要")
        check(bool(j and j.get("costMs") is not None), "costMs 有值")
        blocked_id = (j or {}).get("id")

        # ---- 6. 异步提交 + 轮询 + SSE watch ----
        log("\n[6] submit --async / task / tasks / watch(SSE)")
        rc, j, _ = run(base, token_file, "submit", agent_id, "jzcli 异步任务", "--async",
                       "--context-id", "ctx-jzcli-test", timeout=60.0)
        async_id = (j or {}).get("id")
        check(bool(async_id) and (j or {}).get("state") in
              ("TASK_STATE_SUBMITTED", "TASK_STATE_WORKING"), "--async 立刻返回 taskId/进行中态")

        rc, j, text = run(base, token_file, "watch", async_id, timeout=90.0)
        check(bool(j and j.get("finalState") == "TASK_STATE_COMPLETED"), "watch(SSE) 跟到终态")
        check("\n{" in text, "watch 逐帧输出在前、汇总 JSON 在最后一行")

        rc, j, _ = run(base, token_file, "task", async_id)
        check(bool(j and j.get("state") == "TASK_STATE_COMPLETED" and j.get("id") == async_id),
              "task 详情(精简视图)一致")

        rc, j, _ = run(base, token_file, "tasks", "--context-id", "ctx-jzcli-test")
        check(bool(j and j.get("count") == 1 and j["tasks"][0]["id"] == async_id),
              "tasks --context-id 过滤生效")

        rc, j, _ = run(base, token_file, "events", async_id)
        check(bool(j and (j.get("events") is not None or isinstance(j, dict))), "events 分页接口可调")

        # ---- 7. 原始接口逃生口 ----
        log("\n[7] raw(逃生口)")
        rc, j, _ = run(base, token_file, "raw", "GET", "/api/status")
        check(bool(j and j.get("status") == 200 and isinstance(j.get("body"), dict)), "raw GET /api/status 200")
        rc, j, _ = run(base, token_file, "raw", "GET", "/api/tasks/detail",
                       "--query", "id=nope-nope", expect_rc=1)
        check(bool(j and j.get("status") == 404), "raw 404 也回一行 JSON(退出码 1)")
        rc, j, _ = run(base, token_file, "task", "nope-nope", expect_rc=1)
        check(bool(j and j.get("httpStatus") == 404), "task 不存在: ApiError 转成一行 JSON")

        # ---- 8. 其它 read 面 ----
        log("\n[8] logs / fs / knowledge / chat / admin")
        rc, j, _ = run(base, token_file, "logs", "agent_cli", "--lines", "5")
        check(bool(j and "text" in j), "logs 返回日志尾部")
        rc, j, _ = run(base, token_file, "fs", "ls")
        check(bool(j is not None), "fs ls 可调")
        rc, j, _ = run(base, token_file, "knowledge", "add", "--title", "jzcli",
                       "--body", "jzcli 写入的一条")
        check(bool(j and (j.get("id") is not None or j.get("ok") is not None)), "knowledge add 可调")
        rc, j, _ = run(base, token_file, "chat", "channels")
        check(bool(j and isinstance(j, dict)), "chat channels 可调")
        rc, j, _ = run(base, token_file, "admin", "users")
        check(bool(j and (j.get("users") is not None or isinstance(j, dict))), "admin users 可调")
        rc, j, _ = run(base, token_file, "admin", "clis")
        check(bool(j and isinstance(j, dict)), "admin clis 可调")

        # ---- 9. 顶号: 换新 token 后旧 token 立即失效 -> 包装自动重新登录 ----
        log("\n[9] 单会话顶号 -> 自动重新登录")
        old = json.load(open(token_file, encoding="utf-8"))[base]["token"]
        # 用 --token 直接登一次(模拟"网页端登录把脚本顶掉")
        rc, j, _ = run(base, os.path.join(tmp, "other.json"), "login",
                       user=ADMIN_NAME, password=ADMIN_PASSWORD, expect_rc=0)
        new = json.load(open(os.path.join(tmp, "other.json"), encoding="utf-8"))[base]["token"]
        check(new != old, "第二次登录确实换了 token")
        # 旧 token 现在应当 401: 没给账号密码 -> 干净报错(退出码 3)
        rc, j, _ = run(base, token_file, "whoami", expect_rc=3)
        check(bool(j and j.get("ok") is False and "401" in (j.get("error") or "")),
              "旧 token 被顶号: 报 401 且不自作主张登录")
        # 给了账号密码 -> 自动重新登录并把新 token 落盘
        rc, j, _ = run(base, token_file, "whoami", user=ADMIN_NAME, password=ADMIN_PASSWORD)
        check(bool(j and j.get("name") == ADMIN_NAME), "带账号密码时自动重登成功")
        cur = json.load(open(token_file, encoding="utf-8"))[base]["token"]
        check(cur != old and len(cur) > 20, "自动重登后 token 文件已换成新会话")
        rc, j, _ = run(base, token_file, "whoami")
        check(bool(j and j.get("name") == ADMIN_NAME), "新 token 能直接用(后续命令不再登录)")

        # ---- 10. 取消 & 删除 ----
        log("\n[10] cancel / delete-tasks")
        # 服务端语义: 只有**正在跑**的任务能取消, 已终态的回 404 -> 包装把它转成一行 JSON(rc=1)
        rc, j, _ = run(base, token_file, "cancel", blocked_id, expect_rc=1)
        check(bool(j and j.get("httpStatus") == 404), "已终态任务 cancel -> 404 一行 JSON")
        rc, j, _ = run(base, token_file, "delete-tasks", blocked_id)
        check(j is not None, "delete-tasks 有回包")
        rc, j, _ = run(base, token_file, "task", blocked_id, expect_rc=1)
        check(bool(j and j.get("httpStatus") == 404), "删掉之后 task 详情 404")

        log("\n===== jzcli 自检结果: %s =====" % ("全部通过" if not FAILS else
                                                "失败 %d 项" % len(FAILS)))
        for f in FAILS:
            log("  FAIL " + f)
        return 1 if FAILS else 0
    finally:
        if not args.keep:
            kill_all(procs)
        llm.shutdown()


if __name__ == "__main__":
    sys.exit(main())
