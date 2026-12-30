#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""tasks.db 任务统计（只读；不改库、不解析 ctx / payload_json 内部格式）。

数据源与分层:
    db_edit.py 封装所有数据库接口 —— 本脚本只调 db_edit.query_task_rows() 取任务行,
    自己不碰 sqlite、不做写操作, 也不解析 ctx / payload_json(内部格式不稳定)。
    统计用的是 tasks 表的稳定列 + usage_json / billing_json 里的汇总字段。

这一版能统计的(均来自 tasks.db 现有字段, 无逐轮推理耗时):
    按 model_name 分组:
      · 任务数(总/已结束) 与状态分布(completed/failed/canceled/running)
      · 任务墙钟耗时 end_ms-start_ms 的 均值 / P50 / P95 / 最大(秒)
        —— 注意含工具执行、验证循环、多轮 LLM, 不是纯模型推理耗时
      · token 合计(prompt/completion/cached/total)、请求数、成本、缓存命中率
      · 任务级近似输出速率 = completion_tokens / 墙钟秒
        —— 同样含工具/验证/多轮开销, 仅作粗略吞吐参考, 不是 decode tok/s
    后续若在 usage_json 补 first_ms/total_ms, 可在本脚本直接加 TTFT / 单轮耗时。

用法:
    python stats.py --data <dataDir>                 # 按模型汇总
    python stats.py --data <dataDir> --since 7d      # 只看最近 7 天
    python stats.py --data <dataDir> --model qwen4-local
    python stats.py --data <dataDir> --detail        # 逐任务明细
    python stats.py --data <dataDir> --json          # 结构化输出(管道/大模型消费)

--data 缺省取环境变量 JZ_DATA_DIR, 再退回 db_edit.DEFAULT_DATA。
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import time
from datetime import datetime

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import db_edit  # noqa: E402

DONE_STATES = ('TASK_STATE_COMPLETED', 'TASK_STATE_FAILED', 'TASK_STATE_CANCELED')


def parse_since_ms(text: str) -> int:
    """--since: '7d' / '24h' / '2026-12-01' / '2026-12-01 09:00' / 毫秒时间戳。"""
    text = (text or '').strip()
    if not text:
        return 0
    if text.isdigit():
        return int(text)
    if text[-1:].lower() == 'd' and text[:-1].isdigit():
        return int(time.time() * 1000) - int(text[:-1]) * 86400 * 1000
    if text[-1:].lower() == 'h' and text[:-1].isdigit():
        return int(time.time() * 1000) - int(text[:-1]) * 3600 * 1000
    for fmt in ('%Y-%m-%d %H:%M', '%Y-%m-%d'):
        try:
            return int(time.mktime(datetime.strptime(text, fmt).timetuple()) * 1000)
        except ValueError:
            continue
    raise ValueError('无法解析 --since: %r（用 7d / 24h / YYYY-MM-DD / 毫秒）' % text)


def pct(values, p):
    if not values:
        return 0.0
    s = sorted(values)
    k = (len(s) - 1) * p
    lo, hi = int(k), min(int(k) + 1, len(s) - 1)
    return s[lo] + (s[hi] - s[lo]) * (k - lo)


def num(d, key):
    try:
        return float(d.get(key, 0) or 0)
    except (TypeError, ValueError):
        return 0.0


def state_bucket(state):
    if state == 'TASK_STATE_COMPLETED':
        return 'completed'
    if state == 'TASK_STATE_FAILED':
        return 'failed'
    if state == 'TASK_STATE_CANCELED':
        return 'canceled'
    return 'running'


def collect(rows):
    """按 model_name 聚合, 返回 [(model, stats_dict), ...] + 总体。"""
    groups = {}

    def blank():
        return dict(total=0, done=0, completed=0, failed=0, canceled=0, running=0,
                    walls=[], prompt=0.0, completion=0.0, cached=0.0,
                    tokens=0.0, requests=0, cost=0.0)

    for r in rows:
        model = r.get('model_name') or '(未标模型)'
        g = groups.setdefault(model, blank())
        u = r.get('usage') or {}
        b = r.get('billing') or {}
        st = r.get('state') or ''
        bk = state_bucket(st)
        g['total'] += 1
        g[bk] += 1
        if st in DONE_STATES:
            g['done'] += 1
            start, end = num(r, 'start_ms'), num(r, 'end_ms')
            if end > start > 0:
                g['walls'].append((end - start) / 1000.0)
        g['prompt'] += num(u, 'prompt_tokens')
        g['completion'] += num(u, 'completion_tokens')
        g['cached'] += num(u, 'cached_tokens')
        g['tokens'] += num(u, 'total_tokens')
        g['requests'] += int(num(b, 'requests'))
        g['cost'] += num(b, 'cost')

    def finalize(g):
        walls = g.pop('walls')
        wall_sum = sum(walls)
        g['wall_avg_s'] = wall_sum / len(walls) if walls else 0.0
        g['wall_p50_s'] = pct(walls, 0.5)
        g['wall_p95_s'] = pct(walls, 0.95)
        g['wall_max_s'] = max(walls) if walls else 0.0
        g['wall_samples'] = len(walls)
        g['cache_hit'] = g['cached'] / g['prompt'] if g['prompt'] > 0 else 0.0
        # 任务级近似输出速率: 墙钟含工具/验证/多轮, 仅粗略吞吐参考
        g['approx_out_tok_s'] = g['completion'] / wall_sum if wall_sum > 0 else 0.0
        return g

    out = [(m, finalize(g)) for m, g in sorted(groups.items())]
    all_g = blank()
    for _, g in out:
        for k in ('total', 'done', 'completed', 'failed', 'canceled', 'running',
                  'prompt', 'completion', 'cached', 'tokens', 'requests', 'cost'):
            all_g[k] += g[k]
        # 合并墙钟样本用加权还原
    # 总体分位数需要原始样本, 单独再扫一次
    all_walls = []
    for r in rows:
        if (r.get('state') or '') in DONE_STATES:
            start, end = num(r, 'start_ms'), num(r, 'end_ms')
            if end > start > 0:
                all_walls.append((end - start) / 1000.0)
    all_g['walls'] = all_walls
    return out, finalize(all_g)


