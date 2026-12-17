#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""smoke_dir_sync 的 setup(纯 HTTP): 先在群空间目标目录塞一个"多余文件"。

后续 bot 用 file_sync push_dir_sync 同步整个本地目录时, 这个文件必须被删掉 ——
这正是 push_dir_sync 与 push_dir 的区别(同步语义 = 远端多余文件也删除)。
"""
import argparse
import base64
import json
import sys
import urllib.error
import urllib.request

STALE_NAME = "stale.txt"
STALE_MARK = "DIR-SYNC-STALE-SHOULD-BE-GONE"


def http_json(method, url, body=None, token=None, timeout=20):
    data = None
    headers = {"Accept": "application/json"}
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    if token:
        headers["Authorization"] = "Bearer " + token
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            text = resp.read().decode("utf-8", "replace")
            try:
                return resp.status, json.loads(text)
            except ValueError:
                return resp.status, text
    except urllib.error.HTTPError as e:
        text = e.read().decode("utf-8", "replace") if e.fp else ""
        try:
            return e.code, json.loads(text)
        except ValueError:
            return e.code, text


def main() -> int:
    ap = argparse.ArgumentParser()
    # agent_server_test 的 setup 固定传这一组参数; 本用例只用前三个, 其余声明了才不会被 argparse 拒
    ap.add_argument("--server", required=True)
    ap.add_argument("--token", required=True)
    ap.add_argument("--channel", required=True)
    ap.add_argument("--space", default="")
    ap.add_argument("--bot", default="")
    ap.add_argument("--bot-name", default="")
    ap.add_argument("--admin-name", default="")
    ap.add_argument("--customer-token", default="")
    ap.add_argument("--customer-id", default="")
    ap.add_argument("--customer-name", default="")
    ap.add_argument("--root", default="")
    ap.add_argument("--data", default="")
    args = ap.parse_args()

    api = args.server.rstrip("/") + "/api/space/files"
    payload = base64.b64encode((STALE_MARK + "\n").encode("utf-8")).decode("ascii")
    st, body = http_json("POST", api + "/upload", {
        "channelId": args.channel,
        "dir": "default/smoke_sync",
        "name": STALE_NAME,
        "data": payload,
    }, token=args.token)
    if st != 200 or not isinstance(body, dict) or body.get("path") != "default/smoke_sync/" + STALE_NAME:
        raise RuntimeError("预置多余文件失败: %s %s" % (st, body))

    print("[dir-sync-setup] stale=%s" % body["path"])
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (RuntimeError, OSError, ValueError) as e:
        print("[dir-sync-setup] FAIL: " + str(e).encode("unicode_escape").decode("ascii"),
              file=sys.stderr)
        sys.exit(1)
