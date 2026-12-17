#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""OpenAI-compatible 图片输入最小 demo。

用法(端点/模型/token 全部由命令行传入, 不写进文件):
  python tools/vision_demo.py --url https://host:port/v1/chat/completions \
      --model <model> --token <token> --image path/to.png \
      --prompt "图里写了什么?"

发送 shape 与 JZAgent 一致: messages[].content = [text part, image_url part]。
"""
from __future__ import annotations

import argparse
import base64
import json
import mimetypes
import ssl
import sys
import urllib.error
import urllib.request


def make_data_url(path: str) -> str:
    mime, _ = mimetypes.guess_type(path)
    if not mime or not mime.startswith("image/"):
        mime = "image/png"
    with open(path, "rb") as f:
        b64 = base64.b64encode(f.read()).decode("ascii")
    return "data:%s;base64,%s" % (mime, b64)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", required=True)
    ap.add_argument("--model", required=True)
    ap.add_argument("--image", required=True)
    ap.add_argument("--token", default="")
    ap.add_argument("--prompt", default="请描述这张图片里的主要文字和图形。")
    ap.add_argument("--max-tokens", type=int, default=256)
    ap.add_argument("--insecure", action="store_true", help="跳过 TLS 证书校验(自签证书用)")
    ap.add_argument("--stream", action="store_true", help="用 SSE 流式输出")
    args = ap.parse_args()

    data_url = make_data_url(args.image)
    body = {
        "model": args.model,
        "messages": [{
            "role": "user",
            "content": [
                {"type": "text", "text": args.prompt},
                {"type": "image_url", "image_url": {"url": data_url}},
            ],
        }],
        "max_tokens": args.max_tokens,
        "stream": args.stream,
    }
    headers = {"Content-Type": "application/json"}
    if args.token:
        headers["Authorization"] = "Bearer " + args.token

    ctx = ssl._create_unverified_context() if args.insecure else None
    req = urllib.request.Request(args.url, data=json.dumps(body).encode("utf-8"), headers=headers)
    try:
        with urllib.request.urlopen(req, context=ctx, timeout=180) as resp:
            text = resp.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as e:
        text = e.read().decode("utf-8", "replace") if e.fp else ""
        print("[vision-demo] HTTP %s: %s" % (e.code, text[:1000]), file=sys.stderr)
        return 1
    except Exception as e:
        print("[vision-demo] 请求失败: %s" % e, file=sys.stderr)
        return 1

    if args.stream:
        for line in text.splitlines():
            if line.startswith("data:") and "[DONE]" not in line:
                try:
                    j = json.loads(line[5:].strip())
                    delta = j.get("choices", [{}])[0].get("delta", {})
                    if delta.get("content"):
                        sys.stdout.write(delta["content"])
                except Exception:
                    pass
        print()
    else:
        try:
            j = json.loads(text)
            print(j["choices"][0]["message"]["content"])
            print("[usage]", json.dumps(j.get("usage", {}), ensure_ascii=False))
        except Exception:
            print(text[:2000])
    return 0


if __name__ == "__main__":
    sys.exit(main())
