#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""jzcli.py(命令行包装)的自检 —— 一个文件覆盖「功能/会话」和「多用户」两套。

验的是**包装层**, 不重验 server 业务:
  功能/会话(自带 server)
    1. 输出: 每条命令一行 JSON, 能被 json.loads 解析(大模型消费的前提);
       精简视图给出 state / reply / events 这些它真正要看的字段。
    2. 会话: 首次 login 落盘 -> 第二次调用复用(不重登, 不顶号);
       被顶号(401)后: 没给密码就干净报错、给了密码才自动重新登录。
    3. 主干接口: status / agents / card / submit(阻塞+异步) / task / tasks / events /
       watch(SSE) / cancel / logs / fs / knowledge / admin / chat / raw。
    4. 失败面: 未登录(退出码 3)、404 任务, 都不抛栈, 仍是一行 JSON。
  多用户(同一份代码, 两种入口)
    5. N 个账号各存一条 token(base|user 分键), 能**同时**在用 —— 服务端是按账号单会话,
       顶号只影响自己那个账号, 不影响别人;
    6. 防**静默串号**: 拿 A 的 token + --user B 必须拒绝; 多账号下不给 --user 必须报错;
    7. 旧格式 token 文件({base: ...}) 自动迁移成 {base|user: ...};
    8. 角色边界: member 调管理台接口 403、调白名单群聊接口 200。

两种入口:
  A) 自带 server(默认) —— 自起 server + cli + 假 LLM, 不碰任何在跑的服务:
     python binary/agent_cli/test/test_jzcli.py \
         --agent-cli    <build>/binary/bin/Debug/agent_cli.exe \
         --agent-server <build>/binary/bin/Debug/agent_cli_server.exe
     多用户账号由用例自己经邀请码注册出来(不再需要外部账号库)。
  B) 打真服务 —— 只跑多用户那套:
     python binary/agent_cli/test/test_jzcli.py --base http://127.0.0.1:8089
     # 账号默认从 .codebuddy/skills/agent-deploy/local/local.json 的 admin+extraAdmins 读,
     # 也可 --account name:password 多次
     ⚠ 这会**真实登录**这些账号(顶掉它们各自的其它会话); --skip-admin 跳过 superadmin。

其它: --suite all|functional|multiuser 选跑哪套, --tmp DIR 指定临时目录, --keep 保留进程。
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from fake_llm import DEFAULT_REPLY, start_fake_llm                  # noqa: E402
from test_remote_ssh_nodes import (fwd, free_port, kill_all, log, start_proc,  # noqa: E402
                                   wait_tcp, write_json)

JZCLI = os.path.abspath(os.path.join(HERE, "..", "tools", "jzcli.py"))
INIT_DB = os.path.abspath(os.path.join(HERE, "..", "server", "tools", "init_db.py"))
LOCAL_JSON = os.path.abspath(os.path.join(HERE, "..", "..", "..",
                                          ".codebuddy", "skills", "agent-deploy",
                                          "local", "local.json"))
ADMIN_NAME = "admin"
ADMIN_PASSWORD = "jz-cli-test-pass-123"

FAILS: list = []


# ---------------------------------------------------------------------------
# 小工具
# ---------------------------------------------------------------------------
def check(cond: bool, what: str) -> bool:
    if cond:
        log("  ok   " + what)
    else:
        FAILS.append(what)
        log("  FAIL " + what)
    return bool(cond)


