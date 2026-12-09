#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""smoke_space_files 用例的 verify(纯 HTTP, 不接模型)。

模拟浏览器里「群文件」右栏的全套基础操作, 起点是一个**从没上传过东西的群**:
  1) 空群列表: 群空间目录还不存在时, GET /api/space/files 也要 200 + 空数组
     (不能报"目录不存在", 前端要能显示"还没有文件");
  2) 在根目录新建文件夹 —— 就是之前"群里没文件时新建文件夹没成功"的那一步,
     群空间根目录此时还不存在, 必须先建出来;
  3) 在子目录里再建一级(证明 dir 参数按相对路径生效);
  4) 上传文件到根 + 子目录(浏览器走 JSON + base64, 与前端一致);
  5) 列表断言: 根有文件夹和文件, 子目录有子文件夹和文件;
  6) 下载: 带 token 200 且内容正确; 不带 token 302(跳登录) —— 权限门没失效;
  7) 重命名文件, 列表跟着变;
  8) 同名文件夹再建一次 -> 400(错误路径不被吞掉);
  9) 删除文件夹(递归) + 删除文件, 最终回到空列表(空态可重复进入)。
"""
import argparse
import base64
import json
import sys
import urllib.error
import urllib.parse
import urllib.request

MARK = "Space-Files-Smoke-OK"


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None   # 不跟随 302/301: 未登录访问应停在重定向响应上


def http_json(method, url, body=None, token=None, timeout=20):
    data = None
    headers = {"Accept": "application/json"}
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    if token:
        headers["Authorization"] = "Bearer " + token
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    opener = urllib.request.build_opener(_NoRedirect())
    try:
        with opener.open(req, timeout=timeout) as r:
            text = r.read().decode("utf-8", "replace")
            try:
                return r.status, json.loads(text)
            except ValueError:
                return r.status, text
    except urllib.error.HTTPError as e:
        text = e.read().decode("utf-8", "replace") if e.fp else ""
        try:
            return e.code, json.loads(text)
        except ValueError:
            return e.code, text


def http_raw(url, token=None, timeout=20):
    headers = {"Accept": "*/*"}
    if token:
        headers["Authorization"] = "Bearer " + token
    req = urllib.request.Request(url, headers=headers, method="GET")
    opener = urllib.request.build_opener(_NoRedirect())
    try:
        with opener.open(req, timeout=timeout) as r:
            return r.status, r.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as e:
        return e.code, (e.read().decode("utf-8", "replace") if e.fp else "")


def require(cond, msg):
    if not cond:
        raise RuntimeError(msg)


def names(items):
    return sorted(x.get("name", "") for x in (items or []))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", required=True)
    ap.add_argument("--channel", required=True)
    ap.add_argument("--token", required=True)
    args = ap.parse_args()

    base = args.server.rstrip("/")
    cid = urllib.parse.quote(args.channel)
    api = "%s/api/space/files" % base

    def listing(rel_dir=""):
        url = "%s?channelId=%s&dir=%s" % (api, cid, urllib.parse.quote(rel_dir))
        st, j = http_json("GET", url, token=args.token)
        require(st == 200 and isinstance(j, dict), "列表(%r) -> %s %s" % (rel_dir, st, j))
        return j

    # 1) 空群: 群空间目录还不存在, 也要当空目录返回
    j = listing("")
    require(j.get("dirs") == [] and j.get("files") == [],
            "新群列表应为空, 实际 dirs=%r files=%r" % (j.get("dirs"), j.get("files")))

    # 2) 根目录新建文件夹(群空间根目录此刻还不存在)
    st, j = http_json("POST", api + "/mkdir",
                      {"channelId": args.channel, "dir": "", "name": "smoke-dir"},
                      token=args.token)
    require(st == 200 and isinstance(j, dict) and j.get("path") == "smoke-dir",
            "根目录新建文件夹 -> %s %s" % (st, j))
    j = listing("")
    require("smoke-dir" in names(j.get("dirs")), "新建的文件夹不在列表里: %r" % j.get("dirs"))

    # 3) 子目录再建一级
    st, j = http_json("POST", api + "/mkdir",
                      {"channelId": args.channel, "dir": "smoke-dir", "name": "sub"},
                      token=args.token)
    require(st == 200 and isinstance(j, dict) and j.get("path") == "smoke-dir/sub",
            "子目录新建文件夹 -> %s %s" % (st, j))

    # 4) 上传: 根 + 子目录(JSON + base64, 与前端上传一致)
    payload = base64.b64encode((MARK + "\n").encode("utf-8")).decode("ascii")
    st, j = http_json("POST", api + "/upload",
                      {"channelId": args.channel, "dir": "", "name": "smoke.txt", "data": payload},
                      token=args.token)
    require(st == 200 and isinstance(j, dict) and j.get("path") == "smoke.txt",
            "上传到根目录 -> %s %s" % (st, j))
    st, j = http_json("POST", api + "/upload",
                      {"channelId": args.channel, "dir": "smoke-dir",
                       "name": "nested.txt", "data": payload},
                      token=args.token)
    require(st == 200 and isinstance(j, dict) and j.get("path") == "smoke-dir/nested.txt",
            "上传到子目录 -> %s %s" % (st, j))

    # 5) 列表: 根有 smoke-dir + smoke.txt; 子目录有 sub + nested.txt
    j = listing("")
    require("smoke-dir" in names(j.get("dirs")), "根列表缺 smoke-dir: %r" % j.get("dirs"))
    require("smoke.txt" in names(j.get("files")), "根列表缺 smoke.txt: %r" % j.get("files"))
    j = listing("smoke-dir")
    require("sub" in names(j.get("dirs")), "子目录列表缺 sub: %r" % j.get("dirs"))
    require("nested.txt" in names(j.get("files")), "子目录列表缺 nested.txt: %r" % j.get("files"))

    # 6) 下载: 带 token 200 + 内容; 未登录 302
    dl = "%s/space/%s/smoke-dir/nested.txt" % (base, cid)
    st, body = http_raw(dl, token=args.token)
    require(st == 200 and MARK in body, "带 token 下载 -> %s(应 200 且含 %r)" % (st, MARK))
    st2, _ = http_raw(dl)
    require(st2 == 302, "未登录下载 -> %s(应 302)" % st2)

    # 7) 重命名
    st, j = http_json("POST", api + "/rename",
                      {"channelId": args.channel, "path": "smoke.txt", "name": "renamed.txt"},
                      token=args.token)
    require(st == 200 and isinstance(j, dict) and j.get("path") == "renamed.txt",
            "重命名 -> %s %s" % (st, j))
    j = listing("")
    require("renamed.txt" in names(j.get("files")) and "smoke.txt" not in names(j.get("files")),
            "重命名后列表不对: %r" % j.get("files"))

    # 8) 同名文件夹再建一次: 必须报错(400), 不能被当成成功吞掉
    st, j = http_json("POST", api + "/mkdir",
                      {"channelId": args.channel, "dir": "", "name": "smoke-dir"},
                      token=args.token)
    require(st == 400, "重复建同名文件夹 -> %s(应 400): %s" % (st, j))

    # 9) 删除文件夹(递归) + 删除文件 -> 回到空态
    st, j = http_json("POST", api + "/delete",
                      {"channelId": args.channel, "path": "smoke-dir"}, token=args.token)
    require(st == 200, "删除文件夹 -> %s %s" % (st, j))
    st, j = http_json("POST", api + "/delete",
                      {"channelId": args.channel, "path": "renamed.txt"}, token=args.token)
    require(st == 200, "删除文件 -> %s %s" % (st, j))
    j = listing("")
    require(j.get("dirs") == [] and j.get("files") == [],
            "删除后应回到空列表, 实际 dirs=%r files=%r" % (j.get("dirs"), j.get("files")))

    print("[space-files-verify] OK channel=%s" % args.channel)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (RuntimeError, OSError, ValueError) as e:
        print("[space-files-verify] FAIL: " + str(e).encode("unicode_escape").decode("ascii"),
              file=sys.stderr)
        sys.exit(1)
