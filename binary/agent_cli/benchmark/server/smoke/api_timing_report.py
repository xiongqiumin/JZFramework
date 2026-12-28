#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""在线 server API 耗时分析报告(只读探测, 不改业务数据)。

与 smoke/crowd_*.py 的区别:
  · crowd_* 是配合 agent_server_test + 假 LLM 的离线正确性冒烟(测群消息延迟/不丢消息);
  · 本脚本直接访问**一个已经在跑的在线 server**, 主动并发探测各 API, 再结合
    server 端 /api/admin/stats 的分步统计, 生成一份"哪个接口慢、慢在哪一步"的报告。

用法(密码也可从环境变量 JZ_ADMIN_PASSWORD 读, 不写进命令行历史):
    python .../api_timing_report.py --server http://127.0.0.1:8089 --name admin --password XXX
    python .../api_timing_report.py --server http://127.0.0.1:8089 --name admin \
        --password XXX --concurrency 20 --rounds 5 --out report.md
    python .../api_timing_report.py ... --reset        # 探测前先清 server 端累计统计
    python .../api_timing_report.py ... --no-probe     # 只看 server 端已有统计, 不主动发请求

报告内容:
  1) 客户端实测: 每个接口在给定并发下的 p50/p95/p99/max/avg/错误数;
  2) server 端统计: /api/admin/stats 的 count/avg/max/total + 各分步(step)耗时;
  3) 瓶颈提示: 每个接口里占比最高的分步, 方便定位是读状态/解析/序列化还是等待。