def jz(base: str, token_file: str, *args, expect_rc: int | None = None,
       timeout: float = 180.0):
    """跑一条 jzcli 子命令 -> (rc, 解析出的 JSON, 原始 stdout, stderr)。

    ⚠ 输出**必须**是 JSON(取最后一行: watch 会先逐帧打, 汇总在最后) —— 这是给大模型
      消费的前提, 解析不出来就直接记一条失败。
    """
    cmd = [sys.executable, JZCLI, "--base", base, "--token-file", token_file]
    cmd += [str(a) for a in args]
    env = dict(os.environ)
    env["PYTHONIOENCODING"] = "utf-8"
    p = subprocess.run(cmd, capture_output=True, timeout=timeout, env=env)
    out = p.stdout.decode("utf-8", "replace").strip()
    err = p.stderr.decode("utf-8", "replace").strip()
    parsed = None
    lines = [ln for ln in out.splitlines() if ln.strip()]
    if lines:
        try:
            parsed = json.loads(lines[-1])
        except Exception:                                   # noqa: BLE001
            parsed = None
    label = " ".join(str(a) for a in args[:2])
    if parsed is None:
        FAILS.append("%s 的输出不是 JSON: %r / stderr=%r" % (label, out[:300], err[:300]))
        log("  FAIL 输出不是 JSON(%s): %s | stderr %s" % (label, out[:200], err[:200]))
    if expect_rc is not None and p.returncode != expect_rc:
        FAILS.append("%s 退出码 %d != %d" % (label, p.returncode, expect_rc))
        log("  FAIL 退出码 %d (期望 %d): %s" % (p.returncode, expect_rc, out[:300]))
    return p.returncode, parsed, out, err


def token_of(token_file: str, base: str, user: str) -> str:
    """从共享 token 文件里取某个 (base, user) 的 token。

    ⚠ 键是 `base|user` 两段(不是只按 base): 多账号共存时一个 base 会有多条 token。
    """
    entry = read_store(token_file).get("%s|%s" % (base.rstrip("/"), user)) or {}
    return entry.get("token", "") if isinstance(entry, dict) else ""


def read_store(token_file: str) -> dict:
    try:
        with open(token_file, encoding="utf-8") as f:
            v = json.load(f)
        return v if isinstance(v, dict) else {}
    except Exception:                                       # noqa: BLE001
        return {}