def print_table(groups, total):
    def row(model, g):
        return [
            model[:28],
            '%d/%d' % (g['done'], g['total']),
            '%d/%d/%d' % (g['completed'], g['failed'], g['canceled']),
            '%.1f' % g['wall_avg_s'],
            '%.1f' % g['wall_p50_s'],
            '%.1f' % g['wall_p95_s'],
            '%.0f' % g['prompt'],
            '%.0f' % g['completion'],
            '%.0f' % g['cached'],
            '%d' % g['requests'],
            '%.4f' % g['cost'],
            '%.1f%%' % (g['cache_hit'] * 100),
            '%.1f' % g['approx_out_tok_s'],
        ]

    headers = ['模型', '结束/总', '成/败/取', '墙均s', 'P50s', 'P95s',
               'prompt', 'compl', 'cached', '请求', '成本CNY', '缓存率', '近似tok/s']
    table = [headers, row('总体', total)] + [row(m, g) for m, g in groups]
    widths = [max(len(str(r[i])) for r in table) for i in range(len(headers))]
    for idx, r in enumerate(table):
        line = '  '.join(str(r[i]).ljust(widths[i]) for i in range(len(headers)))
        print(line)
        if idx == 1:
            print('  ' + '-' * (sum(widths) + 2 * (len(headers) - 1)))
    print()
    print('口径: 墙钟=end_ms-start_ms(仅已结束任务), 含工具/验证循环/多轮 LLM, 非纯模型推理耗时;')
    print('      近似tok/s=completion_tokens/墙钟秒, 同样含上述开销, 仅粗略吞吐参考;')
    print('      暂无逐轮首包延迟(TTFT)/单轮耗时 —— 需在 usage_json 补 first_ms/total_ms。')


def print_detail(rows):
    headers = ['start', 'task_id', 'model', 'state', '墙钟s', 'prompt', 'compl', '请求', '成本']
    table = [headers]
    for r in rows:
        start = num(r, 'start_ms')
        when = datetime.fromtimestamp(start / 1000).strftime('%m-%d %H:%M') if start > 0 else '-'
        end = num(r, 'end_ms')
        wall = '%.1f' % ((end - start) / 1000) if end > start > 0 else '-'
        u = r.get('usage') or {}
        b = r.get('billing') or {}
        table.append([when, str(r.get('task_id'))[:26], str(r.get('model_name') or '-')[:20],
                      (r.get('state') or '').replace('TASK_STATE_', '').lower(), wall,
                      '%.0f' % num(u, 'prompt_tokens'), '%.0f' % num(u, 'completion_tokens'),
                      '%d' % int(num(b, 'requests')), '%.4f' % num(b, 'cost')])
    widths = [max(len(str(r[i])) for r in table) for i in range(len(headers))]
    for r in table:
        print('  '.join(str(r[i]).ljust(widths[i]) for i in range(len(headers))))


def main():
    sys.stdout.reconfigure(encoding='utf-8')
    ap = argparse.ArgumentParser(description='tasks.db 任务统计(只读)')
    ap.add_argument('--data', default=os.environ.get('JZ_DATA_DIR') or db_edit.DEFAULT_DATA,
                    help='data 目录(含 tasks.db); 缺省 JZ_DATA_DIR 或 Debug/data')
    ap.add_argument('--since', default='', help='起始时间: 7d / 24h / YYYY-MM-DD / 毫秒')
    ap.add_argument('--model', default='', help='只看某个 model_name')
    ap.add_argument('--state', default='', help='只看某状态(COMPLETED/FAILED/CANCELED/WORKING)')
    ap.add_argument('--detail', action='store_true', help='逐任务明细')
    ap.add_argument('--json', action='store_true', help='输出 JSON')
    args = ap.parse_args()

    since_ms = parse_since_ms(args.since)
    rows = db_edit.query_task_rows(args.data, since_ms=since_ms)
    if args.model:
        rows = [r for r in rows if (r.get('model_name') or '') == args.model]
    if args.state:
        want = args.state if args.state.startswith('TASK_STATE_') else 'TASK_STATE_' + args.state.upper()
        rows = [r for r in rows if (r.get('state') or '') == want]

    if args.json:
        groups, total = collect(rows)
        print(json.dumps({'count': len(rows), 'total': total, 'models': groups},
                         ensure_ascii=False, indent=2))
        return 0

    print('数据源: %s   任务数: %d%s' % (
        os.path.join(args.data, 'tasks.db'), len(rows),
        ('   起始: ' + args.since) if args.since else ''))
    print()
    if args.detail:
        print_detail(rows)
    else:
        groups, total = collect(rows)
        if not groups:
            print('无匹配任务')
        else:
            print_table(groups, total)
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except Exception as e:
        print('[stats] FAIL: %s' % e, file=sys.stderr)
        sys.exit(1)