"""
import argparse
import datetime
import json
import os
import sys
import time
from concurrent.futures import ThreadPoolExecutor

from history_client import VerifyError, http_json, require, safe

# 默认探测的只读接口; detail/events 需要 taskId, 运行时从 /api/tasks 取第一条补上
BASE_PROBES = (
    ("list", "/api/tasks?limit=50&origin=user"),
    ("status", "/api/status"),
    ("agents", "/api/agents"),
    ("admin/bots", "/api/admin/bots"),
    ("admin/clis", "/api/admin/clis"),
    ("admin/users", "/api/admin/users"),
)


def pct(sorted_ms, p):
    if not sorted_ms:
        return 0.0
    k = min(len(sorted_ms) - 1, int(round((len(sorted_ms) - 1) * p)))
    return sorted_ms[k]


def stats_of(ms):
    if not ms:
        return dict(n=0, avg=0.0, p50=0.0, p95=0.0, p99=0.0, max=0.0)
    s = sorted(ms)
    return dict(n=len(s), avg=sum(s) / len(s), p50=pct(s, 0.50),
                p95=pct(s, 0.95), p99=pct(s, 0.99), max=s[-1])


def login(base, name, password):
    st, j = http_json("POST", base + "/api/auth/login",
                      body={"name": name, "password": password}, timeout=15)
    require(st == 200, "登录失败: HTTP %s %s" % (st, safe(j)))
    tok = (j or {}).get("token") or ""
    require(tok, "登录响应没有 token")
    return tok


def get_json(base, token, path, timeout=60):
    st, j = http_json("GET", base + path, token=token, timeout=timeout)
    require(st == 200, "GET %s -> HTTP %s %s" % (path, st, safe(j)))
    return j


def build_probes(base, token, include_heavy):
    probes = list(BASE_PROBES)
    if include_heavy:
        tasks = (get_json(base, token, "/api/tasks?limit=50&origin=user") or {}).get("tasks") or []
        if tasks:
            tid = tasks[0].get("id") or ""
            if tid:
                probes.append(("detail", "/api/tasks/detail?id=" + tid))
                probes.append(("events", "/api/tasks/events?id=" + tid + "&limit=200"))
    return probes


def probe_all(base, token, probes, concurrency, rounds):
    """对每个接口发 concurrency*rounds 个请求, 记录客户端墙钟耗时。"""
    def one(path):
        t0 = time.perf_counter()
        err = ""
        try:
            st, _ = http_json("GET", base + path, token=token, timeout=60)
            if st != 200:
                err = "HTTP %s" % st
        except Exception as e:  # noqa: BLE001
            err = str(e)
        return (time.perf_counter() - t0) * 1000.0, err

    results = []
    total = concurrency * rounds
    for label, path in probes:
        t0 = time.perf_counter()
        with ThreadPoolExecutor(max_workers=concurrency) as ex:
            out = list(ex.map(lambda _: one(path), range(total)))
        wall = (time.perf_counter() - t0) * 1000.0
        ms = [d for d, _ in out]
        errs = [e for _, e in out if e]
        st = stats_of(ms)
        st.update(label=label, path=path, wall=wall, errors=len(errs),
                  errSample=errs[0] if errs else "")
        results.append(st)
    return results


def collect_server_stats(base, token):
    return (get_json(base, token, "/api/admin/stats") or {}).get("apis") or []


def fmt_row(cells, widths):
    return "  ".join(("%-*s" % (w, c)) for c, w in zip(cells, widths))


def render_details(details, top_n=20):
    """单次请求明细: 按耗时降序取最慢的 top_n 条 + 总数。"""
    lines = []
    lines.append("--- 4) 最近单次请求明细(共 %d 条, 最慢 %d 条) ---" % (len(details), top_n))
    w = (22, 9, 16)
    lines.append(fmt_row(("api", "totalMs", "steps"), w))
    for d in sorted(details, key=lambda x: -x.get("totalMs", 0))[:top_n]:
        steps = ", ".join("%s=%s" % (s["name"], s["ms"]) for s in (d.get("steps") or []))
        lines.append(fmt_row((d["api"], "%.1f" % d["totalMs"], steps[:110]), w))
    lines.append("")
    return "\n".join(lines)


def render_report(base, name, concurrency, rounds, client_rows, server_apis, reset, details=None):
    lines = []
    lines.append("=== 在线 server API 耗时报告 ===")
    lines.append("时间: %s  server: %s  账号: %s" %
                 (datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S"), base, name))
    lines.append("客户端探测: 并发=%d  每接口请求数=%d%s" %
                 (concurrency, concurrency * rounds, "  (探测前已 reset server 统计)" if reset else ""))
    lines.append("")

    if client_rows:
        lines.append("--- 1) 客户端实测(含网络/排队/服务端处理) ---")
        w = (12, 7, 8, 8, 8, 8, 8, 9, 6)
        lines.append(fmt_row(("接口", "n", "avg", "p50", "p95", "p99", "max", "wall", "err"), w))
        for r in client_rows:
            lines.append(fmt_row((
                r["label"], r["n"], "%.1f" % r["avg"], "%.1f" % r["p50"],
                "%.1f" % r["p95"], "%.1f" % r["p99"], "%.1f" % r["max"],
                "%.0f" % r["wall"], r["errors"]),
                w))
        lines.append("(单位 ms; wall = 这一批请求总墙钟时间)")
        lines.append("")

    lines.append("--- 2) server 端累计统计(/api/admin/stats) ---")
    w = (34, 7, 9, 9, 9, 9)
    lines.append(fmt_row(("api", "count", "avgMs", "maxMs", "totalMs", "lastMs"), w))
    for a in sorted(server_apis, key=lambda x: -x.get("totalMs", 0)):
        lines.append(fmt_row((
            a["api"], a["count"], "%.1f" % a["avgMs"], a["maxMs"],
            a["totalMs"], a["lastMs"]), w))
    lines.append("")

    lines.append("--- 3) 分步耗时(每个接口里最占时间的步在最前) ---")
    for a in sorted(server_apis, key=lambda x: -x.get("totalMs", 0)):
        steps = a.get("steps") or []
        if not steps:
            continue
        lines.append("  %s  (count=%d)" % (a["api"], a["count"]))
        for s in sorted(steps, key=lambda x: -x.get("totalMs", 0)):
            share = (100.0 * s["totalMs"] / a["totalMs"]) if a.get("totalMs") else 0.0
            lines.append("      %-24s avg=%7.1fms  max=%7dms  total=%9dms  %5.1f%%" %
                         (s["name"], s["avgMs"], s["maxMs"], s["totalMs"], share))
    lines.append("")
    if details:
        lines.append(render_details(details))
    return "\n".join(lines)


def main(argv=None):
    ap = argparse.ArgumentParser(description="在线 server API 耗时分析(只读)")
    ap.add_argument("--server", default="http://127.0.0.1:8089", help="server 基址")
    ap.add_argument("--name", default="admin", help="管理员账号")
    ap.add_argument("--password", default=os.environ.get("JZ_ADMIN_PASSWORD", ""),
                    help="密码(默认取环境变量 JZ_ADMIN_PASSWORD)")
    ap.add_argument("--concurrency", type=int, default=1, help="每接口并发数(默认 1)")
    ap.add_argument("--rounds", type=int, default=3, help="每并发重复轮数(默认 3)")
    ap.add_argument("--no-heavy", action="store_true", help="不探测 detail/events 大响应接口")
    ap.add_argument("--no-probe", action="store_true", help="只输出 server 端已有统计, 不主动发请求")
    ap.add_argument("--reset", action="store_true", help="探测前 reset server 端累计统计")
    ap.add_argument("--details", action="store_true", help="附带最近单次请求明细(最多 1000 条, 展示最慢 20 条)")
    ap.add_argument("--out", default="", help="把报告写到文件(如 report.md)")
    args = ap.parse_args(argv)

    require(args.password, "需要 --password 或环境变量 JZ_ADMIN_PASSWORD")
    base = args.server.rstrip("/")
    token = login(base, args.name, args.password)
    if args.reset:
        get_json(base, token, "/api/admin/stats?reset=1")

    client_rows = []
    if not args.no_probe:
        probes = build_probes(base, token, not args.no_heavy)
        client_rows = probe_all(base, token, probes,
                                max(1, args.concurrency), max(1, args.rounds))

    stats = get_json(base, token, "/api/admin/stats?details=1") if args.details else \
        {"apis": collect_server_stats(base, token)}
    server_apis = stats.get("apis") or []
    details = stats.get("details") or []
    report = render_report(base, args.name, max(1, args.concurrency),
                           max(1, args.rounds), client_rows, server_apis, args.reset, details)
    print(report)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as f:
            f.write(report)
        print("[report] 已写入 " + args.out)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (VerifyError, OSError, ValueError, KeyError, TypeError) as e:
        print("[api-timing-report] FAIL: " + safe(e), file=sys.stderr)
        sys.exit(1)