# ===========================================================================
# 多用户那一套(自带 server 模式和 --base 模式共用同一段实现)
# ===========================================================================
def suite_multiuser(base: str, tf: str, accounts: list, with_member: bool = False) -> None:
    """accounts = [(name, password), ...]; tf = 共享 token 文件(会被清空后重建)。"""
    if len(accounts) < 2:
        raise SystemExit("多用户用例至少要 2 个账号, 现在只有: %s" % [n for n, _ in accounts])
    base_key = base.rstrip("/")
    if os.path.isfile(tf):
        os.remove(tf)                      # 从干净状态开始(不继承上一次的 token)
    log("\n" + "=" * 70)
    log("多用户自检: %d 个账号  %s" % (len(accounts), ", ".join(n for n, _ in accounts)))
    log("token: " + tf)

    # ---- 1. 逐个登录, 每个账号各存一条 ----
    log("\n[多用户 1] 逐账号登录 -> 各存一条 token")
    tokens = {}
    for name, pw in accounts:
        rc, j, out, err = jz(base, tf, "login", "--user", name, "--password", pw)
        if not check(bool(j and j.get("ok") and j.get("user") == name),
                     "login %s -> ok (role=%s)" % (name, (j or {}).get("role"))):
            log("     rc=%s out=%s err=%s" % (rc, out[:200], err[:200]))
        if j and j.get("alreadyLoggedIn"):
            log("     ⚠ %s 复用了已有会话(可能是上一次残留)" % name)
    store = read_store(tf)
    keys = list(store)
    check(len(keys) == len(accounts),
          "token 文件里 %d 条 == 账号数 %d(按 (base,user) 分键)" % (len(keys), len(accounts)))
    check(all("|" in k for k in keys), "每个 key 都是 base|user 形状")
    for name, _ in accounts:
        tokens[name] = (store.get("%s|%s" % (base_key, name)) or {}).get("token", "")
    check(all(len(t) == 64 for t in tokens.values()), "每个账号的 token 都是 64 位十六进制")
    check(len(set(tokens.values())) == len(accounts), "各账号的 token 互不相同(没发到同一个)")

    # ---- 2. 全部同时可用(谁也没把谁顶掉) ----
    log("\n[多用户 2] N 个账号同时在用")
    ids = {}
    ok_all = True
    for name, _ in accounts:
        rc, j, out, _e = jz(base, tf, "whoami", "--user", name)
        good = bool(j and j.get("name") == name)
        ok_all = ok_all and good
        if good:
            ids[name] = j.get("id")
        if not check(good, "whoami --user %s -> 身份正确(%s)" % (name, (j or {}).get("name"))):
            log("     rc=%s out=%s" % (rc, out[:200]))
    check(ok_all, "所有账号同时在线, 无一被顶掉")
    check(len(set(ids.values())) == len(accounts), "各账号 userId 互不相同")

    # ---- 3. 串号防护 ----
    log("\n[多用户 3] 串号防护: 不许拿 A 的 token 当 B 用")
    a_name, b_name = accounts[0][0], accounts[1][0]
    rc, j, _o, _e = jz(base, tf, "whoami", "--token", tokens[a_name], "--user", b_name,
                       "--token-file", tf + ".probe", expect_rc=3)
    check(bool(j and "不一致" in (j.get("error") or "")),
          "拿 %s 的 token + --user %s -> 拒绝" % (a_name, b_name))
    rc, j, _o, _e = jz(base, tf, "whoami", "--token", tokens[a_name],
                       "--token-file", tf + ".probe")
    check(bool(j and j.get("name") == a_name),
          "只给 %s 的 token(不带 --user) -> 识别为 %s" % (a_name, a_name))

    # ---- 4. 多账号时不给 --user: 报错而不是随便挑一个 ----
    log("\n[多用户 4] 多账号下不指定 --user")
    rc, j, _o, _e = jz(base, tf, "whoami", expect_rc=3)
    check(bool(j and "指定" in (j.get("error") or "")), "不给 --user -> 要求指定账号(不瞎猜)")

    # ---- 5. 顶号只影响自己那个账号 ----
    log("\n[多用户 5] 顶号只影响本账号, 别的账号不受影响")
    rc, j, _o, _e = jz(base, tf, "login", "--user", a_name, "--password",
                       dict(accounts)[a_name], "--force")
    check(bool(j and j.get("ok")), "%s 强制重登(force) 成功" % a_name)
    new_tok = token_of(tf, base, a_name)
    check(bool(new_tok) and new_tok != tokens[a_name], "%s 的 token 已更换" % a_name)
    # 旧 token 失效: 包装层把它转成干净报错(rc=3, 错误里带 401 revoked), 不抛栈
    rc, j, _o, _e = jz(base, tf, "whoami", "--token", tokens[a_name],
                       "--token-file", tf + ".probe", expect_rc=3)
    err = (j or {}).get("error") or ""
    check("401" in err and "revoked" in err, "%s 的旧 token 已 401 revoked" % a_name)
    others_ok = True
    for name, _ in accounts[1:]:
        rc, j, out, _e = jz(base, tf, "whoami", "--user", name)
        good = bool(j and j.get("name") == name)
        others_ok = others_ok and good
        if not good:
            log("     %s 被连带顶掉了: %s" % (name, out[:200]))
    check(others_ok, "其它 %d 个账号不受影响(仍是原会话)" % (len(accounts) - 1))
    rc, j, _o, _e = jz(base, tf, "whoami", "--user", a_name)
    check(bool(j and j.get("name") == a_name), "%s 用新 token 正常" % a_name)

    # ---- 6. 并发: 多账号同时发请求 ----
    log("\n[多用户 6] 并发请求(各账号同时打 status)")
    results: dict = {}

    def hit(name: str) -> None:
        rc, j, _o, _e = jz(base, tf, "status", "--user", name, timeout=90)
        results[name] = (rc, bool(j and j.get("hub", {}).get("listening") is not None
                                  or j.get("online") is not None))

    ths = [threading.Thread(target=hit, args=(n,)) for n, _ in accounts]
    for t in ths:
        t.start()
    for t in ths:
        t.join(timeout=120)
    bad = [n for n, v in results.items() if not (v[0] == 0 and v[1])]
    check(len(results) == len(accounts) and not bad,
          "并发 %d 路 status 全部成功%s" % (len(accounts), (" (失败: %s)" % bad) if bad else ""))

    # ---- 7. 旧格式迁移: 只按 base 存的那条要能自动搬到 base|user ----
    log("\n[多用户 7] 旧格式 token 文件自动迁移")
    legacy = tf + ".legacy"
    with open(legacy, "w", encoding="utf-8") as f:
        json.dump({base_key: {"token": "0" * 64, "user": a_name, "savedAt": 1}}, f)
    rc, j, _o, _e = jz(base, legacy, "whoami", expect_rc=3)
    moved = read_store(legacy)
    check(list(moved) == ["%s|%s" % (base_key, a_name)],
          "旧 key `base` -> 自动迁移成 `base|%s`" % a_name)
    check("401" in ((j or {}).get("error") or ""), "迁移后照常探活(假 token -> 401, 不是崩)")
    try:
        os.remove(legacy)
    except OSError:
        pass

    # ---- 8. 角色边界(可选) ----
    if with_member:
        log("\n[多用户 8] 角色边界: 邀请注册一个 member 账号")
        rc, j, _o, _e = jz(base, tf, "admin", "invite-create", "--limit", "1",
                           "--user", a_name, "--password", dict(accounts)[a_name])
        code = (j or {}).get("code") or ""
        check(bool(code), "admin invite-create -> 拿到邀请码")
        if code:
            m_name = "probe_member_%d" % (int(time.time()) % 100000)
            m_pw = "probe-pass-123"
            pfile = tf + ".probe"
            # 公开接口: /api/auth/register 不需要会话 -> 走 raw(raw 不做会话前置检查)
            rc, j, _o, _e = jz(base, tf, "raw", "POST", "/api/auth/register",
                               "--token-file", pfile,
                               "--body", json.dumps({"code": code, "name": m_name,
                                                     "password": m_pw}))
            body = (j or {}).get("body") or {}
            check(rc == 0 and body.get("role") == "member",
                  "raw /api/auth/register(不需要会话) -> %s (role=%s)"
                  % (m_name, body.get("role")))
            rc, j, _o, _e = jz(base, pfile, "login", "--user", m_name, "--password", m_pw)
            check(bool(j and j.get("ok")), "member 登录成功")
            rc, j, _o, _e = jz(base, pfile, "status", "--user", m_name, expect_rc=1)
            check(bool(j and j.get("httpStatus") == 403),
                  "member 调管理台接口 /api/status -> 403(不是 401, 不是 200)")
            rc, j, _o, _e = jz(base, pfile, "tasks", "--user", m_name, expect_rc=1)
            check(bool(j and j.get("httpStatus") == 403), "member 调 /api/tasks -> 403")
            rc, j, _o, _e = jz(base, pfile, "chat", "channels", "--user", m_name)
            check(bool(j and isinstance(j, dict) and "spaces" in j),
                  "member 调白名单接口 /api/channels -> 200")
            # member 的 token 与别人的是两份, 没互相覆盖
            pstore = read_store(pfile)
            check(len(pstore) == 1 and list(pstore)[0].endswith("|" + m_name),
                  "member 的 token 单独一条(没有覆盖别人的)")

    for suffix in ("", ".probe", ".legacy"):
        try:
            os.remove(tf + suffix)
        except OSError:
            pass


