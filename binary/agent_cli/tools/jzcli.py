#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_cli_server 的**命令行包装**(给大模型/脚本用的单个可执行入口)。

为什么要有它:
    sim_client.py 是「全部 /api/* 的路由表 + 最小 HTTP 客户端」, 但它是库: 要写 Python 才能用。
    大模型测试服务时最顺手的形态是「一条命令 -> 一行 JSON」, 于是这里把 sim_client 的协程接口
    按**子命令**暴露出来, 并且把会话 token 落盘复用。

会话(这是本工具存在的第二个理由):
    服务端是 **单会话**模型 —— 同一个账号每登录一次就把上一次的 token 顶掉
    (见 JZAgentChatStore::createSession 的 deleteSessionsOfUser / JZTaskService 的 401 reason=revoked)。
    所以"每次调用都 login 一次"会把网页端和其它脚本一起踢下线。本工具的做法:
      1. token 落在 --token-file(默认 ~/.jz_cli/session.json), 下次直接用;
      2. 用之前先 GET /api/auth/me 探活: 只有 401 才重新登录;
      3. 从缓存读出来的 token 走 X-JZ-Token 头(与服务端 cookie jz_user 是同一条通道的等价物)。
    想强制换新会话: jzcli login --force  (⚠ 这会顶掉该账号的其它会话)。

用法(见 --help / <命令> --help):
    python jzcli.py status                        # 台账: hub / online / known
    python jzcli.py submit a1 "把 A 拷到 B"        # 阻塞到终态, 打印精简结果
    python jzcli.py submit a1 "..." --async        # 立刻回 taskId
    python jzcli.py task t123 --events 10          # 任务详情(rd 消息/产物/事件类型)
    python jzcli.py watch t123                     # SSE 订阅到终态, 逐帧打状态
    python jzcli.py raw GET /api/agents            # 任意接口(逃生口)
    python jzcli.py raw POST /api/tasks/cancel --query id=t123

连接与账号来源(优先级从高到低):
    --base  >  环境变量 JZ_BASE          > http://127.0.0.1:8088
    --token >  环境变量 JZ_TOKEN         > token 文件
    --user  >  环境变量 JZ_USER          > token 文件里记的上次用户名
    --password > 环境变量 JZ_PASSWORD    (登录才需要)
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "test"))

import sim_client  # noqa: E402  (路径 / 参数名只在它那里出现一次, 这里不重复拼 URL)

DEFAULT_BASE = "http://127.0.0.1:8088"
WORKING_STATES = ("TASK_STATE_SUBMITTED", "TASK_STATE_WORKING",
                  "TASK_STATE_INPUT_REQUIRED", "TASK_STATE_AUTH_REQUIRED")


# ---------------------------------------------------------------------------
# 输出
# ---------------------------------------------------------------------------
class Out:
    """所有命令的出口: 一条命令 -> 一行(或缩进)JSON, 便于大模型/管道消费。

    ⚠ 输出**必须是能 json.loads 的整份 JSON**: 所以长度控制不能像以前那样把字符串从中间
      砍断(那会得到半个对象)。这里做**结构化收缩** —— 递归截短长字符串叶子, 结构不变。
    """

    def __init__(self, pretty: bool = False, full: bool = False, max_chars: int = 4000):
        self.pretty = pretty
        self.full = full
        self.max_chars = max_chars

    def _dumps(self, value) -> str:
        return json.dumps(value, ensure_ascii=False, indent=2 if self.pretty else None,
                          default=str)

    @staticmethod
    def _shrink(value, limit: int, _depth: int = 0):
        """递归截短长字符串叶子(结构/键都不动)。"""
        if _depth > 12:
            return value
        if isinstance(value, str):
            return value if len(value) <= limit else value[:limit] + "…[截断]"
        if isinstance(value, list):
            return [Out._shrink(v, limit, _depth + 1) for v in value]
        if isinstance(value, dict):
            return {k: Out._shrink(v, limit, _depth + 1) for k, v in value.items()}
        return value

    def emit(self, value):
        text = self._dumps(value)
        if not self.full and len(text) > self.max_chars:
            for limit in (2000, 800, 400, 200, 100, 50):
                cand = self._dumps(self._shrink(value, limit))
                if len(cand) <= self.max_chars:
                    text = cand
                    break
            else:
                text = self._dumps(self._shrink(value, 50))
            if len(text) > self.max_chars:
                # 结构本身就大(数组项太多): 只留摘要, 但仍保证是合法 JSON
                text = self._dumps({"_truncated": True, "_chars": len(self._dumps(value)),
                                    "_preview": text[:max(0, self.max_chars - 200)]})
        sys.stdout.write(text + "\n")
        sys.stdout.flush()


def _short(obj, limit: int = 300) -> str:
    try:
        s = obj if isinstance(obj, str) else json.dumps(obj, ensure_ascii=False)
    except Exception:                                       # noqa: BLE001
        s = str(obj)
    return s if len(s) <= limit else s[:limit] + "…"


# ---------------------------------------------------------------------------
# 会话: token 文件 + me 探活
# ---------------------------------------------------------------------------
def token_file_path(path: str = "") -> str:
    if path:
        return os.path.abspath(path)
    env = os.environ.get("JZ_TOKEN_FILE", "")
    if env:
        return os.path.abspath(env)
    return os.path.join(os.path.expanduser("~"), ".jz_cli", "session.json")


def _read_store(path: str) -> dict:
    try:
        with open(path, encoding="utf-8") as f:
            v = json.load(f)
        return v if isinstance(v, dict) else {}
    except Exception:                                       # noqa: BLE001
        return {}


def _write_store(path: str, store: dict) -> None:
    try:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            json.dump(store, f, ensure_ascii=False, indent=2)
        try:
            os.chmod(path, 0o600)      # Windows 上基本无效, POSIX 上必须
        except Exception:                                   # noqa: BLE001
            pass
    except Exception as e:                                  # noqa: BLE001
        sys.stderr.write("警告: token 文件写不了(%s): %r\n" % (path, e))


def store_key(base: str, user: str) -> str:
    """一个 token 的身份维度 = (base, user)。

    ⚠ 只按 base 存会导致**多用户串号**: 登录 admin3 会覆盖掉 admin2 的 token, 之后再带
      `--user admin2` 调用就会被静默地当成 admin3 操作(权限/数据全错, 而且看不出来)。
      所以每个 (server, 账号) 各存一条。
    """
    return "%s|%s" % (base.rstrip("/"), user or "")


def _migrate_legacy(store: dict, base: str) -> bool:
    """旧格式(只按 base 存一条: `{base: {token,user}}`) -> 新格式 `{base|user: {...}}`。

    不迁移的话, 升级后所有人的 token 都"找不到", 得重新登录(还会顶掉自己的其它客户端)。
    只在这个 base 上**还没有**任何新格式条目时才搬(避免覆盖已经分账号存好的数据)。
    """
    if any(k.startswith(base + "|") for k in store):
        return False
    old = store.get(base)
    if not isinstance(old, dict) or not old.get("token"):
        return False
    user = old.get("user", "")
    store.pop(base, None)
    if not user:
        return False        # 连是谁的都不知道: 丢掉, 让它重新登录
    store[store_key(base, user)] = {"token": old["token"], "user": user,
                                    "savedAt": old.get("savedAt", 0)}
    return True


class Session:
    """一台 server + 一个账号的一条会话(token 缓存 + 探活 + 必要时登录)。"""

    def __init__(self, base: str, user: str = "", password: str = "", token: str = "",
                 token_path: str = "", timeout: float = 30.0, no_login: bool = False):
        self.base = base.rstrip("/")
        self.timeout = timeout
        self.no_login = no_login
        self.token_path = token_file_path(token_path)
        self.store = _read_store(self.token_path)
        if _migrate_legacy(self.store, self.base):        # 旧格式 -> base|user 格式
            _write_store(self.token_path, self.store)
        self.user = user or os.environ.get("JZ_USER", "")
        self.password = password or os.environ.get("JZ_PASSWORD", "")
        self.logged_in_now = False
        self.identity_mismatch = ""
        want_token = token or os.environ.get("JZ_TOKEN", "")
        self.token = ""
        if want_token:
            # 显式给的 token: 用它; 但 --user 也给了的话, 探活时校验身份一致(见 ensure)
            self.token = want_token
        else:
            entry = self._lookup(self.user)          # {} = 没有这个账号的缓存
            if entry.get("token"):
                self.token = entry["token"]
                self.user = self.user or entry.get("user", "")
            elif not self.user:
                # 没指定账号: 只有恰好存了一个账号时才能直接用它(多账号时必须显式 --user)
                users = self._stored_users()
                if len(users) == 1:
                    self.token = self._entry(users[0]).get("token", "")
                    self.user = users[0]
        self.client = sim_client.sync_client(self.base, timeout=timeout)
        self.client.token = self.token

    # ---- 存储 ----
    def _entry(self, user: str) -> dict:
        v = self.store.get(store_key(self.base, user))
        return v if isinstance(v, dict) else {}

    def _lookup(self, user: str) -> dict:
        return self._entry(user) if user else {}

    def _stored_users(self) -> list:
        out = []
        for k, v in self.store.items():
            if not isinstance(v, dict):
                continue
            b, _, u = k.partition("|")
            if b == self.base and u:
                out.append(u)
        return out

    def save(self) -> None:
        if not self.token or not self.user:
            return
        self.store[store_key(self.base, self.user)] = {
            "token": self.token, "user": self.user, "savedAt": int(time.time())}
        _write_store(self.token_path, self.store)

    def clear(self) -> None:
        if self.user:
            self.store.pop(store_key(self.base, self.user), None)
        _write_store(self.token_path, self.store)
        self.token = ""
        self.client.token = ""

    # ---- 确保可用会话 ----
    def ensure(self) -> dict:
        """返回 {'ok':bool, 'relogin':bool, 'me':..., 'error':...}。401 才重新登录。

        ⚠ 多用户防护: token 是**某个账号的**。如果 --user 指名的账号和 token 的主人不是
          同一个人, 必须报错而不是照常发请求 —— 否则就是静默串号(用 A 的权限干 B 的事)。
        """
        if self.token:
            try:
                me = self.client.me()
                who = me.get("name") or ""
                if self.user and who and who != self.user:
                    return {"ok": False, "relogin": False,
                            "error": "token 属于账号 %r, 与 --user %r 不一致: 拒绝用错身份发请求"
                                     "(要切账号请先 login 或 --token)" % (who, self.user)}
                self.user = self.user or who
                return {"ok": True, "relogin": False, "me": me}
            except sim_client.ApiError as e:
                if e.status != 401:
                    raise
                # 会话被顶号/退出/改密 -> 只能重新登录
                if self.no_login or not (self.user and self.password):
                    return {"ok": False, "relogin": False, "error": "会话已失效(401 %s), "
                            "需要重新登录: 用 --user/--password 或 JZ_USER/JZ_PASSWORD"
                            % _short(e.body, 200)}
            except sim_client.HttpError as e:
                return {"ok": False, "relogin": False,
                        "error": "连不上 %s: %s" % (self.base, e.message)}
        if self.no_login:
            return {"ok": False, "relogin": False, "error": "没有可用会话, 且 --no-login 禁止登录"}
        users = self._stored_users()
        if not self.user and len(users) > 1:
            return {"ok": False, "relogin": False,
                    "error": "该 server 存了 %d 个账号的 token(%s): 请用 --user 指定用哪个"
                             % (len(users), ", ".join(sorted(users)[:8]))}
        if not (self.user and self.password):
            return {"ok": False, "relogin": False,
                    "error": "没有会话且没给账号密码(--user/--password 或 JZ_USER/JZ_PASSWORD)"}
        j = self.client.login(self.user, self.password)
        self.token = self.client.token
        self.logged_in_now = True
        self.save()
        return {"ok": True, "relogin": True, "me": j}


# ---------------------------------------------------------------------------
# 任务结果的精简视图(大模型要的是"状态 + 结论", 不是几 MB 的原始事件流)
# ---------------------------------------------------------------------------
def summarize_task(task: dict, event_limit: int = 0) -> dict:
    t = task if isinstance(task, dict) else {}
    st = t.get("status") or {}
    meta = t.get("metadata") or {}
    arts, reply = [], ""
    for a in t.get("artifacts") or []:
        if not isinstance(a, dict):
            continue
        text = "".join((p or {}).get("text", "") for p in (a.get("parts") or []))
        arts.append({"id": a.get("artifactId"), "name": a.get("name"), "text": text})
        if a.get("artifactId") == "reply":      # A2A: 模型答复放 artifact, 不放 status.message
            reply = text
    if not reply:
        reply = sim_client.status_text(t)       # error 任务: status.message 里才有东西
    out = {
        "id": t.get("id"),
        "contextId": t.get("contextId"),
        "state": sim_client.task_state(t),
        "agentId": meta.get("agentId"),
        "prompt": meta.get("prompt") or meta.get("firstPrompt"),
        "rounds": meta.get("rounds"),
        "costMs": meta.get("costMs"),
        "reply": reply,
        "artifacts": arts,
    }
    if st.get("message"):
        out["statusText"] = "".join((p or {}).get("text", "")
                                   for p in ((st.get("message") or {}).get("parts") or []))
    if meta.get("error"):
        out["error"] = meta["error"]
    if meta.get("usage"):
        out["usage"] = meta["usage"]
    # 历史里 role=error 的那条就是失败原因(任务状态兜底)
    errs = []
    for m in t.get("history") or []:
        if isinstance(m, dict) and m.get("role") == "error":
            errs.append(m.get("error") or "".join((p or {}).get("text", "")
                                                 for p in (m.get("parts") or [])))
    if errs:
        out["historyErrors"] = errs
    events = meta.get("events") or []
    out["eventsTotal"] = meta.get("eventsTotal", len(events))
    if event_limit:
        picked = []
        for raw in events[-event_limit:]:
            try:
                ev = raw if isinstance(raw, dict) else json.loads(raw)
            except Exception:                               # noqa: BLE001
                picked.append({"raw": _short(raw, 200)})
                continue
            if ev.get("type") == "system_prompt":
                continue        # 整份系统提示词几千字, 对"这轮怎么了"没有信息量
            item = {"type": ev.get("type"), "at": ev.get("at")}
            d = ev.get("data")
            if isinstance(d, dict):
                for k in ("name", "ok", "exit", "error", "tool"):
                    if k in d:
                        item[k] = d[k]
                for k in ("text", "result", "output", "content", "args"):
                    if isinstance(d.get(k), str):
                        item[k] = _short(d[k], 400)
            elif isinstance(d, str):
                item["data"] = _short(d, 200)
            picked.append(item)
        out["events"] = picked
    return out


def summarize_tasks(payload: dict) -> dict:
    rows = []
    for t in (payload or {}).get("tasks") or []:
        meta = (t or {}).get("metadata") or {}
        rows.append({"id": t.get("id"), "state": sim_client.task_state(t),
                     "agentId": meta.get("agentId"),
                     "prompt": _short(meta.get("firstPrompt") or meta.get("prompt") or "", 120),
                     "rounds": meta.get("rounds"), "costMs": meta.get("costMs"),
                     "endMs": meta.get("endMs")})
    return {"totalSize": (payload or {}).get("totalSize"), "count": len(rows), "tasks": rows}


def summarize_status(st: dict) -> dict:
    s = st if isinstance(st, dict) else {}
    return {
        "hub": {"listening": (s.get("hub") or {}).get("listening"),
                "port": (s.get("hub") or {}).get("port")},
        "http": {"port": (s.get("http") or {}).get("port")},
        "uptimeMs": s.get("uptimeMs"),
        "online": [{"agentId": a.get("agentId"), "name": a.get("name"),
                    "busy": a.get("busy"), "taskId": a.get("taskId"),
                    "modelName": a.get("modelName"),
                    "nodes": [{"name": n.get("name"), "online": n.get("online")}
                              for n in (a.get("nodes") or [])]}
                   for a in (s.get("online") or [])],
        "known": [{"agentId": a.get("agentId"), "enabled": a.get("enabled"),
                   "online": a.get("online"), "connects": a.get("connects")}
                  for a in (s.get("known") or [])],
        "localAgents": [{"name": a.get("name"), "state": a.get("state")}
                        for a in (s.get("agents") or [])],
    }


# ---------------------------------------------------------------------------
# 子命令
# ---------------------------------------------------------------------------
def cmd_login(sess: Session, a, out: Out) -> int:
    """登录某个账号(按 (base,user) 各存一条 token)。

    · 该账号已有有效会话 -> 不重登(避免顶掉它自己的其它客户端), 回 alreadyLoggedIn
    · --user 指的是**另一个**账号 -> 给那个账号单独登录(不是复用别人的 token)
    """
    if not a.force and sess.token:
        r = sess.ensure()
        if r["ok"] and not r["relogin"]:
            me = r["me"] or {}
            sess.user = me.get("name") or sess.user
            out.emit({"ok": True, "alreadyLoggedIn": True, "user": me.get("name"),
                      "role": me.get("role"), "tokenFile": sess.token_path,
                      "note": "已有有效会话, 未重新登录(避免顶掉其它客户端); "
                              "要强制换新会话用 login --force"})
            return 0
        # 身份不一致 = 要换账号: 往下走正常登录
    if not (sess.user and sess.password):
        out.emit({"ok": False, "error": "需要 --user 与 --password(或 JZ_USER/JZ_PASSWORD)"})
        return 2
    j = sess.client.login(sess.user, sess.password)
    sess.token = sess.client.token
    sess.user = j.get("name") or sess.user        # 落盘的 key 用服务端确认的账号名
    sess.save()
    out.emit({"ok": True, "alreadyLoggedIn": False, "user": j.get("name"), "role": j.get("role"),
              "tokenFile": sess.token_path, "tokenLen": len(sess.token or ""),
              "note": "单会话: 本次登录已顶掉**该账号**的其它会话(不影响别的账号)"})
    return 0


def cmd_logout(sess: Session, a, out: Out) -> int:
    try:
        j = sess.client.logout()
    except sim_client.ApiError as e:
        out.emit({"ok": False, "status": e.status, "error": e.body})
        return 1
    sess.clear()
    out.emit({"ok": True, "logout": j, "tokenFile": sess.token_path})
    return 0


def cmd_whoami(sess: Session, a, out: Out) -> int:
    me = sess.client.me()
    out.emit({"id": me.get("id"), "name": me.get("name"), "role": me.get("role"),
              "admin": me.get("admin"), "spaces": [s.get("name") for s in (me.get("spaces") or [])],
              "base": sess.base, "tokenFile": sess.token_path})
    return 0


def cmd_status(sess: Session, a, out: Out) -> int:
    st = sess.client.status()
    out.emit(st if a.full else summarize_status(st))
    return 0


def cmd_agents(sess: Session, a, out: Out) -> int:
    out.emit(sess.client.agents())
    return 0


def cmd_card(sess: Session, a, out: Out) -> int:
    out.emit(sess.client.agent_card(a.agent_id))
    return 0


def cmd_wait_online(sess: Session, a, out: Out) -> int:
    got = sess.client.wait_online(a.agent_id, timeout=a.timeout, require_nodes=a.nodes, poll=0.2)
    ok = bool(got) and "_last" not in got
    out.emit({"online": ok, "agent": got if ok else None})
    return 0 if ok else 1


def cmd_submit(sess: Session, a, out: Out) -> int:
    kw = {}
    if a.async_:
        kw["return_immediately"] = True
    for name, val in (("task_id", a.task_id), ("context_id", a.context_id),
                      ("root_dir", a.root_dir), ("model_name", a.model),
                      ("verify_mode", a.verify_mode), ("verify_prompt", a.verify_prompt),
                      ("max_rounds", a.max_rounds), ("max_verify_rounds", a.max_verify_rounds),
                      ("timeout_ms", a.task_timeout_ms), ("project", a.project),
                      ("channel_id", a.channel_id)):
        if val is not None:
            kw[name] = val
    kw["timeout"] = a.timeout
    t0 = time.time()
    task = sess.client.submit_task(a.agent_id, a.prompt, **kw)
    res = summarize_task(task, event_limit=a.events)
    res["tookMs"] = int((time.time() - t0) * 1000)
    if a.async_:
        res["hint"] = "任务在跑: 用 task <id> 轮询, 或 watch <id> 跟 SSE"
    else:
        res["hint"] = "终态: COMPLETED=成功 / FAILED=失败 / CANCELED=取消 / REJECTED=拒绝"
    out.emit(res)
    return 0 if res.get("state") in (None, "TASK_STATE_COMPLETED", "TASK_STATE_WORKING",
                                     "TASK_STATE_SUBMITTED") else 1


def cmd_task(sess: Session, a, out: Out) -> int:
    t = sess.client.task_detail(a.task_id)
    out.emit(t if a.full else summarize_task(t, event_limit=a.events))
    return 0


def cmd_tasks(sess: Session, a, out: Out) -> int:
    j = sess.client.list_tasks(agent_id=a.agent_id, state=a.state, context_id=a.context_id,
                              limit=a.limit)
    out.emit(j if a.full else summarize_tasks(j))
    return 0


def cmd_events(sess: Session, a, out: Out) -> int:
    out.emit(sess.client.task_events(a.task_id, after=a.after, limit=a.limit))
    return 0


def cmd_watch(sess: Session, a, out: Out) -> int:
    """SSE 订阅到终态: 默认只在**状态变化**时打一行(不po整份 Task)。

    ⚠ 真服务上一条任务的订阅流是几十上百帧: `task`(状态快照) 之外还有大量
      `status_update` / `artifact_update` 细帧。默认把它们滤掉(--verbose 才打),
      否则大模型看到的全是同一行的重复。
    """
    deadline = time.time() + a.timeout
    seen, printed, last_state, last_event = 0, 0, None, None
    sess.client.me()                          # 探活: 401 在这里就抛出来
    for ev in sess.client.iter_task_subscribe(a.task_id, slim=a.slim):
        seen += 1
        j = ev.json if isinstance(ev.json, dict) else {}
        state = (j.get("status") or {}).get("state") if not a.slim else j.get("state")
        interesting = (ev.event == "task") or (ev.event != last_event) or a.verbose
        if a.verbose or (interesting and state != last_state):
            line = {"event": ev.event, "state": state,
                    "eventSeq": (j.get("metadata") or {}).get("eventSeq", j.get("eventSeq"))}
            if a.verbose:
                line["data"] = _short(ev.data, 500)
            sys.stdout.write(json.dumps(line, ensure_ascii=False) + "\n")
            sys.stdout.flush()
            printed += 1
        last_state, last_event = state, ev.event
        if state and state not in WORKING_STATES:
            break
        if time.time() > deadline:
            break
    out.emit({"id": a.task_id, "frames": seen, "printed": printed, "finalState": last_state,
              "timedOut": bool(last_state in WORKING_STATES or last_state is None)})
    return 0


def cmd_cancel(sess: Session, a, out: Out) -> int:
    out.emit(sess.client.task_cancel(a.task_id))
    return 0


def cmd_interject(sess: Session, a, out: Out) -> int:
    out.emit(sess.client.task_interject(a.agent_id, a.task_id, a.text))
    return 0


def cmd_delete_tasks(sess: Session, a, out: Out) -> int:
    out.emit(sess.client.task_delete(a.task_ids))
    return 0


def cmd_logs(sess: Session, a, out: Out) -> int:
    text = sess.client.agent_logs(a.name, lines=a.lines)
    if a.full:
        out.emit({"name": a.name, "text": text})
    else:
        tail = [ln for ln in text.splitlines() if ln.strip()][-a.lines:]
        out.emit({"name": a.name, "lines": len(tail), "text": "\n".join(tail)})
    return 0


def cmd_fs(sess: Session, a, out: Out) -> int:
    if a.action == "ls":
        out.emit(sess.client.fs_list(a.agent_id, a.path))
    elif a.action == "cat":
        data = sess.client.fs_raw(a.path, agent_id=a.agent_id)
        text = data.decode("utf-8", "replace")
        out.emit({"path": a.path, "bytes": len(data), "text": text})
    elif a.action == "rm":
        out.emit(sess.client.fs_delete(a.root, a.path, a.agent_id))
    elif a.action == "mkdir":
        out.emit(sess.client.fs_create(a.root, a.path or "", a.name or "", kind="dir",
                                      agent_id=a.agent_id))
    else:
        out.emit({"ok": False, "error": "未知 fs 动作: %s" % a.action})
        return 2
    return 0


def cmd_knowledge(sess: Session, a, out: Out) -> int:
    if a.action == "list":
        out.emit(sess.client.knowledge_list())
    elif a.action == "search":
        out.emit(sess.client.knowledge_search(a.query, limit=a.limit))
    elif a.action == "add":
        out.emit(sess.client.knowledge_add(title=a.title, body=a.body, kind=a.kind))
    elif a.action == "fetch":
        out.emit(sess.client.knowledge_fetch(int(a.query), max_chars=a.limit))
    elif a.action == "delete":
        out.emit(sess.client.knowledge_delete(int(a.query)))
    else:
        out.emit({"ok": False, "error": "未知 knowledge 动作"})
        return 2
    return 0


def cmd_admin(sess: Session, a, out: Out) -> int:
    c = sess.client
    what = a.what
    if what == "users":
        out.emit(c.admin_users())
    elif what == "spaces":
        out.emit(c.admin_spaces())
    elif what == "clis":
        out.emit(c.admin_clis())
    elif what == "stats":
        out.emit(c.admin_stats(limit=a.limit, details=a.full))
    elif what == "chat-health":
        out.emit(c.admin_chat_health())
    elif what == "debug-task":
        out.emit(c.admin_debug_task(task_id=a.id, brief=not a.full))
    elif what == "cli-register":
        out.emit(c.admin_cli_register(a.id, a.name or a.id, a.cli_token))
    elif what == "cli-disable":
        out.emit(c.admin_cli_disable(a.id))
    elif what == "cli-enable":
        out.emit(c.admin_cli_enable(a.id))
    elif what == "cli-delete":
        out.emit(c.admin_cli_delete(a.id))
    elif what == "invites":
        out.emit(c.admin_invites())
    elif what == "invite-create":
        out.emit(c.admin_create_invite(a.limit or 7))
    else:
        out.emit({"ok": False, "error": "未知 admin 子项: %s" % what})
        return 2
    return 0


def cmd_chat(sess: Session, a, out: Out) -> int:
    c = sess.client
    if a.action == "channels":
        out.emit(c.channels())
    elif a.action == "messages":
        out.emit(c.messages(a.id, limit=a.limit))
    elif a.action == "send":
        out.emit(c.send_message(a.id, a.text))
    elif a.action == "create":
        out.emit(c.create_channel(a.name or ""))
    elif a.action == "interrupt":
        out.emit(c.chat_bot_interrupt(a.id, a.user_id, mode=a.mode or "stop", text=a.text or ""))
    else:
        out.emit({"ok": False, "error": "未知 chat 动作"})
        return 2
    return 0


def _fix_msys_path(path: str) -> str:
    """Git Bash(MSYS) 会把 `/api/xxx` 这种参数**自动改写成** `C:/Program Files/Git/api/xxx`。

    路径参数一律是 server 的绝对路径(`/api/...`), 所以这里把它还原回来 —— 否则
    `jzcli raw GET /api/status` 在 Git Bash 里必然失败, 且报错看着像服务端的问题。
    """
    if not path or path.startswith("/"):
        return path
    low = path.lower()
    for marker in ("/program files/git/", "/program files (x86)/git/", "/mingw64/", "/usr/"):
        i = low.find(marker)
        if i != -1:
            rest = path[i + len(marker):]
            return "/" + rest if marker.endswith("git/") or marker == "/usr/" else path
    return path


def cmd_raw(sess: Session, a, out: Out) -> int:
    """逃生口: 任意方法 + 路径(路径/参数名从 server 路由表抄)。"""
    path = _fix_msys_path(a.path)
    query = {}
    for item in a.query or []:
        k, _, v = item.partition("=")
        query[k] = v
    body = None
    if a.body:
        try:
            body = json.loads(a.body)
        except Exception as e:                              # noqa: BLE001
            out.emit({"ok": False, "error": "--body 不是合法 JSON: %r" % (e,)})
            return 2
    status, headers, data = sess.client.request(a.method.upper(), path, query=query or None,
                                                json_body=body, raw=True,
                                                raise_on_error=False,
                                                timeout=a.timeout)
    text = data.decode("utf-8", "replace") if data else ""
    parsed = None
    if text:
        try:
            parsed = json.loads(text)
        except Exception:                                   # noqa: BLE001
            parsed = text
    out.emit({"status": status, "body": parsed,
              "contentType": headers.get("content-type", "")})
    return 0 if status < 400 else 1


COMMANDS = {
    "login": cmd_login, "logout": cmd_logout, "whoami": cmd_whoami,
    "status": cmd_status, "agents": cmd_agents, "card": cmd_card,
    "wait-online": cmd_wait_online,
    "submit": cmd_submit, "task": cmd_task, "tasks": cmd_tasks, "events": cmd_events,
    "watch": cmd_watch, "cancel": cmd_cancel, "interject": cmd_interject,
    "delete-tasks": cmd_delete_tasks, "logs": cmd_logs,
    "fs": cmd_fs, "knowledge": cmd_knowledge, "admin": cmd_admin, "chat": cmd_chat,
    "raw": cmd_raw,
}


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        prog="jzcli", description="agent_cli_server 命令行包装(一行 JSON 输出, 会话 token 落盘复用)",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="子命令: " + ", ".join(sorted(COMMANDS)))
    ap.add_argument("--base", default=os.environ.get("JZ_BASE", DEFAULT_BASE),
                    help="server 地址(默认 %s, 或环境变量 JZ_BASE)" % DEFAULT_BASE)
    ap.add_argument("--user", default="", help="登录用户名(或 JZ_USER)")
    ap.add_argument("--password", default="", help="登录密码(或 JZ_PASSWORD)")
    ap.add_argument("--token", default="", help="直接用这个 token(或 JZ_TOKEN), 不登录")
    ap.add_argument("--token-file", default="", help="token 落盘路径(默认 ~/.jz_cli/session.json)")
    ap.add_argument("--http-timeout", dest="http_timeout", type=float, default=30.0,
                    help="单请求超时秒(默认 30; 与子命令的 --timeout 不是一回事)")
    ap.add_argument("--no-login", action="store_true", help="禁止自动登录(只读排查用)")
    ap.add_argument("--pretty", action="store_true", help="缩进输出")
    ap.add_argument("--full", action="store_true", help="不裁剪/不精简, 打原始 JSON")
    ap.add_argument("--max-chars", type=int, default=4000, help="输出字符上限(默认 4000)")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("login", help="登录(默认: 已有有效会话就不重登, 避免顶号)").add_argument(
        "--force", action="store_true", help="强制重新登录(⚠ 顶掉该账号其它会话)")
    sub.add_parser("logout", help="退出登录并清掉本地 token")
    sub.add_parser("whoami", help="当前会话是谁")
    sub.add_parser("status", help="台账: hub/online/known")
    sub.add_parser("agents", help="本机 cli 子进程 + 控制面在线 cli")

    p = sub.add_parser("card", help="AgentCard")
    p.add_argument("agent_id")

    p = sub.add_parser("wait-online", help="等某台 cli 上线")
    p.add_argument("agent_id")
    p.add_argument("--timeout", type=float, default=25.0)
    p.add_argument("--nodes", action="store_true", help="要求它上报的远端节点也全在线")

    p = sub.add_parser("submit", help="提交任务(A2A SendMessage)")
    p.add_argument("agent_id")
    p.add_argument("prompt")
    p.add_argument("--async", dest="async_", action="store_true", help="立刻返回 taskId")
    p.add_argument("--task-id", help="接着说: 复用这条任务号")
    p.add_argument("--context-id", help="同一 contextId = 同一会话上下文")
    p.add_argument("--root-dir", help="cli 上的工作目录")
    p.add_argument("--project", help="控制台工作区过滤用")
    p.add_argument("--model", help="指定模型名")
    p.add_argument("--verify-mode", choices=["script", "llm"])
    p.add_argument("--verify-prompt")
    p.add_argument("--max-rounds", type=int)
    p.add_argument("--max-verify-rounds", type=int)
    p.add_argument("--task-timeout-ms", type=int)
    p.add_argument("--channel-id")
    p.add_argument("--events", type=int, default=0, help="结果里带最近 N 条事件")
    p.add_argument("--timeout", type=float, default=600.0, help="阻塞等待秒(默认 600)")

    p = sub.add_parser("task", help="任务详情(精简: 状态/结论/产物/错误)")
    p.add_argument("task_id")
    p.add_argument("--events", type=int, default=0, help="带最近 N 条事件")

    p = sub.add_parser("tasks", help="任务列表")
    p.add_argument("--agent-id")
    p.add_argument("--state")
    p.add_argument("--context-id")
    p.add_argument("--limit", type=int, default=20)

    p = sub.add_parser("events", help="任务事件分页")
    p.add_argument("task_id")
    p.add_argument("--after", type=int)
    p.add_argument("--limit", type=int)

    p = sub.add_parser("watch", help="SSE 订阅任务到终态")
    p.add_argument("task_id")
    p.add_argument("--slim", action="store_true", help="slim 帧(只有 id/state/eventSeq)")
    p.add_argument("--verbose", action="store_true", help="连帧体一起打")
    p.add_argument("--timeout", type=float, default=600.0)

    p = sub.add_parser("cancel", help="取消任务")
    p.add_argument("task_id")

    p = sub.add_parser("interject", help="运行中任务插话")
    p.add_argument("agent_id")
    p.add_argument("task_id")
    p.add_argument("text")

    p = sub.add_parser("delete-tasks", help="删除任务记录")
    p.add_argument("task_ids", nargs="+")

    p = sub.add_parser("logs", help="cli 日志尾部")
    p.add_argument("name")
    p.add_argument("--lines", type=int, default=50)

    p = sub.add_parser("fs", help="文件管理")
    p.add_argument("action", choices=["ls", "cat", "rm", "mkdir"])
    p.add_argument("path", nargs="?", default="")
    p.add_argument("--agent-id")
    p.add_argument("--root", default="workspace")
    p.add_argument("--name")

    p = sub.add_parser("knowledge", help="知识库")
    p.add_argument("action", choices=["list", "search", "add", "fetch", "delete"])
    p.add_argument("query", nargs="?", default="")
    p.add_argument("--title", default="")
    p.add_argument("--body", default="")
    p.add_argument("--kind", default="text")
    p.add_argument("--limit", type=int)

    p = sub.add_parser("admin", help="管理台接口")
    p.add_argument("what", choices=["users", "spaces", "clis", "stats", "chat-health",
                                    "debug-task", "cli-register", "cli-enable", "cli-disable",
                                    "cli-delete", "invites", "invite-create"])
    p.add_argument("--id", default="")
    p.add_argument("--name")
    p.add_argument("--cli-token", dest="cli_token", default="",
                   help="cli-register 时这台 cli 自己的接入 token")
    p.add_argument("--limit", type=int)

    p = sub.add_parser("chat", help="群聊/单聊")
    p.add_argument("action", choices=["channels", "messages", "send", "create", "interrupt"])
    p.add_argument("id", nargs="?", default="")
    p.add_argument("text", nargs="?", default="")
    p.add_argument("--name")
    p.add_argument("--user-id", dest="user_id", default="", help="被 @ 的 bot 的 userId")
    p.add_argument("--mode")
    p.add_argument("--limit", type=int)

    p = sub.add_parser("raw", help="任意接口(逃生口)")
    p.add_argument("method")
    p.add_argument("path")
    p.add_argument("--query", action="append", help="k=v, 可多次")
    p.add_argument("--body", help="JSON 字符串")
    p.add_argument("--timeout", type=float, default=60.0)
    return ap


# ---------------------------------------------------------------------------
# 全局选项可以写在子命令**后面**(大模型/人更自然的写法): 先把它挪到最前面
#   jzcli status --base http://x:8088 --pretty   ==   jzcli --base ... --pretty status
# ⚠ 子命令自己也有 --timeout/--user 之类的名字时就不在此列(名字不同才敢挪)。
# ---------------------------------------------------------------------------
_GLOBAL_VALUE_FLAGS = ("--base", "--user", "--password", "--token", "--token-file",
                       "--http-timeout", "--max-chars")
_GLOBAL_BOOL_FLAGS = ("--no-login", "--pretty", "--full")


def hoist_globals(argv: list) -> list:
    head, rest, i = [], [], 0
    while i < len(argv):
        tok = argv[i]
        name, eq, _val = tok.partition("=")
        if name in _GLOBAL_VALUE_FLAGS:
            if eq:
                head.append(tok)
                i += 1
            elif i + 1 < len(argv):
                head.extend([tok, argv[i + 1]])
                i += 2
            else:
                head.append(tok)
                i += 1
        elif tok in _GLOBAL_BOOL_FLAGS:
            head.append(tok)
            i += 1
        else:
            rest.append(tok)
            i += 1
    return head + rest


def main(argv=None) -> int:
    # Windows 控制台默认 cp936: JSON 里的中文、以及管道另一端(大模型)拿到的字节都要 UTF-8。
    for stream in (sys.stdout, sys.stderr):
        try:
            if (stream.encoding or "").lower().replace("-", "") != "utf8":
                stream.reconfigure(encoding="utf-8", errors="replace")   # py3.7+
        except Exception:                                   # noqa: BLE001
            pass
    # ⚠ 全局选项与子命令都用 --timeout 时, 子命令那次会覆盖全局: 这里把全局值单独记下
    ap = build_parser()
    argv = list(sys.argv[1:] if argv is None else argv)
    a = ap.parse_args(hoist_globals(argv))
    out = Out(pretty=a.pretty, full=a.full, max_chars=a.max_chars)

    sess = Session(a.base, user=a.user, password=a.password, token=a.token,
                   token_path=a.token_file, timeout=a.http_timeout, no_login=a.no_login)

    # login / logout 自己管会话; raw 是逃生口, 一律**不**做会话前置检查 ——
    # 它常用来调公开接口(/api/auth/register 注册、/api/site/data/*), 那些不需要凭据;
    # 真要凭据的路径会在服务端回 401, 那也是 raw 该原样显示的状态码。
    need_session = a.cmd not in ("login", "logout", "raw")
    if need_session:
        r = sess.ensure()
        if not r.get("ok"):
            out.emit({"ok": False, "error": r.get("error"),
                      "base": sess.base, "tokenFile": sess.token_path})
            return 3

    try:
        rc = COMMANDS[a.cmd](sess, a, out)
    except sim_client.ApiError as e:
        out.emit({"ok": False, "httpStatus": e.status, "error": e.body,
                  "method": e.method, "path": e.path})
        return 1
    except sim_client.HttpError as e:
        out.emit({"ok": False, "error": e.message, "method": e.method, "path": e.path})
        return 1
    except KeyboardInterrupt:
        return 130
    return rc


if __name__ == "__main__":
    sys.exit(main())
