#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""smoke_dir_sync 的 verify(纯 HTTP)。

bot 已用 file_sync push_dir_sync 把本地 smoke_sync/ 推到群空间 default/smoke_sync:
  1) 目录列表恰好 a.txt + b.txt —— 两个新文件都到了, setup 预置的 stale.txt 被删掉
     (push_dir 只加不删, push_dir_sync 才会删多余文件);
  2) 两个文件都能下载且内容正确(证明是完整内容, 不是空壳/截断);
  3) 未登录访问下载链接仍 302(权限门没被同步链路绕过)。
"""
import argparse
import json
import sys
import urllib.error
import urllib.parse
import urllib.request

A_MARK = "DIR-SYNC-A-OK"
B_MARK = "DIR-SYNC-B-OK"
STALE_NAME = "stale.txt"


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def http_get(url, token=None, timeout=15):
    headers = {"Accept": "*/*"}
    if token:
        headers["Authorization"] = "Bearer " + token
    opener = urllib.request.build_opener(_NoRedirect())
    req = urllib.request.Request(url, headers=headers, method="GET")
    try:
        with opener.open(req, timeout=timeout) as resp:
            return resp.status, resp.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as e:
        return e.code, (e.read().decode("utf-8", "replace") if e.fp else "")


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
    cid = urllib.parse.quote(args.channel)
    api = "%s/api/space/files?channelId=%s&dir=%s" % (
        base, cid, urllib.parse.quote("default/smoke_sync"))

    st, text = http_get(api, token=args.token)
    require(st == 200, "列目录 -> %s %s" % (st, text[:200]))
    info = json.loads(text)
    names = sorted(x.get("name", "") for x in (info.get("files") or []))
    require(names == ["a.txt", "b.txt"],
            "同步后文件应恰好 a.txt,b.txt(stale 须被删), 实际 %r" % names)

    for name, mark in (("a.txt", A_MARK), ("b.txt", B_MARK)):
        url = "%s/space/%s/default/smoke_sync/%s" % (base, cid, name)
        st, body = http_get(url, token=args.token)
        require(st == 200, "下载 %s -> %s" % (name, st))
        require(mark in body, "%s 内容缺少标记 %r" % (name, mark))
        st2, _ = http_get(url)
        require(st2 == 302, "%s 未登录访问 -> %s(应 302)" % (name, st2))

    print("[dir-sync-verify] OK channel=%s files=%r" % (args.channel, names))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (RuntimeError, OSError, ValueError) as e:
        print("[dir-sync-verify] FAIL: " + str(e).encode("unicode_escape").decode("ascii"),
              file=sys.stderr)
        sys.exit(1)