# ===========================================================================
# 功能/会话那一套(必须自带 server: 要起 cli、跑真任务)
# ===========================================================================
def suite_functional(base: str, token_file: str, tmp: str, agent_id: str,
                     cli_cfg: str, procs: list) -> None:
    log("\n" + "=" * 70)
    log("功能/会话自检: " + base)

    # ---- 1. 无会话: 不登录的命令应当干净失败(退出码 3) ----
    log("\n[1] 没有会话时的行为")
    rc, j, _o, _e = jz(base, token_file, "status", expect_rc=3)
    check(bool(j and j.get("ok") is False and j.get("error")),
          "无 token: 一行 JSON 报错(退出码 3)")

    # ---- 2. 登录 + token 落盘 ----
    log("\n[2] login 与 token 落盘")
    rc, j, _o, _e = jz(base, token_file, "login", "--user", ADMIN_NAME,
                       "--password", ADMIN_PASSWORD)
    check(bool(j and j.get("ok") and j.get("role") == "superadmin"), "login 成功且 role=superadmin")
    check(os.path.isfile(token_file), "token 落盘到 " + token_file)
    first_token = token_of(token_file, base, ADMIN_NAME)
    check(len(first_token) > 20, "落盘的 token 非空(len=%d)" % len(first_token))
    # 已有会话时再 login: 不重登(不顶号)
    rc, j, _o, _e = jz(base, token_file, "login", "--user", ADMIN_NAME,
                       "--password", ADMIN_PASSWORD)
    check(bool(j and j.get("alreadyLoggedIn") is True), "再 login 复用会话(alreadyLoggedIn=true)")
    # 不带账号密码, 纯靠 token 文件也能干活
    rc, j, _o, _e = jz(base, token_file, "whoami")
    check(bool(j and j.get("name") == ADMIN_NAME), "仅凭 token 文件 whoami 通过(不重登)")

    # ---- 3. 注册 cli 并起 cli ----
    log("\n[3] 用 admin 接口注册 cli + 起 cli")
    cli_token = "jzcli-" + os.urandom(8).hex()
    rc, j, _o, _e = jz(base, token_file, "admin", "cli-register", "--id", agent_id,
                       "--name", "cli-a", "--cli-token", cli_token)
    check(bool(j and (j.get("token") or "") == cli_token), "admin cli-register 返回该 token")
    cfg = json.load(open(cli_cfg, encoding="utf-8"))
    cfg.setdefault("server", {})["token"] = cli_token
    write_json(cli_cfg, cfg)
    procs.append(start_proc(os.path.join(BIN, "agent_cli.exe"), cli_cfg,
                            os.path.join(tmp, "logs", "cli.out.txt"), BIN))
    rc, j, _o, _e = jz(base, token_file, "wait-online", agent_id, "--timeout", "30",
                       timeout=60.0)
    check(bool(j and j.get("online")), "wait-online: cli 上线")

    # ---- 4. 台账/卡片 ----
    log("\n[4] status / agents / card")
    rc, j, _o, _e = jz(base, token_file, "status")
    check(bool(j and j.get("online") and j["online"][0]["agentId"] == agent_id),
          "status 精简视图里有 online 的 cli")
    check(bool(j and j.get("hub", {}).get("listening") is True), "status: hub.listening=true")
    rc, j, _o, _e = jz(base, token_file, "card", agent_id)
    check(bool(j and j.get("metadata", {}).get("online") is True), "card: metadata.online=true")
    rc, j, _o, _e = jz(base, token_file, "agents")
    check(bool(j and isinstance(j.get("online"), list)), "agents 返回结构正常")

    # ---- 5. 提交任务(阻塞到终态) ----
    log("\n[5] submit(阻塞) -> 终态")
    rc, j, _o, _e = jz(base, token_file, "submit", agent_id,
                       "jzcli 测试: 说一句「任务已成功」", "--events", "3", timeout=180.0)
    check(bool(j and j.get("state") == "TASK_STATE_COMPLETED"), "阻塞 submit 到 COMPLETED")
    check(bool(j and DEFAULT_REPLY in (j.get("reply") or "")), "reply 字段带回了模型答复")
    check(bool(j and j.get("eventsTotal", 0) > 0 and j.get("events")), "--events 带回了事件摘要")
    check(bool(j and j.get("costMs") is not None), "costMs 有值")
    blocked_id = (j or {}).get("id")

    # ---- 6. 异步提交 + 轮询 + SSE watch ----
    log("\n[6] submit --async / task / tasks / watch(SSE)")
    rc, j, _o, _e = jz(base, token_file, "submit", agent_id, "jzcli 异步任务", "--async",
                       "--context-id", "ctx-jzcli-test", timeout=60.0)
    async_id = (j or {}).get("id")
    check(bool(async_id) and (j or {}).get("state") in
          ("TASK_STATE_SUBMITTED", "TASK_STATE_WORKING"), "--async 立刻返回 taskId/进行中态")
    rc, j, text, _e = jz(base, token_file, "watch", async_id, timeout=90.0)
    check(bool(j and j.get("finalState") == "TASK_STATE_COMPLETED"), "watch(SSE) 跟到终态")
    check("\n{" in text, "watch 逐帧输出在前、汇总 JSON 在最后一行")
    rc, j, _o, _e = jz(base, token_file, "task", async_id)
    check(bool(j and j.get("state") == "TASK_STATE_COMPLETED" and j.get("id") == async_id),
          "task 详情(精简视图)一致")
    rc, j, _o, _e = jz(base, token_file, "tasks", "--context-id", "ctx-jzcli-test")
    check(bool(j and j.get("count") == 1 and j["tasks"][0]["id"] == async_id),
          "tasks --context-id 过滤生效")
    rc, j, _o, _e = jz(base, token_file, "events", async_id)
    check(bool(j and isinstance(j, dict)), "events 分页接口可调")

    # ---- 7. 原始接口逃生口 ----
    log("\n[7] raw(逃生口)")
    rc, j, _o, _e = jz(base, token_file, "raw", "GET", "/api/status")
    check(bool(j and j.get("status") == 200 and isinstance(j.get("body"), dict)),
          "raw GET /api/status 200")
    rc, j, _o, _e = jz(base, token_file, "raw", "GET", "/api/tasks/detail",
                       "--query", "id=nope-nope", expect_rc=1)
    check(bool(j and j.get("status") == 404), "raw 404 也回一行 JSON(退出码 1)")
    rc, j, _o, _e = jz(base, token_file, "task", "nope-nope", expect_rc=1)
    check(bool(j and j.get("httpStatus") == 404), "task 不存在: ApiError 转成一行 JSON")

    # ---- 8. 其它 read 面 ----
    log("\n[8] logs / fs / knowledge / chat / admin")
    rc, j, _o, _e = jz(base, token_file, "logs", "agent_cli", "--lines", "5")
    check(bool(j and "text" in j), "logs 返回日志尾部")
    rc, j, _o, _e = jz(base, token_file, "fs", "ls")
    check(bool(j is not None), "fs ls 可调")
    rc, j, _o, _e = jz(base, token_file, "knowledge", "add", "--title", "jzcli",
                       "--body", "jzcli 写入的一条")
    check(bool(j and (j.get("id") is not None or j.get("ok") is not None)), "knowledge add 可调")
    rc, j, _o, _e = jz(base, token_file, "chat", "channels")
    check(bool(j and isinstance(j, dict)), "chat channels 可调")
    rc, j, _o, _e = jz(base, token_file, "admin", "users")
    check(bool(j and isinstance(j, dict)), "admin users 可调")
    rc, j, _o, _e = jz(base, token_file, "admin", "clis")
    check(bool(j and isinstance(j, dict)), "admin clis 可调")

    # ---- 9. 顶号 -> 自动重新登录 ----
    log("\n[9] 单会话顶号 -> 自动重新登录")
    old = token_of(token_file, base, ADMIN_NAME)
    other_file = os.path.join(tmp, "other.json")
    rc, j, _o, _e = jz(base, other_file, "login", "--user", ADMIN_NAME,
                       "--password", ADMIN_PASSWORD)      # 模拟"网页端登录把脚本顶掉"
    new = token_of(other_file, base, ADMIN_NAME)
    check(new != old, "第二次登录确实换了 token")
    # 旧 token 现在 401: 没给账号密码 -> 干净报错(退出码 3)
    rc, j, _o, _e = jz(base, token_file, "whoami", expect_rc=3)
    check(bool(j and j.get("ok") is False and "401" in (j.get("error") or "")),
          "旧 token 被顶号: 报 401 且不自作主张登录")
    # 给了账号密码 -> 自动重新登录并把新 token 落盘
    rc, j, _o, _e = jz(base, token_file, "whoami", "--user", ADMIN_NAME,
                       "--password", ADMIN_PASSWORD)
    check(bool(j and j.get("name") == ADMIN_NAME), "带账号密码时自动重登成功")
    cur = token_of(token_file, base, ADMIN_NAME)
    check(cur != old and len(cur) > 20, "自动重登后 token 文件已换成新会话")
    rc, j, _o, _e = jz(base, token_file, "whoami")
    check(bool(j and j.get("name") == ADMIN_NAME), "新 token 能直接用(后续命令不再登录)")

    # ---- 10. 取消 & 删除 ----
    log("\n[10] cancel / delete-tasks")
    # 服务端语义: 只有**正在跑**的任务能取消, 已终态的回 404 -> 包装转成一行 JSON(rc=1)
    rc, j, _o, _e = jz(base, token_file, "cancel", blocked_id, expect_rc=1)
    check(bool(j and j.get("httpStatus") == 404), "已终态任务 cancel -> 404 一行 JSON")
    rc, j, _o, _e = jz(base, token_file, "delete-tasks", blocked_id)
    check(j is not None, "delete-tasks 有回包")
    rc, j, _o, _e = jz(base, token_file, "task", blocked_id, expect_rc=1)
    check(bool(j and j.get("httpStatus") == 404), "删掉之后 task 详情 404")


