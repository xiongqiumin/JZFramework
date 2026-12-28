#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_cli_server(JZAgentHttpServer) 的**模拟客户端**: 全部 /api/* 接口的协程实现。

为什么要有它:
  测试里每条用例都各自拼 URL / json / urllib(见 test_remote_ssh_nodes.http_json 的演化史),
  接口一改(路径、query 名、body 字段、方法 GET/POST)就要满仓 grep 字符串, 漏一处就变
  "404 但看起来像业务失败"。这里把 JZAgentHttpServer 的**全部路由**收成一份强类型方法表:
  测试只调方法, 路径/参数名只在这一处出现。

实现:
  · 只用标准库(asyncio / urllib.parse / json / base64)。没有 aiohttp/httpx 依赖 —— 测试
    要能在只有 CPython 的构建机/CI 上跑。
  · 自己写的最小 HTTP/1.1 客户端: keep-alive 连接池、Content-Length / chunked 两种正文、
    SSE 逐帧流(asyncio 异步生成器)。
  · 所有接口方法都是 **协程**(`async def`) —— 这是本模块的唯一主 API 形态:
        async with AgentServerClient("http://127.0.0.1:8088") as c:
            await c.login("admin", "***")
            await c.submit_task("a1", "把 A 拷到 B", return_immediately=True)
            async for ev in c.iter_events():
                ...
  · 现有测试是**线程 + 同步**结构(threading.Thread 并发提交任务、time.sleep 轮询), 所以另给
    一个薄桥接 `SyncAgentServerClient`(后台事件循环线程 + run_coroutine_threadsafe): 同一个
    协程方法用同名同步方法调用, SSE 用 `iter_*` 同步生成器。它只是薄薄一层的调用翻译,
    业务语义全在协程类里, 不存在第二套实现。

接口清单(与 JZAgentHttpServer::startHttp 的路由表一一对应, 顺序同源码):
    账号      POST /api/auth/login|logout|password|register   GET /api/auth/me
    设置      GET|POST /api/user/settings                    POST /api/workspace
    台账      GET /api/status | /api/agents | /api/projects | /api/agent | /api/agent/card
              GET /api/agent/system-prompt | /api/agents/logs
              POST /api/agents/start|stop|restart | /api/agent/forget
    任务      GET /api/tasks(列表)  POST /api/tasks(提交)  GET /api/tasks/detail
              POST /api/tasks/cancel|delete|interject|ignore-context-hash
              GET /api/tasks/events    SSE /api/tasks/subscribe | /api/events
              GET /api/admin/debug/task | /api/admin/stats
    文件      GET /api/fs | /api/fs/raw
              POST /api/fs/upload|create|rename|delete|op
    知识库    GET /api/knowledge | /api/knowledge/search | /api/knowledge/fetch
              POST /api/knowledge/add | /api/knowledge/delete
    管理台    GET|POST /api/admin/users(仅 GET 合法) /api/admin/invites /api/admin/spaces
              /api/admin/bots /api/admin/clis /api/admin/chat/context /api/admin/chat/health
              /api/admin/schedules
              GET /api/admin/space/detail | /api/admin/billing
              POST /api/admin/user/update | /api/admin/space/members
    会话/群   GET|POST /api/channels   GET|POST /api/messages
              POST /api/channels/read|update|delete | /api/messages/delete
              GET /api/space/members | /api/contacts | /api/users/search
              POST /api/contacts   POST /api/chat/bots/interrupt
    群文件    GET /api/space/files   POST /api/space/files/upload|mkdir|rename|delete
              GET /space/<channelId>/<rel>(下载)
    体验页    GET /site/<path> | /site-app/<path>
              GET|POST /api/site/data/<token>

⚠ 只读定义, 不改 server: 路径/参数以 binary/agent_cli/server/JZAgentHttpServer.cpp 的
  startHttp() 为准; 服务端改了路由, 这里跟着改一处即可。
