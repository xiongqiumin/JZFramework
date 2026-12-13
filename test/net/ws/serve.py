#!/usr/bin/env python
# =============================================================================
# wasm(浏览器)联调用的静态服务器 —— 提供 COOP/COEP 头 + 收集页面回报。
#
# 为什么需要它: wasm 构建是 -pthread -sPROXY_TO_PTHREAD, 浏览器起 pthread 要求
# 跨源隔离(SharedArrayBuffer), 也就是每个响应都要带:
#   Cross-Origin-Opener-Policy: same-origin
#   Cross-Origin-Embedder-Policy: require-corp
#
# 用法:
#   python serve.py --root <build>/bin --bridge <repo>/JZNet/browser [--port 8765]
# 页面: http://127.0.0.1:8765/index.html?url=ws://127.0.0.1:18111&token=...
# 回报:
#   GET /log?...     页面 print / 诊断行(原样打到 stdout)
#   GET /report?ok=.. 客户端结论(打到 stdout, 并写进 --report 文件, 便于脚本轮询)
# =============================================================================
import argparse
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs, unquote


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True, help="emcc 产物目录(含 index.html / jznet_ws_client.js)")
    ap.add_argument("--bridge", required=True, help="JZNet/browser(jz_net_bridge.js 所在目录)")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--report", default="", help="把 /report 的结论写进这个文件(脚本轮询用)")
    args = ap.parse_args()

    root = os.path.abspath(args.root)
    bridge = os.path.abspath(args.bridge)
    report_file = os.path.abspath(args.report) if args.report else ""

    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def _cors_isolate(self):
            # 跨源隔离: wasm pthread / SharedArrayBuffer 的前提
            self.send_header("Cross-Origin-Opener-Policy", "same-origin")
            self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
            self.send_header("Cache-Control", "no-store")

        def _reply_text(self, code, text):
            body = text.encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self._cors_isolate()
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            u = urlparse(self.path)
            q = parse_qs(u.query)

            if u.path == "/report":
                ok = (q.get("ok") or ["0"])[0]
                msg = unquote((q.get("msg") or [""])[0])
                line = "REPORT ok=%s msg=%s" % (ok, msg)
                print(line, flush=True)
                if report_file:
                    with open(report_file, "a", encoding="utf-8") as f:
                        f.write(line + "\n")
                self._reply_text(200, "ok")
                return

            if u.path == "/log":
                print("PAGE " + unquote((q.get("line") or [""])[0]), flush=True)
                self._reply_text(200, "ok")
                return

            if u.path.startswith("/bridge/"):
                base, path = bridge, u.path[len("/bridge/"):]
                mime = "application/javascript"
            else:
                base, path = root, u.path.lstrip("/") or "index.html"
                # 静态文件只服务这三种, 别的类型不需要(跑用例足够)
                if path.endswith(".html"):
                    mime = "text/html; charset=utf-8"
                elif path.endswith(".js"):
                    mime = "application/javascript"
                elif path.endswith(".wasm"):
                    mime = "application/wasm"
                else:
                    mime = "application/octet-stream"

            full = os.path.abspath(os.path.join(base, path))
            if not full.startswith(base) or not os.path.isfile(full):
                self._reply_text(404, "not found: " + path)
                return

            with open(full, "rb") as f:
                data = f.read()
            self.send_response(200)
            self.send_header("Content-Type", mime)
            self.send_header("Content-Length", str(len(data)))
            self._cors_isolate()
            self.end_headers()
            self.wfile.write(data)

        def log_message(self, fmt, *a):
            pass  # 自己的 /log /report 已经打在 stdout, 别刷访问日志

    srv = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    print("SERVE http://127.0.0.1:%d/index.html  root=%s bridge=%s" % (args.port, root, bridge),
          flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        srv.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