# ===========================================================================
# 自带 server: 起 server(+cli), 造 N 个账号
# ===========================================================================
def make_accounts(base: str, tf: str, admin_user: str, admin_pw: str, count: int) -> list:
    """用邀请码在**自己的**测试 server 上造 count 个额外账号, 提到 admin 角色。

    为什么要走邀请码: 服务端只有一条建号路径(管理员发邀请 -> 用户自己注册),
    没有"直接建用户"的接口(见 onApiAdminUsers 的 405)。
    """
    out = [(admin_user, admin_pw)]
    for i in range(count):
        name = "jzcli_u%d" % (i + 1)
        pw = "jzcli-pass-%d" % (i + 1)
        rc, j, _o, _e = jz(base, tf, "admin", "invite-create", "--limit", "1",
                           "--user", admin_user, "--password", admin_pw)
        code = (j or {}).get("code") or ""
        if not code:
            raise SystemExit("造账号失败: invite-create 没拿到邀请码: %s" % (j,))
        rc, j, _o, _e = jz(base, tf, "raw", "POST", "/api/auth/register",
                           "--body", json.dumps({"code": code, "name": name, "password": pw}))
        body = (j or {}).get("body") or {}
        uid = body.get("id") or ""
        if not uid:
            raise SystemExit("造账号失败: register %s: %s" % (name, j))
        # 提到 admin(否则它调不了 /api/status 那类管理台接口)
        rc, j, _o, _e = jz(base, tf, "raw", "POST", "/api/admin/user/update",
                           "--user", admin_user, "--password", admin_pw,
                           "--body", json.dumps({"id": uid, "role": "admin"}))
        if (j or {}).get("status") != 200:
            raise SystemExit("造账号失败: 提权 %s: %s" % (name, j))
        out.append((name, pw))
    return out