"""
from __future__ import annotations

import asyncio
import atexit
import base64
import json
import queue
import threading
import time
import urllib.parse
from typing import Any, AsyncIterator, Dict, Iterable, Iterator, List, Optional, Tuple

JSON = Any

__all__ = [
    "AgentServerClient", "SyncAgentServerClient", "ApiError", "HttpError", "SseEvent",
    "sync_client", "sync_client_port", "http_json", "close_all_sync_clients",
]


# ---------------------------------------------------------------------------
# 异常
# ---------------------------------------------------------------------------
class HttpError(Exception):
    """传输层失败(连不上 / 对端断开 / 超时), 不是业务错误。"""

    def __init__(self, message: str, method: str = "", path: str = ""):
        super().__init__(message)
        self.message = message
        self.method = method
        self.path = path


class ApiError(Exception):
    """服务端回了 >=400 的状态码。.status/.body 原样保留, 便于断言 401/403/404/409。"""

    def __init__(self, status: int, body: JSON, method: str, path: str):
        super().__init__("%s %s -> HTTP %d %s" % (method, path, status, _short(body)))
        self.status = status
        self.body = body
        self.method = method
        self.path = path


def _short(v: JSON, limit: int = 300) -> str:
    try:
        s = v if isinstance(v, str) else json.dumps(v, ensure_ascii=False)
    except Exception:                                     # noqa: BLE001
        s = str(v)
    return s if len(s) <= limit else s[:limit] + "…"


class SseEvent:
    """一帧 SSE。data 是原始文本, json 是解析结果(不是 JSON 时为 None)。"""

    __slots__ = ("event", "data", "json")

    def __init__(self, event: str, data: str):
        self.event = event
        self.data = data
        try:
            self.json = json.loads(data)
        except Exception:                                 # noqa: BLE001
            self.json = None

    def __repr__(self) -> str:
        return "SseEvent(event=%r, data=%r)" % (self.event, _short(self.data, 120))


# ---------------------------------------------------------------------------
# 最小 HTTP/1.1 客户端(keep-alive + chunked + SSE)
# ---------------------------------------------------------------------------
def _encode_query(query: Optional[Dict[str, Any]]) -> str:
    if not query:
        return ""
    items = []
    for k, v in query.items():
        if v is None:
            continue
        if isinstance(v, bool):
            v = "1" if v else "0"
        items.append((k, str(v)))
    return urllib.parse.urlencode(items)


class _Conn:
    __slots__ = ("reader", "writer")

    def __init__(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter):
        self.reader = reader
        self.writer = writer

    async def close(self) -> None:
        try:
            self.writer.close()
            await self.writer.wait_closed()
        except Exception:                                 # noqa: BLE001
            pass


class AgentServerClient:
    """agent_cli_server 的协程客户端(全部接口)。"""

    def __init__(self, base_url: str, token: str = "", timeout: float = 30.0):
        u = urllib.parse.urlsplit(base_url.rstrip("/"))
        if u.scheme not in ("http",):
            raise ValueError("base_url 必须是 http://host:port(本机测试用明文回环): %r" % base_url)
        self.host = u.hostname or "127.0.0.1"
        self.port = u.port or 80
        self.base_url = "http://%s:%d" % (self.host, self.port)
        self.token = token                  # 会话 token: 走 X-JZ-Token 头(cookie 的另一条等价通道)
        self.timeout = timeout
        self._idle: List[_Conn] = []        # keep-alive 空闲连接(栈式复用)

    # ---- 生命周期 ----
    async def close(self) -> None:
        for c in self._idle:
            await c.close()
        self._idle = []

    async def __aenter__(self) -> "AgentServerClient":
        return self

    async def __aexit__(self, *exc) -> None:
        await self.close()

    # ---- 传输层 ----
    async def _connect(self) -> _Conn:
        try:
            reader, writer = await asyncio.open_connection(self.host, self.port)
        except OSError as e:
            raise HttpError("连接 %s:%d 失败: %r" % (self.host, self.port, e)) from e
        return _Conn(reader, writer)

    async def _pop_conn(self) -> Tuple[_Conn, bool]:
        while self._idle:
            c = self._idle.pop()
            if c.writer.is_closing():
                await c.close()
                continue
            return c, True
        return await self._connect(), False

    def _push_conn(self, conn: _Conn) -> None:
        if conn.writer.is_closing():
            return
        if len(self._idle) < 8:
            self._idle.append(conn)

    @staticmethod
    async def _read_head(reader: asyncio.StreamReader) -> Tuple[int, Dict[str, str]]:
        line = await reader.readline()
        if not line:
            raise ConnectionError("对端在响应头之前关闭了连接")
        parts = line.decode("latin-1").split(" ", 2)
        if len(parts) < 2 or not parts[1].isdigit():
            raise ConnectionError("非法状态行: %r" % line[:80])
        status = int(parts[1])
        headers: Dict[str, str] = {}
        while True:
            raw = await reader.readline()
            if raw in (b"\r\n", b"\n", b""):
                break
            k, _, v = raw.decode("latin-1").partition(":")
            headers[k.strip().lower()] = v.strip()
        return status, headers

    @staticmethod
    async def _read_chunked(reader: asyncio.StreamReader) -> bytes:
        out = bytearray()
        while True:
            line = await reader.readline()
            if not line:
                break
            size_text = line.strip().split(b";")[0]
            if not size_text:
                continue
            size = int(size_text, 16)
            if size == 0:
                while True:                                # trailer + 结尾空行
                    t = await reader.readline()
                    if not t or not t.strip():
                        break
                break
            out += await reader.readexactly(size)
            await reader.readexactly(2)                    # 每块后的 CRLF
        return bytes(out)

    async def _read_body(self, reader: asyncio.StreamReader, headers: Dict[str, str],
                         status: int, method: str) -> bytes:
        if method == "HEAD" or status in (204, 304):
            return b""
        if "chunked" in headers.get("transfer-encoding", "").lower():
            return await self._read_chunked(reader)
        n = headers.get("content-length")
        if n is not None and n.isdigit():
            return await reader.readexactly(int(n))
        return await reader.read()                         # 无长度: 读到对端关连接

    def _build_head(self, method: str, target: str, headers: Dict[str, str],
                    body: Optional[bytes]) -> bytes:
        lines = ["%s %s HTTP/1.1" % (method, target),
                 "Host: %s:%d" % (self.host, self.port),
                 "Accept: application/json, text/event-stream, */*",
                 "Connection: keep-alive"]
        if self.token and "X-JZ-Token" not in headers:
            lines.append("X-JZ-Token: " + self.token)
        if body is not None:
            lines.append("Content-Length: %d" % len(body))
            if not any(k.lower() == "content-type" for k in headers):
                lines.append("Content-Type: application/json; charset=utf-8")
        for k, v in headers.items():
            lines.append("%s: %s" % (k, v))
        return ("\r\n".join(lines) + "\r\n\r\n").encode("latin-1")

    async def request(self, method: str, path: str, *, query: Optional[Dict[str, Any]] = None,
                      json_body: JSON = None, body: Optional[bytes] = None,
                      headers: Optional[Dict[str, str]] = None,
                      raw: bool = False, raise_on_error: bool = True,
                      timeout: Optional[float] = None) -> JSON:
        """通用请求: raw=False 时解码 JSON(非 JSON 回文本); raw=True 时回 (status, headers, bytes)。"""
        if not path.startswith("/"):
            path = "/" + path
        q = _encode_query(query)
        target = path + (("?" + q) if q else "")
        payload: Optional[bytes] = None
        hdrs = dict(headers or {})
        if body is not None:
            payload = body
        elif json_body is not None:
            payload = json.dumps(json_body, ensure_ascii=False).encode("utf-8")
        wait = self.timeout if timeout is None else timeout

        method = method.upper()
        attempt = 0
        while True:
            attempt += 1
            conn, reused = await self._pop_conn()
            ok = False
            try:
                head = self._build_head(method, target, hdrs, payload)
                conn.writer.write(head + (payload or b""))
                await conn.writer.drain()
                status, rh = await asyncio.wait_for(self._read_head(conn.reader), wait)
                data = await asyncio.wait_for(
                    self._read_body(conn.reader, rh, status, method), wait)
                ok = True
            except (ConnectionError, asyncio.IncompleteReadError, OSError) as e:
                await conn.close()
                # 复用的空闲连接可能已被服务端掐掉: 只对 GET 重试一次(重发 POST 有副作用)
                if reused and attempt == 1 and method in ("GET", "HEAD"):
                    continue
                raise HttpError("%s %s 失败: %r" % (method, target, e), method, target) from e
            except asyncio.TimeoutError as e:
                await conn.close()
                raise HttpError("%s %s 超时(%.1fs)" % (method, target, wait), method, target) from e
            finally:
                if ok:
                    if rh.get("connection", "").lower() == "close":
                        await conn.close()
                    else:
                        self._push_conn(conn)

            if raw:
                return status, rh, data
            text = data.decode("utf-8", "replace") if data else ""
            parsed: JSON = None
            if text:
                try:
                    parsed = json.loads(text)
                except Exception:                          # noqa: BLE001
                    parsed = text
            if raise_on_error and status >= 400:
                raise ApiError(status, parsed, method, target)
            return parsed

    async def request_text(self, method: str, path: str, **kw) -> str:
        status, _h, data = await self.request(method, path, raw=True, **kw)
        return data.decode("utf-8", "replace")

    async def request_bytes(self, method: str, path: str, **kw) -> bytes:
        _s, _h, data = await self.request(method, path, raw=True, **kw)
        return data

    # ---- SSE ----
    async def stream(self, path: str, query: Optional[Dict[str, Any]] = None,
                     timeout: Optional[float] = None) -> AsyncIterator[SseEvent]:
        """连一条 SSE 长连接, 逐帧 yield SseEvent; 对端关流(或读完)即结束。

        ⚠ 长连接不归还连接池: 生成器结束(generator close / aclose)时自己关 socket。
        """
        if not path.startswith("/"):
            path = "/" + path
        q = _encode_query(query)
        target = path + (("?" + q) if q else "")
        conn = await self._connect()
        try:
            head = self._build_head("GET", target, {"Accept": "text/event-stream"}, None)
            conn.writer.write(head)
            await conn.writer.drain()
            wait = self.timeout if timeout is None else timeout
            status, headers = await asyncio.wait_for(self._read_head(conn.reader), wait)
            if status >= 400:
                data = await self._read_body(conn.reader, headers, status, "GET")
                text = data.decode("utf-8", "replace")
                try:
                    body: JSON = json.loads(text)
                except Exception:                          # noqa: BLE001
                    body = text
                raise ApiError(status, body, "GET", target)

            chunked = "chunked" in headers.get("transfer-encoding", "").lower()
            event, datas = "", []
            buf = b""
            while True:
                if chunked:
                    line = await conn.reader.readline()
                    if not line:
                        break
                    size_text = line.strip().split(b";")[0]
                    if not size_text:
                        continue
                    size = int(size_text, 16)
                    if size == 0:
                        break
                    buf += await conn.reader.readexactly(size)
                    await conn.reader.readexactly(2)
                    if b"\n" not in buf:
                        continue
                    raw_lines = buf.split(b"\n")
                    buf = raw_lines.pop()
                else:
                    raw = await conn.reader.readline()
                    if not raw:
                        break
                    raw_lines = [raw.rstrip(b"\n")]

                for raw_line in raw_lines:
                    text_line = raw_line.decode("utf-8", "replace").rstrip("\r")
                    if text_line == "":
                        if datas:
                            yield SseEvent(event or "message", "\n".join(datas))
                        event, datas = "", []
                    elif text_line.startswith(":"):
                        continue                           # keepalive 注释
                    elif text_line.startswith("event:"):
                        event = text_line[6:].strip()
                    elif text_line.startswith("data:"):
                        datas.append(text_line[5:].lstrip())
            if datas:
                yield SseEvent(event or "message", "\n".join(datas))
        finally:
            await conn.close()

    # =======================================================================
    # 账号 / 会话
    # =======================================================================
    async def login(self, name: str, password: str) -> JSON:
        """POST /api/auth/login —— 成功即把 token 记在本客户端上(后续请求自动带)。"""
        j = await self.request("POST", "/api/auth/login", json_body={"name": name, "password": password})
        if isinstance(j, dict):
            self.token = j.get("token") or self.token
        return j

    async def logout(self) -> JSON:
        j = await self.request("POST", "/api/auth/logout", json_body={})
        self.token = ""
        return j

    async def me(self) -> JSON:
        return await self.request("GET", "/api/auth/me")

    async def change_password(self, old_password: str, new_password: str) -> JSON:
        return await self.request("POST", "/api/auth/password",
                                  json_body={"oldPassword": old_password, "newPassword": new_password})

    async def register(self, code: str, name: str, password: str) -> JSON:
        j = await self.request("POST", "/api/auth/register",
                               json_body={"code": code, "name": name, "password": password})
        if isinstance(j, dict) and j.get("token"):
            self.token = j["token"]
        return j

    # ---- 个人设置 / 工作区 ----
    async def get_user_settings(self, key: Optional[str] = None) -> JSON:
        return await self.request("GET", "/api/user/settings", query={"key": key})

    async def set_user_setting(self, key: str, value: JSON) -> JSON:
        return await self.request("POST", "/api/user/settings", json_body={"key": key, "value": value})

    async def delete_user_setting(self, key: str) -> JSON:
        return await self.request("POST", "/api/user/settings",
                                  json_body={"key": key, "delete": True})

    async def put_user_settings(self, settings: Dict[str, JSON]) -> JSON:
        return await self.request("POST", "/api/user/settings", json_body={"settings": settings})

    async def set_workspace(self, agent_id: str, directory: str) -> JSON:
        """POST /api/workspace —— 告诉某台 cli「这个用户在看哪个目录」(空 = 撤掉监视)。"""
        return await self.request("POST", "/api/workspace",
                                  json_body={"agentId": agent_id, "dir": directory})

    # =======================================================================
    # 台账 / 状态
    # =======================================================================
    async def status(self) -> JSON:
        return await self.request("GET", "/api/status")

    async def agents(self) -> JSON:
        return await self.request("GET", "/api/agents")

    async def agent_logs(self, name: str, lines: Optional[int] = None) -> str:
        """GET /api/agents/logs —— 回 text/plain 日志尾部。"""
        return await self.request_text("GET", "/api/agents/logs",
                                       query={"name": name, "lines": lines})

    async def agent_start(self, name: str) -> JSON:
        return await self.request("POST", "/api/agents/start", query={"name": name}, json_body={})

    async def agent_stop(self, name: str) -> JSON:
        return await self.request("POST", "/api/agents/stop", query={"name": name}, json_body={})

    async def agent_restart(self, name: str) -> JSON:
        return await self.request("POST", "/api/agents/restart", query={"name": name}, json_body={})

    async def agent_detail(self, agent_id: str) -> JSON:
        return await self.request("GET", "/api/agent", query={"id": agent_id})

    async def agent_card(self, agent_id: str) -> JSON:
        return await self.request("GET", "/api/agent/card", query={"id": agent_id})

    async def agent_system_prompt(self, task_id: str) -> JSON:
        return await self.request("GET", "/api/agent/system-prompt", query={"taskId": task_id})

    async def agent_forget(self, agent_id: str, with_tasks: bool = False) -> JSON:
        return await self.request("POST", "/api/agent/forget",
                                  query={"agentId": agent_id, "withTasks": "1" if with_tasks else None},
                                  json_body={})

    async def projects(self) -> JSON:
        return await self.request("GET", "/api/projects")

    # =======================================================================
    # 任务(A2A Task)
    # =======================================================================
    async def submit_task(self, agent_id: str, prompt: Optional[str] = None, *,
                          return_immediately: bool = False,
                          task_id: Optional[str] = None,
                          context_id: Optional[str] = None,
                          root_dir: Optional[str] = None,
                          project: Optional[str] = None,
                          model_name: Optional[str] = None,
                          images: Optional[List[str]] = None,
                          media: Optional[List[Dict[str, JSON]]] = None,
                          uploads: Optional[List[Dict[str, str]]] = None,
                          max_retries: Optional[int] = None,
                          max_rounds: Optional[int] = None,
                          verify_mode: Optional[str] = None,
                          verify_prompt: Optional[str] = None,
                          max_verify_rounds: Optional[int] = None,
                          timeout_ms: Optional[int] = None,
                          bot: Optional[str] = None,
                          channel_id: Optional[str] = None,
                          extra: Optional[Dict[str, JSON]] = None,
                          timeout: Optional[float] = None) -> JSON:
        """POST /api/tasks —— A2A SendMessage。

        return_immediately=False(默认) = 阻塞到终态再回包; True = 立刻回 in-progress Task。
        """
        body: Dict[str, JSON] = {"agentId": agent_id}
        if prompt is not None:
            body["message"] = {"role": "ROLE_USER", "parts": [{"text": prompt}]}
        if return_immediately:
            body["returnImmediately"] = True
        for k, v in (("taskId", task_id), ("contextId", context_id), ("rootDir", root_dir),
                     ("project", project), ("modelName", model_name), ("images", images),
                     ("media", media), ("uploads", uploads), ("maxRetries", max_retries),
                     ("maxRounds", max_rounds), ("verifyMode", verify_mode),
                     ("verifyPrompt", verify_prompt), ("maxVerifyRounds", max_verify_rounds),
                     ("taskTimeoutMs", timeout_ms), ("bot", bot), ("channelId", channel_id)):
            if v is not None:
                body[k] = v
        if extra:
            body.update(extra)
        return await self.request("POST", "/api/tasks", json_body=body, timeout=timeout)

    async def list_tasks(self, agent_id: Optional[str] = None, state: Optional[str] = None,
                         context_id: Optional[str] = None, project: Optional[str] = None,
                         origin: Optional[str] = None, limit: Optional[int] = None) -> JSON:
        return await self.request("GET", "/api/tasks", query={
            "agentId": agent_id, "state": state, "contextId": context_id,
            "project": project, "origin": origin, "limit": limit})

    async def task_detail(self, task_id: str) -> JSON:
        return await self.request("GET", "/api/tasks/detail", query={"id": task_id})

    async def task_cancel(self, task_id: str) -> JSON:
        return await self.request("POST", "/api/tasks/cancel", query={"id": task_id}, json_body={})

    async def task_delete(self, ids: Iterable[str]) -> JSON:
        return await self.request("POST", "/api/tasks/delete", json_body={"ids": list(ids)})

    async def task_events(self, task_id: str, after: Optional[int] = None,
                          before: Optional[int] = None, limit: Optional[int] = None) -> JSON:
        return await self.request("GET", "/api/tasks/events", query={
            "id": task_id, "after": after, "before": before, "limit": limit})

    async def task_interject(self, agent_id: str, task_id: str, text: str) -> JSON:
        """POST /api/tasks/interject —— 运行中任务插话(不等当前轮, 不中断)。"""
        return await self.request("POST", "/api/tasks/interject",
                                  json_body={"agentId": agent_id, "taskId": task_id, "text": text})

    async def task_ignore_context_hash(self, task_id: str) -> JSON:
        return await self.request("POST", "/api/tasks/ignore-context-hash",
                                  json_body={"taskId": task_id})

    async def admin_debug_task(self, task_id: Optional[str] = None,
                               context_id: Optional[str] = None,
                               brief: bool = False) -> JSON:
        return await self.request("GET", "/api/admin/debug/task", query={
            "taskId": task_id, "contextId": context_id, "brief": "1" if brief else None})

    async def admin_stats(self, limit: Optional[int] = None, details: bool = False,
                          reset: bool = False) -> JSON:
        return await self.request("GET", "/api/admin/stats", query={
            "limit": limit, "details": "1" if details else None, "reset": "1" if reset else None})

    # ---- SSE ----
    async def task_subscribe(self, task_id: str, slim: bool = False) -> AsyncIterator[SseEvent]:
        """SSE /api/tasks/subscribe —— A2A SubscribeToTask(首帧快照, 终态关流)。"""
        async for ev in self.stream("/api/tasks/subscribe",
                                    {"id": task_id, "slim": "1" if slim else None}):
            yield ev

    async def events(self) -> AsyncIterator[SseEvent]:
        """SSE /api/events —— 网页常连(任务事件 + agent 快照 + 群聊帧)。"""
        async for ev in self.stream("/api/events"):
            yield ev

    # =======================================================================
    # 文件(管理台)
    # =======================================================================
    async def fs_list(self, agent_id: Optional[str] = None,
                      path: Optional[str] = None) -> JSON:
        return await self.request("GET", "/api/fs", query={"agentId": agent_id, "path": path})

    async def fs_raw(self, path: str, agent_id: Optional[str] = None,
                     name: Optional[str] = None, download: bool = False,
                     byte_range: Optional[Tuple[int, Optional[int]]] = None) -> bytes:
        """GET /api/fs/raw —— 取文件字节。byte_range=(a,b): b=None 表示到文件尾(Range)。"""
        headers: Dict[str, str] = {}
        if byte_range is not None:
            a, b = byte_range
            headers["Range"] = "bytes=%d-%s" % (a, "" if b is None else str(b))
        return await self.request_bytes("GET", "/api/fs/raw", headers=headers, query={
            "agentId": agent_id, "path": path, "name": name,
            "download": "1" if download else None})

    async def fs_upload(self, agent_id: Optional[str] = None, *, path: Optional[str] = None,
                        root: Optional[str] = None, directory: Optional[str] = None,
                        name: Optional[str] = None, data: bytes = b"", offset: int = 0,
                        kind: Optional[str] = None, task_id: Optional[str] = None) -> JSON:
        """POST /api/fs/upload。data 传原始字节(这里做 base64); kind="task" 时落 cli 工作区。"""
        body: Dict[str, JSON] = {"data": base64.b64encode(data).decode("ascii")}
        for k, v in (("agentId", agent_id), ("path", path), ("root", root), ("dir", directory),
                     ("name", name), ("kind", kind), ("taskId", task_id)):
            if v:
                body[k] = v
        if offset:
            body["offset"] = offset
        return await self.request("POST", "/api/fs/upload", json_body=body)

    async def fs_create(self, root: str, directory: str, name: str, *, kind: str = "dir",
                        agent_id: Optional[str] = None) -> JSON:
        return await self.request("POST", "/api/fs/create", json_body={
            "agentId": agent_id or "", "root": root, "dir": directory, "name": name, "kind": kind})

    async def fs_rename(self, root: str, path: str, name: str, *,
                        agent_id: Optional[str] = None) -> JSON:
        return await self.request("POST", "/api/fs/rename", json_body={
            "agentId": agent_id or "", "root": root, "path": path, "name": name})

    async def fs_delete(self, root: str, path: str, agent_id: Optional[str] = None) -> JSON:
        return await self.request("POST", "/api/fs/delete", json_body={
            "agentId": agent_id or "", "root": root, "path": path})

    async def fs_op(self, op: str, *, root: str, path: str, directory: str = "",
                    name: str = "", agent_id: Optional[str] = None) -> JSON:
        """POST /api/fs/op —— 统一入口: op = rename / delete / copy / move。"""
        return await self.request("POST", "/api/fs/op", json_body={
            "op": op, "agentId": agent_id or "", "root": root, "path": path,
            "dir": directory, "name": name})

    # =======================================================================
    # 知识库
    # =======================================================================
    async def knowledge_list(self) -> JSON:
        return await self.request("GET", "/api/knowledge")

    async def knowledge_search(self, query: str, limit: Optional[int] = None) -> JSON:
        return await self.request("GET", "/api/knowledge/search",
                                  query={"query": query, "limit": limit})

    async def knowledge_fetch(self, doc_id: int, seq: Optional[int] = None,
                              max_chars: Optional[int] = None) -> JSON:
        return await self.request("GET", "/api/knowledge/fetch",
                                  query={"docId": doc_id, "seq": seq, "maxChars": max_chars})

    async def knowledge_add(self, *, kind: str = "text", title: str = "", body: str = "",
                            source: str = "", url: str = "") -> JSON:
        return await self.request("POST", "/api/knowledge/add", json_body={
            "kind": kind, "title": title, "body": body, "source": source, "url": url})

    async def knowledge_delete(self, doc_id: int) -> JSON:
        return await self.request("POST", "/api/knowledge/delete", json_body={"docId": doc_id})

    # =======================================================================
    # 管理台: 账号 / 邀请 / 空间 / bot / cli 注册表 / 计费 / 上下文 / 定时任务
    # =======================================================================
    async def admin_users(self) -> JSON:
        return await self.request("GET", "/api/admin/users")

    async def admin_user_update(self, user_id: str, *, role: Optional[str] = None,
                                status: Optional[str] = None, password: Optional[str] = None,
                                reset_password: bool = False) -> JSON:
        body: Dict[str, JSON] = {"id": user_id}
        if role is not None:
            body["role"] = role
        if status is not None:
            body["status"] = status
        if password is not None:
            body["password"] = password
        if reset_password:
            body["resetPassword"] = True
        return await self.request("POST", "/api/admin/user/update", json_body=body)

    async def admin_invites(self) -> JSON:
        return await self.request("GET", "/api/admin/invites")

    async def admin_create_invite(self, expires_days: int = 7) -> JSON:
        return await self.request("POST", "/api/admin/invites",
                                  json_body={"expiresDays": expires_days})

    async def admin_spaces(self) -> JSON:
        return await self.request("GET", "/api/admin/spaces")

    async def admin_create_space(self, name: str) -> JSON:
        return await self.request("POST", "/api/admin/spaces", json_body={"name": name})

    async def admin_space_detail(self, space_id: str) -> JSON:
        return await self.request("GET", "/api/admin/space/detail", query={"id": space_id})

    async def admin_space_members(self, space_id: str, add: Optional[List[str]] = None,
                                  remove: Optional[List[str]] = None) -> JSON:
        body: Dict[str, JSON] = {"spaceId": space_id}
        if add:
            body["add"] = [{"id": x} for x in add]
        if remove:
            body["remove"] = [{"id": x} for x in remove]
        return await self.request("POST", "/api/admin/space/members", json_body=body)

    # ---- bot 定义(chat.db bots) ----
    async def admin_bots(self) -> JSON:
        return await self.request("GET", "/api/admin/bots")

    async def admin_bot_create(self, name: str, *, agent_id: str = "",
                               model: str = "", description: str = "",
                               tools: Optional[List[str]] = None,
                               memory: bool = False, user_id: Optional[str] = None) -> JSON:
        body: Dict[str, JSON] = {"action": "create", "name": name, "agentId": agent_id,
                                 "model": model, "description": description}
        if tools is not None:
            body["tools"] = tools
        if memory:
            body["memory"] = True
        if user_id:
            body["userId"] = user_id
        return await self.request("POST", "/api/admin/bots", json_body=body)

    async def admin_bot_update(self, user_id: str, **fields) -> JSON:
        body: Dict[str, JSON] = {"action": "update", "userId": user_id}
        body.update(fields)
        return await self.request("POST", "/api/admin/bots", json_body=body)

    async def admin_bot_delete(self, user_id: str) -> JSON:
        return await self.request("POST", "/api/admin/bots",
                                  json_body={"action": "delete", "userId": user_id})

    async def admin_bot_deploy(self, user_id: str) -> JSON:
        return await self.request("POST", "/api/admin/bots",
                                  json_body={"action": "deploy", "userId": user_id})

    # ---- cli 接入注册表(agents.json): 注册/重置/启停/注销 + 远端节点清单 ----
    async def admin_clis(self) -> JSON:
        return await self.request("GET", "/api/admin/clis")

    async def admin_cli_register(self, agent_id: str, name: str, token: str) -> JSON:
        return await self.request("POST", "/api/admin/clis", json_body={
            "action": "register", "agentId": agent_id, "name": name, "token": token})

    async def admin_cli_reset_token(self, agent_id: str, token: str) -> JSON:
        return await self.request("POST", "/api/admin/clis", json_body={
            "action": "reset", "agentId": agent_id, "token": token})

    async def admin_cli_enable(self, agent_id: str) -> JSON:
        return await self.request("POST", "/api/admin/clis",
                                  json_body={"action": "enable", "agentId": agent_id})

    async def admin_cli_disable(self, agent_id: str) -> JSON:
        return await self.request("POST", "/api/admin/clis",
                                  json_body={"action": "disable", "agentId": agent_id})

    async def admin_cli_delete(self, agent_id: str) -> JSON:
        return await self.request("POST", "/api/admin/clis",
                                  json_body={"action": "delete", "agentId": agent_id})

    async def admin_cli_nodes(self, agent_id: str, nodes: List[Dict[str, JSON]]) -> JSON:
        """覆盖保存这台 cli 的远端节点清单(在线即刻下发, 空数组 = 只本地执行)。"""
        return await self.request("POST", "/api/admin/clis", json_body={
            "action": "nodes", "agentId": agent_id, "nodes": nodes})

    async def admin_billing(self) -> JSON:
        return await self.request("GET", "/api/admin/billing")

    async def admin_chat_context(self) -> JSON:
        return await self.request("GET", "/api/admin/chat/context")

    async def admin_chat_context_reset(self, channel_id: str, user_id: str) -> JSON:
        return await self.request("POST", "/api/admin/chat/context", json_body={
            "action": "reset", "channelId": channel_id, "userId": user_id})

    async def admin_chat_context_compress(self, channel_id: str, user_id: str) -> JSON:
        return await self.request("POST", "/api/admin/chat/context", json_body={
            "action": "compress", "channelId": channel_id, "userId": user_id})

    async def admin_chat_health(self) -> JSON:
        return await self.request("GET", "/api/admin/chat/health")

    async def admin_chat_health_recover(self, channel_id: str, user_id: str,
                                        reset_context: bool = False) -> JSON:
        return await self.request("POST", "/api/admin/chat/health", json_body={
            "action": "recover", "channelId": channel_id, "userId": user_id,
            "resetContext": reset_context})

    async def admin_schedules(self, channel_id: Optional[str] = None) -> JSON:
        return await self.request("GET", "/api/admin/schedules", query={"channelId": channel_id})

    async def admin_schedule_create(self, channel_id: str, user_id: str, prompt: str,
                                    spec: Dict[str, JSON], title: str = "") -> JSON:
        return await self.request("POST", "/api/admin/schedules", json_body={
            "action": "create", "channelId": channel_id, "userId": user_id,
            "title": title, "prompt": prompt, "spec": spec})

    async def admin_schedule_update(self, schedule_id: str, **fields) -> JSON:
        body: Dict[str, JSON] = {"action": "update", "id": schedule_id}
        body.update(fields)
        return await self.request("POST", "/api/admin/schedules", json_body=body)

    async def admin_schedule_toggle(self, schedule_id: str, enabled: Optional[bool] = None) -> JSON:
        body: Dict[str, JSON] = {"action": "toggle", "id": schedule_id}
        if enabled is not None:
            body["enabled"] = enabled
        return await self.request("POST", "/api/admin/schedules", json_body=body)

    async def admin_schedule_run(self, schedule_id: str) -> JSON:
        return await self.request("POST", "/api/admin/schedules",
                                  json_body={"action": "run", "id": schedule_id})

    async def admin_schedule_delete(self, schedule_id: str) -> JSON:
        return await self.request("POST", "/api/admin/schedules",
                                  json_body={"action": "delete", "id": schedule_id})

    # =======================================================================
    # 群聊 / 单聊 / 联系人
    # =======================================================================
    async def channels(self) -> JSON:
        """GET /api/channels —— {spaces:[…], conversations:[…]}。"""
        return await self.request("GET", "/api/channels")

    async def create_channel(self, name: str, description: str = "",
                             space_id: str = "") -> JSON:
        body: Dict[str, JSON] = {"name": name}
        if description:
            body["description"] = description
        if space_id:
            body["spaceId"] = space_id
        return await self.request("POST", "/api/channels", json_body=body)

    async def channels_read(self, channel_id: str, seq: int) -> JSON:
        return await self.request("POST", "/api/channels/read",
                                  json_body={"channelId": channel_id, "seq": seq})

    async def channel_update(self, channel_id: str, name: str, description: str = "") -> JSON:
        return await self.request("POST", "/api/channels/update", json_body={
            "channelId": channel_id, "name": name, "description": description})

    async def channel_delete(self, channel_id: str) -> JSON:
        return await self.request("POST", "/api/channels/delete",
                                  json_body={"channelId": channel_id})

    async def messages(self, channel_id: str, after: Optional[int] = None,
                       before: Optional[int] = None, limit: Optional[int] = None) -> JSON:
        return await self.request("GET", "/api/messages", query={
            "channelId": channel_id, "after": after, "before": before, "limit": limit})

    async def send_message(self, channel_id: str, text: str = "", *,
                           images: Optional[List[str]] = None,
                           mentions: Optional[List[Dict[str, str]]] = None,
                           attachments: Optional[List[Dict[str, JSON]]] = None) -> JSON:
        """POST /api/messages —— 群聊发言(带 bot 的 mentions 即派活)。"""
        body: Dict[str, JSON] = {"channelId": channel_id, "text": text}
        if images:
            body["images"] = images
        if mentions:
            body["mentions"] = mentions
        if attachments:
            body["attachments"] = attachments
        return await self.request("POST", "/api/messages", json_body=body)

    async def message_delete(self, message_id: str, channel_id: str = "") -> JSON:
        body: Dict[str, JSON] = {"id": message_id}
        if channel_id:
            body["channelId"] = channel_id
        return await self.request("POST", "/api/messages/delete", json_body=body)

    async def space_members(self, channel_id: Optional[str] = None,
                            space_id: Optional[str] = None) -> JSON:
        return await self.request("GET", "/api/space/members",
                                  query={"channelId": channel_id, "spaceId": space_id})

    async def contacts(self, q: Optional[str] = None) -> JSON:
        return await self.request("GET", "/api/contacts", query={"q": q})

    async def open_dm(self, user_id: str) -> JSON:
        """POST /api/contacts {action:"dm"} —— 开单聊(幂等)。"""
        return await self.request("POST", "/api/contacts",
                                  json_body={"action": "dm", "userId": user_id})

    async def users_search(self, q: str) -> JSON:
        return await self.request("GET", "/api/users/search", query={"q": q})

    async def chat_bot_interrupt(self, channel_id: str, user_id: str,
                                 mode: str = "stop", text: str = "") -> JSON:
        """POST /api/chat/bots/interrupt —— mode=stop(停) / steer(语义打断)。"""
        body: Dict[str, JSON] = {"channelId": channel_id, "userId": user_id, "mode": mode}
        if text:
            body["text"] = text
        return await self.request("POST", "/api/chat/bots/interrupt", json_body=body)

    # ---- 群文件空间 ----
    async def space_files(self, channel_id: str, directory: str = "") -> JSON:
        return await self.request("GET", "/api/space/files",
                                  query={"channelId": channel_id, "dir": directory})

    async def space_file_upload(self, channel_id: str, directory: str, name: str,
                                data: bytes) -> JSON:
        return await self.request("POST", "/api/space/files/upload", json_body={
            "channelId": channel_id, "dir": directory, "name": name,
            "data": base64.b64encode(data).decode("ascii")})

    async def space_file_mkdir(self, channel_id: str, directory: str, name: str) -> JSON:
        return await self.request("POST", "/api/space/files/mkdir", json_body={
            "channelId": channel_id, "dir": directory, "name": name})

    async def space_file_rename(self, channel_id: str, path: str, name: str) -> JSON:
        return await self.request("POST", "/api/space/files/rename", json_body={
            "channelId": channel_id, "path": path, "name": name})

    async def space_file_delete(self, channel_id: str, path: str) -> JSON:
        return await self.request("POST", "/api/space/files/delete", json_body={
            "channelId": channel_id, "path": path})

    async def space_download(self, channel_id: str, rel_path: str) -> bytes:
        """GET /space/<channelId>/<rel> —— 群文件下载(原始字节)。"""
        return await self.request_bytes("GET", "/space/%s/%s" % (channel_id, rel_path.lstrip("/")))

    # =======================================================================
    # 体验页(静态 / 动态 / 数据 API)与静态壳
    # =======================================================================
    async def page(self, path: str) -> str:
        return await self.request_text("GET", path)

    async def site_page(self, rel_path: str) -> str:
        return await self.request_text("GET", "/site/" + rel_path.lstrip("/"))

    async def site_app(self, rel_path: str) -> str:
        """GET /site-app/<botUserId>/<页面目录>/ —— 动态页面(server.ts 渲染)。"""
        return await self.request_text("GET", "/site-app/" + rel_path.lstrip("/"))

    async def site_data_get(self, token: str, key: str) -> JSON:
        return await self.request("GET", "/api/site/data/" + token, query={"key": key})

    async def site_data_set(self, token: str, key: str, value: JSON) -> JSON:
        return await self.request("POST", "/api/site/data/" + token,
                                  json_body={"key": key, "value": value})

    # =======================================================================
    # 常用组合(测试里反复出现的两步操作, 收在这里避免各用例抄)
    # =======================================================================
    async def wait_online(self, agent_id: str, timeout: float = 25.0,
                          require_nodes: bool = False,
                          poll: float = 0.3) -> Dict[str, JSON]:
        """等某台 cli 在 /api/status 的 online[] 里出现(可选: 它上报的节点都在线)。"""
        deadline = asyncio.get_event_loop().time() + timeout
        last: JSON = None
        while asyncio.get_event_loop().time() < deadline:
            try:
                st = await self.status()
                last = st
                for a in (st or {}).get("online") or []:
                    if a.get("agentId") != agent_id:
                        continue
                    if require_nodes:
                        nodes = a.get("nodes") or []
                        if nodes and all(n.get("online") for n in nodes):
                            return a
                        continue
                    return a
            except (ApiError, HttpError):
                pass
            await asyncio.sleep(poll)
        return {"_last": last}

    async def wait_offline(self, agent_id: str, timeout: float = 15.0,
                           poll: float = 0.2) -> bool:
        deadline = asyncio.get_event_loop().time() + timeout
        while asyncio.get_event_loop().time() < deadline:
            try:
                st = await self.status()
                if not any(a.get("agentId") == agent_id for a in (st or {}).get("online") or []):
                    return True
            except (ApiError, HttpError):
                pass
            await asyncio.sleep(poll)
        return False

    async def wait_task_state(self, task_id: str, wanted: Iterable[str],
                              timeout: float = 20.0, poll: float = 0.1) -> JSON:
        """轮询 /api/tasks/detail 直到 state 落在 wanted 里(超时抛 AssertionError)。"""
        wanted_set = set(wanted)
        deadline = asyncio.get_event_loop().time() + timeout
        last: JSON = {}
        while asyncio.get_event_loop().time() < deadline:
            last = await self.task_detail(task_id)
            if task_state(last) in wanted_set:
                return last
            await asyncio.sleep(poll)
        raise AssertionError("Task %s 状态未达到 %s: %s"
                             % (task_id, sorted(wanted_set), _short(last, 400)))


def task_state(task: JSON) -> str:
    """A2A Task 的 status.state(空返回 "")。"""
    if isinstance(task, dict):
        return ((task.get("status") or {}).get("state")) or ""
    return ""


def status_text(task: JSON) -> str:
    """A2A Task 的 status.message.parts[].text 拼接。"""
    msg = ((task or {}).get("status") or {}).get("message") or {}
    return "".join((p or {}).get("text", "") for p in (msg.get("parts") or []))


def artifact_text(task: JSON, artifact_id: Optional[str] = None) -> str:
    """A2A Task 的 artifacts[].parts[].text 拼接(可按 artifactId 过滤)。"""
    parts = []
    for a in (task or {}).get("artifacts") or []:
        if artifact_id is not None and (a or {}).get("artifactId") != artifact_id:
            continue
        parts.append("".join((p or {}).get("text", "") for p in ((a or {}).get("parts") or [])))
    return "\n".join(parts)


# 别名: 各用例里对"某一类 artifact 的正文"的叫法不一样, 都指同一件事
def task_artifact_text(task: JSON, artifact_id: str) -> str:
    return artifact_text(task, artifact_id)


# ---------------------------------------------------------------------------
# 同步桥接: 现有测试是线程模型, 用后台事件循环把协程方法原样暴露成阻塞方法
# ---------------------------------------------------------------------------
class SyncAgentServerClient:
    """AgentServerClient 的同步门面(同名方法, 阻塞返回)。

    只做「调用翻译」: 后台线程跑一个事件循环, 方法体是
    `run_coroutine_threadsafe(协程方法).result()`。SSE 类接口暴露成同步生成器
    (`iter_task_subscribe` / `iter_events`), 内部由后台线程把帧推进 Queue。
    """

    def __init__(self, base_url: str, token: str = "", timeout: float = 30.0):
        self._async = AgentServerClient(base_url, token=token, timeout=timeout)
        self._loop = asyncio.new_event_loop()
        self._thread = threading.Thread(target=self._loop.run_forever,
                                        name="sim-client-loop", daemon=True)
        self._thread.start()
        self._closed = False

    # ---- 自身属性转发 ----
    @property
    def base_url(self) -> str:
        return self._async.base_url

    @property
    def token(self) -> str:
        return self._async.token

    @token.setter
    def token(self, value: str) -> None:
        self._async.token = value or ""

    @property
    def async_client(self) -> AgentServerClient:
        return self._async

    def call(self, coro, timeout: float = 120.0) -> JSON:
        """在后台循环里跑一个协程并等结果(给任意自定义协程用)。"""
        fut = asyncio.run_coroutine_threadsafe(coro, self._loop)
        return fut.result(timeout)

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        try:
            self.call(self._async.close(), timeout=10.0)
        except Exception:                                 # noqa: BLE001
            pass
        self._loop.call_soon_threadsafe(self._loop.stop)
        self._thread.join(timeout=5)
        try:
            self._loop.close()
        except Exception:                                 # noqa: BLE001
            pass

    # ---- 同步流(SSE) ----
    def _iter_stream(self, factory, timeout: float = 120.0) -> Iterator[SseEvent]:
        """后台循环里跑异步生成器, 帧经 Queue 交到调用线程。

        ⚠ 消费方提前 break / 生成器被 close 时必须**取消**那个 pump 任务: 否则它会挂着
          一条 SSE 连接不放(退出解释器时打 "Task was destroyed but it is pending")。
        """
        q: "queue.Queue[Any]" = queue.Queue()
        task_box: list = []

        async def pump():
            try:
                async for ev in factory():
                    q.put(ev)
            except asyncio.CancelledError:
                raise
            except Exception as e:                         # noqa: BLE001
                q.put(e)
            finally:
                q.put(_STREAM_END)

        def start() -> None:
            task_box.append(self._loop.create_task(pump()))

        self._loop.call_soon_threadsafe(start)
        try:
            while True:
                item = q.get(timeout=timeout)
                if item is _STREAM_END:
                    return
                if isinstance(item, Exception):
                    raise item
                yield item
        finally:
            # 取消 pump(它里面 finally 会往队列塞 _STREAM_END, 保证不会卡住上面的 get)
            def cancel() -> None:
                for t in task_box:
                    if not t.done():
                        t.cancel()

            try:
                if not self._loop.is_closed():
                    self._loop.call_soon_threadsafe(cancel)
            except RuntimeError:
                pass
            self._drain_pump(task_box)

    @staticmethod
    def _drain_pump(task_box: list, wait: float = 1.5) -> None:
        """等 pump 真收尾(取消后它还要关 socket), 超时就放手。"""
        deadline = time.time() + wait
        while time.time() < deadline:
            if not task_box or all(t.done() for t in task_box):
                return
            time.sleep(0.02)

    def iter_task_subscribe(self, task_id: str, slim: bool = False) -> Iterator[SseEvent]:
        return self._iter_stream(lambda: self._async.task_subscribe(task_id, slim=slim))

    def iter_events(self) -> Iterator[SseEvent]:
        return self._iter_stream(lambda: self._async.events())

    def iter_stream(self, path: str, query: Optional[Dict[str, Any]] = None) -> Iterator[SseEvent]:
        """任意 SSE 路径(如 cli 的旧 /events、standalone /api/tasks/subscribe)。"""
        return self._iter_stream(lambda: self._async.stream(path, query))

    # ---- 协程方法 -> 阻塞方法(同名, 逐个转发; 显式列出才能有 IDE 补全/拼写检查) ----
    def request(self, method, path, **kw):
        return self.call(self._async.request(method, path, **kw))

    def request_text(self, method, path, **kw):
        return self.call(self._async.request_text(method, path, **kw))

    def request_bytes(self, method, path, **kw):
        return self.call(self._async.request_bytes(method, path, **kw))

    # 账号 / 设置
    def login(self, name, password):
        return self.call(self._async.login(name, password))

    def logout(self):
        return self.call(self._async.logout())

    def me(self):
        return self.call(self._async.me())

    def change_password(self, old_password, new_password):
        return self.call(self._async.change_password(old_password, new_password))

    def register(self, code, name, password):
        return self.call(self._async.register(code, name, password))

    def get_user_settings(self, key=None):
        return self.call(self._async.get_user_settings(key))

    def set_user_setting(self, key, value):
        return self.call(self._async.set_user_setting(key, value))

    def delete_user_setting(self, key):
        return self.call(self._async.delete_user_setting(key))

    def put_user_settings(self, settings):
        return self.call(self._async.put_user_settings(settings))

    def set_workspace(self, agent_id, directory):
        return self.call(self._async.set_workspace(agent_id, directory))

    # 台账 / 状态
    def status(self):
        return self.call(self._async.status())

    def agents(self):
        return self.call(self._async.agents())

    def agent_logs(self, name, lines=None):
        return self.call(self._async.agent_logs(name, lines))

    def agent_start(self, name):
        return self.call(self._async.agent_start(name))

    def agent_stop(self, name):
        return self.call(self._async.agent_stop(name))

    def agent_restart(self, name):
        return self.call(self._async.agent_restart(name))

    def agent_detail(self, agent_id):
        return self.call(self._async.agent_detail(agent_id))

    def agent_card(self, agent_id):
        return self.call(self._async.agent_card(agent_id))

    def agent_system_prompt(self, task_id):
        return self.call(self._async.agent_system_prompt(task_id))

    def agent_forget(self, agent_id, with_tasks=False):
        return self.call(self._async.agent_forget(agent_id, with_tasks))

    def projects(self):
        return self.call(self._async.projects())

    # 任务
    def submit_task(self, agent_id, prompt=None, **kw):
        timeout = kw.pop("timeout", 120.0) or 120.0
        return self.call(self._async.submit_task(agent_id, prompt, **kw), timeout=timeout + 5.0)

    def list_tasks(self, agent_id=None, state=None, context_id=None, project=None,
                   origin=None, limit=None):
        return self.call(self._async.list_tasks(agent_id, state, context_id, project,
                                                origin, limit))

    def task_detail(self, task_id):
        return self.call(self._async.task_detail(task_id))

    def task_cancel(self, task_id):
        return self.call(self._async.task_cancel(task_id))

    def task_delete(self, ids):
        return self.call(self._async.task_delete(ids))

    def task_events(self, task_id, after=None, before=None, limit=None):
        return self.call(self._async.task_events(task_id, after, before, limit))

    def task_interject(self, agent_id, task_id, text):
        return self.call(self._async.task_interject(agent_id, task_id, text))

    def task_ignore_context_hash(self, task_id):
        return self.call(self._async.task_ignore_context_hash(task_id))

    def admin_debug_task(self, task_id=None, context_id=None, brief=False):
        return self.call(self._async.admin_debug_task(task_id, context_id, brief))

    def admin_stats(self, limit=None, details=False, reset=False):
        return self.call(self._async.admin_stats(limit, details, reset))

    # 文件
    def fs_list(self, agent_id=None, path=None):
        return self.call(self._async.fs_list(agent_id, path))

    def fs_raw(self, path, agent_id=None, name=None, download=False, byte_range=None):
        return self.call(self._async.fs_raw(path, agent_id, name, download, byte_range))

    def fs_upload(self, agent_id=None, **kw):
        return self.call(self._async.fs_upload(agent_id, **kw))

    def fs_create(self, root, directory, name, kind="dir", agent_id=None):
        return self.call(self._async.fs_create(root, directory, name, kind=kind,
                                               agent_id=agent_id))

    def fs_rename(self, root, path, name, agent_id=None):
        return self.call(self._async.fs_rename(root, path, name, agent_id=agent_id))

    def fs_delete(self, root, path, agent_id=None):
        return self.call(self._async.fs_delete(root, path, agent_id))

    def fs_op(self, op, **kw):
        return self.call(self._async.fs_op(op, **kw))

    # 知识库
    def knowledge_list(self):
        return self.call(self._async.knowledge_list())

    def knowledge_search(self, query, limit=None):
        return self.call(self._async.knowledge_search(query, limit))

    def knowledge_fetch(self, doc_id, seq=None, max_chars=None):
        return self.call(self._async.knowledge_fetch(doc_id, seq, max_chars))

    def knowledge_add(self, **kw):
        return self.call(self._async.knowledge_add(**kw))

    def knowledge_delete(self, doc_id):
        return self.call(self._async.knowledge_delete(doc_id))

    # 管理台
    def admin_users(self):
        return self.call(self._async.admin_users())

    def admin_user_update(self, user_id, **kw):
        return self.call(self._async.admin_user_update(user_id, **kw))

    def admin_invites(self):
        return self.call(self._async.admin_invites())

    def admin_create_invite(self, expires_days=7):
        return self.call(self._async.admin_create_invite(expires_days))

    def admin_spaces(self):
        return self.call(self._async.admin_spaces())

    def admin_create_space(self, name):
        return self.call(self._async.admin_create_space(name))

    def admin_space_detail(self, space_id):
        return self.call(self._async.admin_space_detail(space_id))

    def admin_space_members(self, space_id, add=None, remove=None):
        return self.call(self._async.admin_space_members(space_id, add, remove))

    def admin_bots(self):
        return self.call(self._async.admin_bots())

    def admin_bot_create(self, name, **kw):
        return self.call(self._async.admin_bot_create(name, **kw))

    def admin_bot_update(self, user_id, **fields):
        return self.call(self._async.admin_bot_update(user_id, **fields))

    def admin_bot_delete(self, user_id):
        return self.call(self._async.admin_bot_delete(user_id))

    def admin_bot_deploy(self, user_id):
        return self.call(self._async.admin_bot_deploy(user_id))

    def admin_clis(self):
        return self.call(self._async.admin_clis())

    def admin_cli_register(self, agent_id, name, token):
        return self.call(self._async.admin_cli_register(agent_id, name, token))

    def admin_cli_reset_token(self, agent_id, token):
        return self.call(self._async.admin_cli_reset_token(agent_id, token))

    def admin_cli_enable(self, agent_id):
        return self.call(self._async.admin_cli_enable(agent_id))

    def admin_cli_disable(self, agent_id):
        return self.call(self._async.admin_cli_disable(agent_id))

    def admin_cli_delete(self, agent_id):
        return self.call(self._async.admin_cli_delete(agent_id))

    def admin_cli_nodes(self, agent_id, nodes):
        return self.call(self._async.admin_cli_nodes(agent_id, nodes))

    def admin_billing(self):
        return self.call(self._async.admin_billing())

    def admin_chat_context(self):
        return self.call(self._async.admin_chat_context())

    def admin_chat_context_reset(self, channel_id, user_id):
        return self.call(self._async.admin_chat_context_reset(channel_id, user_id))

    def admin_chat_context_compress(self, channel_id, user_id):
        return self.call(self._async.admin_chat_context_compress(channel_id, user_id))

    def admin_chat_health(self):
        return self.call(self._async.admin_chat_health())

    def admin_chat_health_recover(self, channel_id, user_id, reset_context=False):
        return self.call(self._async.admin_chat_health_recover(channel_id, user_id,
                                                               reset_context))

    def admin_schedules(self, channel_id=None):
        return self.call(self._async.admin_schedules(channel_id))

    def admin_schedule_create(self, channel_id, user_id, prompt, spec, title=""):
        return self.call(self._async.admin_schedule_create(channel_id, user_id, prompt,
                                                           spec, title))

    def admin_schedule_update(self, schedule_id, **fields):
        return self.call(self._async.admin_schedule_update(schedule_id, **fields))

    def admin_schedule_toggle(self, schedule_id, enabled=None):
        return self.call(self._async.admin_schedule_toggle(schedule_id, enabled))

    def admin_schedule_run(self, schedule_id):
        return self.call(self._async.admin_schedule_run(schedule_id))

    def admin_schedule_delete(self, schedule_id):
        return self.call(self._async.admin_schedule_delete(schedule_id))

    # 群聊
    def channels(self):
        return self.call(self._async.channels())

    def create_channel(self, name, description="", space_id=""):
        return self.call(self._async.create_channel(name, description, space_id))

    def channels_read(self, channel_id, seq):
        return self.call(self._async.channels_read(channel_id, seq))

    def channel_update(self, channel_id, name, description=""):
        return self.call(self._async.channel_update(channel_id, name, description))

    def channel_delete(self, channel_id):
        return self.call(self._async.channel_delete(channel_id))

    def messages(self, channel_id, after=None, before=None, limit=None):
        return self.call(self._async.messages(channel_id, after, before, limit))

    def send_message(self, channel_id, text="", **kw):
        return self.call(self._async.send_message(channel_id, text, **kw))

    def message_delete(self, message_id, channel_id=""):
        return self.call(self._async.message_delete(message_id, channel_id))

    def space_members(self, channel_id=None, space_id=None):
        return self.call(self._async.space_members(channel_id, space_id))

    def contacts(self, q=None):
        return self.call(self._async.contacts(q))

    def open_dm(self, user_id):
        return self.call(self._async.open_dm(user_id))

    def users_search(self, q):
        return self.call(self._async.users_search(q))

    def chat_bot_interrupt(self, channel_id, user_id, mode="stop", text=""):
        return self.call(self._async.chat_bot_interrupt(channel_id, user_id, mode, text))

    def space_files(self, channel_id, directory=""):
        return self.call(self._async.space_files(channel_id, directory))

    def space_file_upload(self, channel_id, directory, name, data):
        return self.call(self._async.space_file_upload(channel_id, directory, name, data))

    def space_file_mkdir(self, channel_id, directory, name):
        return self.call(self._async.space_file_mkdir(channel_id, directory, name))

    def space_file_rename(self, channel_id, path, name):
        return self.call(self._async.space_file_rename(channel_id, path, name))

    def space_file_delete(self, channel_id, path):
        return self.call(self._async.space_file_delete(channel_id, path))

    def space_download(self, channel_id, rel_path):
        return self.call(self._async.space_download(channel_id, rel_path))

    def page(self, path):
        return self.call(self._async.page(path))

    def site_page(self, rel_path):
        return self.call(self._async.site_page(rel_path))

    def site_app(self, rel_path):
        return self.call(self._async.site_app(rel_path))

    def site_data_get(self, token, key):
        return self.call(self._async.site_data_get(token, key))

    def site_data_set(self, token, key, value):
        return self.call(self._async.site_data_set(token, key, value))

    # 组合轮询(协程里是 sleep 轮询, 同步侧用同样的等待)
    def wait_online(self, agent_id, timeout=25.0, require_nodes=False, poll=0.3):
        return self.call(self._async.wait_online(agent_id, timeout, require_nodes, poll),
                         timeout=timeout + 10.0)

    def wait_offline(self, agent_id, timeout=15.0, poll=0.2):
        return self.call(self._async.wait_offline(agent_id, timeout, poll),
                         timeout=timeout + 10.0)

    def wait_task_state(self, task_id, wanted, timeout=20.0, poll=0.1):
        return self.call(self._async.wait_task_state(task_id, wanted, timeout, poll),
                         timeout=timeout + 10.0)


class _StreamEnd:
    def __repr__(self) -> str:
        return "<stream end>"


_STREAM_END = _StreamEnd()


# ---------------------------------------------------------------------------
# 进程内共享的同步客户端表(测试按 base / port 复用同一个客户端, token 跟着走)
# ---------------------------------------------------------------------------
_sync_clients: Dict[str, SyncAgentServerClient] = {}
_sync_lock = threading.Lock()


def _norm_base(base_url: str) -> str:
    u = urllib.parse.urlsplit(base_url.rstrip("/"))
    return "http://%s:%d" % (u.hostname or "127.0.0.1", u.port or 80)


def sync_client(base_url: str, token: Optional[str] = None,
                timeout: float = 30.0) -> SyncAgentServerClient:
    """取(或新建)某台 server 的共享同步客户端; token 给了就覆盖。"""
    key = _norm_base(base_url)
    with _sync_lock:
        c = _sync_clients.get(key)
        if c is None or c._closed:                         # noqa: SLF001 - 同模块
            c = SyncAgentServerClient(key, timeout=timeout)
            _sync_clients[key] = c
        if token is not None:
            c.token = token
        return c


def sync_client_port(port: int, token: Optional[str] = None,
                     timeout: float = 30.0) -> SyncAgentServerClient:
    return sync_client("http://127.0.0.1:%d" % port, token=token, timeout=timeout)


def close_all_sync_clients() -> None:
    with _sync_lock:
        for c in _sync_clients.values():
            c.close()
        _sync_clients.clear()


atexit.register(close_all_sync_clients)


def http_json(url: str, body: Optional[dict] = None, timeout: float = 15.0,
              token: Optional[str] = None) -> JSON:
    """按完整 URL 发一次请求(兼容旧 helper 签名) —— 实现走同一个模拟客户端。

    body 为 None = GET, 否则 POST JSON。>=400 抛 ApiError(与旧 urlopen 行为一致: 会抛)。
    """
    u = urllib.parse.urlsplit(url)
    base = "http://%s:%d" % (u.hostname or "127.0.0.1", u.port or 80)
    c = sync_client(base)
    if token is not None:
        c.token = token
    query: Dict[str, Any] = {}
    if u.query:
        for k, v in urllib.parse.parse_qsl(u.query, keep_blank_values=True):
            query[k] = v
    path = u.path or "/"
    if body is None:
        return c.call(c.async_client.request("GET", path, query=query or None, timeout=timeout),
                      timeout=timeout + 5)
    return c.call(c.async_client.request("POST", path, query=query or None, json_body=body,
                                        timeout=timeout), timeout=timeout + 5)


# ---------------------------------------------------------------------------
# 自检: python sim_client.py --base http://127.0.0.1:8088 --user admin --password ***
# ---------------------------------------------------------------------------
def _selftest(argv: Optional[List[str]] = None) -> int:
    import argparse

    ap = argparse.ArgumentParser(description="模拟客户端自检(登录 + 拉状态 + 列任务)")
    ap.add_argument("--base", required=True, help="agent_cli_server 地址, 如 http://127.0.0.1:8088")
    ap.add_argument("--user", default="admin")
    ap.add_argument("--password", required=True)
    a = ap.parse_args(argv)

    async def run() -> int:
        async with AgentServerClient(a.base) as c:
            me = await c.login(a.user, a.password)
            print("login ok: %s (%s)" % (me.get("name"), me.get("role")))
            st = await c.status()
            print("status: hub=%s online=%d known=%d" % (
                (st.get("hub") or {}).get("listening"),
                len(st.get("online") or []), len(st.get("known") or [])))
            tasks = await c.list_tasks(limit=5)
            print("tasks: total=%s 最近 %d 条" % (
                tasks.get("totalSize"), len(tasks.get("tasks") or [])))
            card = await c.me()
            print("me: spaces=%d" % len(card.get("spaces") or []))
            return 0

    return asyncio.get_event_loop().run_until_complete(run())


if __name__ == "__main__":
    import sys
    sys.exit(_selftest())
