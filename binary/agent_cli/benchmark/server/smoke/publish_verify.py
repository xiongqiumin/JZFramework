#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""smoke_publish 用例的 verify（纯 HTTP）。

bot 已用 file_sync 工具把 hello.txt 推到 server 的群空间(default)。本脚本验证整条链路:
  1) 管理员带 token GET /space/<channel>/default/hello.txt 返回 200 且内容含 Publish-Smoke-OK
     —— 证明: file_sync 工具 → FileTrans 推送到 server → 落盘到群空间 → 下载路由可读;
  2) 不带 token 访问同一链接返回 302(跳登录) —— 权限门没失效。
"""
import argparse
import json
import sys
import urllib.error
import urllib.parse
import urllib.request

CASE_MARK = "Publish-Smoke-OK"


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None   # 不跟随 302/301: 未登录访问应停在重定向响应上


def http_get(url, token=None, timeout=15, follow_redirects=True):
    headers = {"Accept": "*/*"}
    if token:
        headers["Authorization"] = "Bearer " + token
    opener = urllib.request.build_opener(_NoRedirect())
    req = urllib.request.Request(url, headers=headers, method="GET")
    try:
        with opener.open(req, timeout=timeout) as r:
            return r.status, r.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as e:
        return e.code, (e.read().decode("utf-8", "replace") if e.fp else "")
    except urllib.error.URLError as e:
        raise RuntimeError("request failed %s: %s" % (url, e))


def require(cond, msg):
    if not cond:
        raise RuntimeError(msg)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", required=True)
    ap.add_argument("--channel", required=True)
    ap.add_argument("--token", required=True)
    args = ap.parse_args()

    base = args.server.rstrip("/")
    url = "%s/space/%s/default/hello.txt" % (base, urllib.parse.quote(args.channel))

    # 1) 管理员带 token 可下载且内容正确
    st, body = http_get(url, token=args.token)
    require(st == 200, "带 token 下载链接 -> %s(应 200)" % st)
    require(CASE_MARK in body, "下载内容缺少标记 %r" % CASE_MARK)

    # 2) 未登录 → 302 跳登录(不是直接吐内容)
    st2, _ = http_get(url)
    require(st2 == 302, "未登录访问 -> %s(应 302)" % st2)

    print("[publish-verify] OK url=%s" % url)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (RuntimeError, OSError, ValueError) as e:
        print("[publish-verify] FAIL: " + str(e).encode("unicode_escape").decode("ascii"),
              file=sys.stderr)
        sys.exit(1)