BIN = ""          # agent_cli 所在目录(功能套件起 cli 子进程时用)


def main(argv=None) -> int:
    global BIN
    ap = argparse.ArgumentParser(
        description="jzcli 自检: 功能/会话 + 多用户(一个文件两套)",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="自带 server: --agent-cli X --agent-server Y   |   打真服务: --base http://h:p")
    ap.add_argument("--agent-cli", default="")
    ap.add_argument("--agent-server", default="")
    ap.add_argument("--base", default=os.environ.get("JZ_BASE", ""),
                    help="已存在的 server 地址: 给它就只跑多用户(不去起进程)")
    ap.add_argument("--suite", choices=["all", "functional", "multiuser"], default="all")
    ap.add_argument("--account", action="append", default=[],
                    help="打真服务时用: name:password, 可多次")
    ap.add_argument("--accounts-file", default=LOCAL_JSON,
                    help="打真服务时不给 --account 就从这里读 admin + extraAdmins")
    ap.add_argument("--skip-admin", action="store_true",
                    help="打真服务时跳过 superadmin(admin) —— 别去顶网页端在用的那个")
    ap.add_argument("--with-member", action="store_true",
                    help="多用户套件里再加一条角色边界用例(邀请注册一个 member)")
    ap.add_argument("--extra-accounts", type=int, default=3,
                    help="自带 server 模式下额外造几个账号(默认 3, 便于顺带验多用户)")
    ap.add_argument("--tmp", default="")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args(argv)

    if not os.path.isfile(JZCLI):
        raise SystemExit("没有 jzcli.py: " + JZCLI)

    # ------------------------------------------------------------------ B) 打真服务
    if args.base:
        if args.suite == "functional":
            raise SystemExit("--base 只能跑多用户套件(功能套件要自己起 server/cli)")
        accounts = []
        for a in args.account:
            name, _, pw = a.partition(":")
            if name and pw:
                accounts.append((name, pw))
        if not accounts:
            if not os.path.isfile(args.accounts_file):
                raise SystemExit("没有账号: 给 --account name:password, 或让 --accounts-file 可读")
            with open(args.accounts_file, encoding="utf-8") as f:
                c = json.load(f)
            adm = c.get("admin") or {}
            if adm.get("name") and adm.get("password"):
                accounts.append((adm["name"], adm["password"]))
            for a in c.get("extraAdmins") or []:
                if a.get("name") and a.get("password"):
                    accounts.append((a["name"], a["password"]))
        if args.skip_admin:
            accounts = [x for x in accounts if x[0] != "admin"]
        tf = os.path.join(os.environ.get("TEMP", HERE), "jzcli_multiuser_session.json")
        log("server: " + args.base)
        suite_multiuser(args.base, tf, accounts, with_member=args.with_member)
        log("\n===== 自检结果: %s =====" % ("全部通过" if not FAILS
                                           else "失败 %d 项" % len(FAILS)))
        for f in FAILS:
            log("  FAIL " + f)
        return 1 if FAILS else 0

    # ------------------------------------------------------------------ A) 自带 server
    if not (args.agent_cli and args.agent_server):
        raise SystemExit("要么给 --agent-cli + --agent-server(自带 server), 要么给 --base(打真服务)")
    agent_cli = os.path.abspath(args.agent_cli)
    agent_server = os.path.abspath(args.agent_server)
    for path, name in ((agent_cli, "agent_cli"), (agent_server, "agent_cli_server")):
        if not os.path.isfile(path):
            raise SystemExit("没有 %s: %s" % (name, path))
    BIN = os.path.dirname(agent_cli)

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
    procs: list = []
    try:
        procs.append(start_proc(agent_server, cfg_server,
                                os.path.join(logs_dir, "server.out.txt"), BIN))
        if not (wait_tcp(port_http, 20) and wait_tcp(port_hub, 20)):
            log("FAIL: server 没起来")
            return 1
        log("server 已起来: " + base)

        if args.suite in ("all", "functional"):
            suite_functional(base, token_file, tmp, agent_id, cfg_cli, procs)
        if args.suite in ("all", "multiuser"):
            # 账号: 管理员 + 自己造的几个(造出来是 member, 提权成 admin 后进多用户套件)
            accounts = make_accounts(base, token_file, ADMIN_NAME, ADMIN_PASSWORD,
                                     max(1, args.extra_accounts))
            suite_multiuser(base, os.path.join(tmp, "multi_session.json"), accounts,
                            with_member=args.with_member)

        log("\n===== 自检结果: %s =====" % ("全部通过" if not FAILS
                                           else "失败 %d 项" % len(FAILS)))
        for f in FAILS:
            log("  FAIL " + f)
        return 1 if FAILS else 0
    finally:
        if not args.keep:
            kill_all(procs)
        llm.shutdown()


if __name__ == "__main__":
    sys.exit(main())
