#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""用一个 JSON 文件一次性初始化 chat.db（管理员 / 群 / 用户 / 对话）。

为什么直改库:
    造一套群聊测试数据走 HTTP API 要登录、建邀请、一条条发；这里一个 JSON 文件
    把管理员、空间/群、用户、历史对话一次落盘。
    ⚠ server 在跑时派活游标是内存态（m_chatLastDispatchSeq 等），灌完消息想让 bot
    立刻看到，须重置一次该群上下文（POST /api/admin/chat/context）或重启 server。

用法:
    python db_edit.py init.json --data <dataDir> [--reset] [--dry-run] [--backup xxx.db]
                                [--reorder]
    python db_edit.py --input init.json --data <dataDir>     # 等价写法
    （只认文件输入，不从 stdin 读；--data 默认 <工程>/build/binary/bin/Debug/data）
    --reorder  追加消息时间早于群内最后一条时**不报错**，而是把各群 msg_<id> 表读出，
               按 created_at 升序重编 seq(每群独立)，清空后写回。
               ⚠ 会改变 seq：tasks.db 里的 lastMsgSeq 游标可能失效，须重置群上下文。

JSON 格式（按这个顺序初始化）:
{
  "admin":   {"name":"admin", "password":"test123456"},
  "spaces":  [
    {"id":"sp_test", "name":"测试空间",
     "channels":[{"id":"ch_test","name":"总群","description":"","kind":"default"}]}
  ],
  "users":   [
    {"name":"张敏","password":"123456","role":"member","spaces":["sp_test"]},
    {"name":"李浩","password":"123456","role":"member"}
  ],
  "messages":[
    {"channelId":"ch_test","sender":"张敏","text":"这周评审改到周四？","time":"09:10"}
  ],
  "ops": [ ...可选，初始化后执行的通用 DML... ]
}

字段约定:
  · id 不填会自动生成（u/sp/ch/m + 毫秒 + 序号）。
  · users[].spaces 不填 = 加入所有空间；填了只加入列出的空间（用 JSON 里写的 id）。
  · users[].password 不填 = 不设密码（只能走 session token）。
  · messages[].time 支持 "HH:mm"（当天）、"yyyy-MM-dd HH:mm" 或直接给 created_at 毫秒。
  · messages[].sender 必须是上面定义的用户或 admin；bot 消息用 "sender_kind":"bot"
    时 sender 填该 bot 的 users.id（也就是 bots.user_id），必须在 bots 表里存在。
  · 对话引用的群聊 / 用户不存在 → 报错并整体回滚。

ops（可选）: insert / update / delete / sql / chat_message；where 支持 "seq>"、"name LIKE"、
"id IN"；update/delete 无 where 拒绝（要全表须 allow_all:true）。
"""
import argparse
import hashlib
import json
import os
import re
import secrets
import sqlite3
import sys
import time
from datetime import datetime

IDENT = re.compile(r'^[A-Za-z_][A-Za-z0-9_]*$')
HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_DATA = os.path.abspath(os.path.join(
    HERE, '..', '..', '..', 'build', 'binary', 'bin', 'Debug', 'data'))
PBKDF2_ITERATIONS = 60000   # 与 JZAgentAuth.cpp / init_db.py 一致


def now_ms():
    return int(time.time() * 1000)


def ident(name):
    if not isinstance(name, str) or not IDENT.match(name):
        raise ValueError('非法标识符: %r' % (name,))
    return name


def hash_password(password):
    salt = secrets.token_bytes(16)
    digest = hashlib.pbkdf2_hmac('sha256', password.encode('utf-8'), salt,
                                 PBKDF2_ITERATIONS, dklen=32)
    return salt.hex(), digest.hex()


def parse_created_at(o):
    if o.get('created_at') is not None:
        return int(o['created_at'])
    t = o.get('time')
    if not t:
        return now_ms()
    t = str(t).strip()
    if re.match(r'^\d{1,2}:\d{2}$', t):
        t = datetime.now().strftime('%Y-%m-%d') + ' ' + t
    for fmt in ('%Y-%m-%d %H:%M', '%Y-%m-%d %H:%M:%S', '%Y-%m-%d'):
        try:
            return int(datetime.strptime(t, fmt).timestamp() * 1000)
        except ValueError:
            pass
    raise ValueError('time 格式不认: %r（用 HH:mm 或 yyyy-MM-dd HH:mm）' % t)


# ---------------------------------------------------------------------------
# 严格查找: 找不到就报错（不兜底建号）
# ---------------------------------------------------------------------------
def find_user_id(conn, name):
    row = conn.execute('SELECT id FROM users WHERE name=?', (name,)).fetchone()
    if not row:
        raise ValueError('用户不存在: %s（先在 JSON 的 users/admin 里定义，或库里已有）' % name)
    return row[0]


def require_channel(conn, channel_id):
    row = conn.execute('SELECT id FROM channels WHERE id=?', (channel_id,)).fetchone()
    if not row:
        raise ValueError('群聊不存在: %s（先在 JSON 的 spaces[].channels 里定义，或库里已有）' % channel_id)
    return row[0]


# ---------------------------------------------------------------------------
# 一次性初始化
# ---------------------------------------------------------------------------
def init_admin(conn, admin):
    name = admin.get('name')
    password = admin.get('password')
    if not name or not password:
        raise ValueError('admin 必须有 name 和 password')
    row = conn.execute('SELECT id FROM users WHERE name=?', (name,)).fetchone()
    uid = row[0] if row else 'u%d-1' % now_ms()
    conn.execute(
        'INSERT OR IGNORE INTO users(id,name,password_salt,password_hash,role,'
        'status,created_at,last_login_at,created_by) VALUES(?,?,?,?,?,?,?,?,?)',
        (uid, name, '', '', 'superadmin', 'active', now_ms(), 0, 'db_edit'))
    salt, digest = hash_password(password)
    conn.execute('UPDATE users SET role=?,status=?,password_salt=?,password_hash=? WHERE id=?',
                 ('superadmin', 'active', salt, digest, uid))
    conn.execute('DELETE FROM sessions WHERE user_id=?', (uid,))
    return uid, name


def init_spaces(conn, spaces, owner_id):
    all_ids, channel_ids = [], []
    for n, sp in enumerate(spaces or []):
        sid = sp.get('id') or ('sp%d-%d' % (now_ms(), n + 1))
        name = sp.get('name') or sid
        conn.execute('INSERT OR IGNORE INTO spaces(id,name,owner_id,created_at) VALUES(?,?,?,?)',
                     (sid, name, owner_id, now_ms()))
        all_ids.append(sid)
        for k, ch in enumerate(sp.get('channels') or []):
            cid = ch.get('id') or ('ch%d-%d' % (now_ms(), k + 1))
            conn.execute(
                'INSERT OR IGNORE INTO channels(id,space_id,name,description,kind,created_at) '
                'VALUES(?,?,?,?,?,?)',
                (cid, sid, ch.get('name') or cid, ch.get('description', ''),
                 ch.get('kind', 'default'), now_ms()))
            channel_ids.append(cid)
    return all_ids, channel_ids


def init_users(conn, users, all_space_ids):
    name_to_id = {}
    for n, u in enumerate(users or []):
        name = u.get('name')
        if not name:
            raise ValueError('users[%d] 缺 name' % n)
        uid = u.get('id') or ('u%d-%d' % (now_ms(), n + 1))
        role = u.get('role', 'member')
        if role not in ('member', 'admin'):
            raise ValueError('用户 %s 的 role 只能是 member/admin' % name)
        conn.execute(
            'INSERT OR IGNORE INTO users(id,name,password_salt,password_hash,role,'
            'status,created_at,last_login_at,created_by) VALUES(?,?,?,?,?,?,?,?,?)',
            (uid, name, '', '', role, 'active', now_ms(), 0, 'db_edit'))
        if u.get('password'):
            salt, digest = hash_password(u['password'])
            conn.execute('UPDATE users SET password_salt=?,password_hash=?,role=?,status=? '
                         'WHERE id=?', (salt, digest, role, 'active', uid))
        want = u.get('spaces')
        if want is None:
            want = all_space_ids
        for sid in want:
            row = conn.execute('SELECT id FROM spaces WHERE id=?', (sid,)).fetchone()
            if not row:
                raise ValueError('用户 %s 指定了不存在的空间: %s' % (name, sid))
            conn.execute('INSERT OR IGNORE INTO space_members(space_id,kind,user_id,added_at) '
                         'VALUES(?,?,?,?)', (sid, 'user', uid, now_ms()))
        name_to_id[name] = uid
    return name_to_id


def msg_table(channel_id):
    """一群一表: msg_<channelId>(与 JZAgentChatStore::msgTable 一致)。"""
    return 'msg_' + channel_id


def ensure_message_table(conn, ch):
    t = msg_table(ch)
    conn.execute(
        'CREATE TABLE IF NOT EXISTS "%s" ('
        ' id TEXT PRIMARY KEY,'
        ' seq INTEGER NOT NULL UNIQUE,'
        ' user_kind TEXT NOT NULL,'
        ' user_id TEXT NOT NULL,'
        ' user_name TEXT NOT NULL,'
        ' text TEXT NOT NULL,'
        ' task_id TEXT NOT NULL DEFAULT \'\','
        ' ctx_id TEXT NOT NULL DEFAULT \'\','
        ' mentions TEXT,'
        ' links TEXT,'
        ' images TEXT,'
        ' created_at INTEGER NOT NULL DEFAULT 0,'
        ' deleted INTEGER NOT NULL DEFAULT 0,'
        ' status TEXT NOT NULL DEFAULT \'\')' % t)
    return t


def insert_one_message(conn, o, name_to_id):
    ch = o.get('channelId') or o.get('channel_id')
    name = o.get('sender') or o.get('senderName') or o.get('sender_name')
    text = o.get('text')
    if not ch or not name or text is None:
        raise ValueError('messages[] 每项需要 channelId / sender / text')
    kind = o.get('sender_kind', 'user')
    if kind not in ('user', 'bot', 'system'):
        raise ValueError('sender_kind 只能是 user / bot / system')
    require_channel(conn, ch)
    # 统一 user_id: bot 也是 users 一行(role='bot'), 没有 botKey/sender_id 别名。
    if kind == 'bot':
        row = conn.execute('SELECT user_id FROM bots WHERE user_id=?', (name,)).fetchone()
        if not row:
            raise ValueError('bot 不存在: %s（sender 填 bots.user_id，或先在库里建 bot）' % name)
        sender_id = row[0]
    elif kind == 'system':
        sender_id = o.get('sender_id') or 'system'
    else:
        sender_id = name_to_id.get(name) or find_user_id(conn, name)
    mentions = o.get('mentions') or []
    if not isinstance(mentions, str):
        mentions = json.dumps(mentions, ensure_ascii=False, separators=(',', ':'))
    images = o.get('images') or []
    if not isinstance(images, str):
        images = json.dumps(images, ensure_ascii=False, separators=(',', ':'))
    created = parse_created_at(o)
    t = ensure_message_table(conn, ch)
    row = conn.execute('SELECT COALESCE(MAX(seq),0) FROM "%s"' % t).fetchone()
    seq = int(row[0]) + 1
    mid = o.get('id') or ('m%d-%d' % (now_ms(), seq))
    conn.execute(
        'INSERT INTO "%s"(id,seq,user_kind,user_id,user_name,text,task_id,ctx_id,'
        'mentions,links,images,created_at,deleted,status) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)' % t,
        (mid, seq, kind, sender_id, name, text, o.get('task_id', ''), o.get('ctx_id', ''),
         mentions, o.get('links', ''), images, created, 0, o.get('status', '')))
    return datetime.fromtimestamp(created / 1000).strftime('%Y-%m-%d %H:%M')


MESSAGE_COLUMNS = ('id', 'seq', 'user_kind', 'user_id', 'user_name',
                   'text', 'task_id', 'ctx_id', 'mentions', 'links', 'images',
                   'created_at', 'deleted', 'status')


def message_tables(conn):
    rows = conn.execute("SELECT name FROM sqlite_master WHERE type='table' "
                        "AND name LIKE 'msg\\_%' ESCAPE '\\'").fetchall()
    return [r[0] for r in rows]


def reorder_messages(conn):
    """逐群读出 -> 按 created_at 升序重编 seq -> 清空写回(每群独立编号)。"""
    total = 0
    for t in message_tables(conn):
        cur = conn.execute('SELECT ' + ','.join(MESSAGE_COLUMNS) + ' FROM "%s" ORDER BY seq' % t)
        cols = [d[0] for d in cur.description]
        rows = [dict(zip(cols, r)) for r in cur.fetchall()]
        rows.sort(key=lambda r: (r['created_at'], r['seq']))
        conn.execute('DELETE FROM "%s"' % t)
        out = []
        for seq, r in enumerate(rows, 1):
            r['seq'] = seq
            out.append(tuple(r[c] for c in MESSAGE_COLUMNS))
        conn.executemany('INSERT INTO "%s"(' % t + ','.join(MESSAGE_COLUMNS) + ') VALUES(' +
                         ','.join('?' * len(MESSAGE_COLUMNS)) + ')', out)
        total += len(out)
    return total


# ---------------------------------------------------------------------------
# 可选 ops（通用 DML）
# ---------------------------------------------------------------------------
def split_key(key):
    key = key.strip()
    parts = key.split()
    if len(parts) == 2:
        col, op = parts[0], parts[1].upper()
        if op not in ('=', '!=', '>', '>=', '<', '<=', 'LIKE', 'IN'):
            raise ValueError('不支持的 where 操作符: %s' % op)
        return ident(col), op
    for suffix in ('>=', '<=', '!=', '>', '<'):
        if key.endswith(suffix) and len(key) > len(suffix):
            return ident(key[:-len(suffix)]), suffix
    return ident(key), '='


def build_where(where):
    clauses, params = [], []
    for key, val in where.items():
        col, op = split_key(key)
        if op == 'IN':
            if not isinstance(val, (list, tuple)) or not val:
                raise ValueError('%s IN 的值必须是非空数组' % col)
            clauses.append('%s IN (%s)' % (col, ','.join('?' * len(val))))
            params.extend(val)
        elif val is None and op == '=':
            clauses.append('%s IS NULL' % col)
        else:
            clauses.append('%s %s ?' % (col, op))
            params.append(val)
    return (' AND '.join(clauses), params)


def apply_op(conn, o, name_to_id):
    if not isinstance(o, dict) or 'op' not in o:
        raise ValueError('ops[] 每项必须是带 "op" 的对象: %r' % (o,))
    kind = o['op']
    if kind == 'chat_message':
        when = insert_one_message(conn, o, name_to_id)
        return 1, 'chat_message %s' % when
    if kind == 'sql':
        sql = o.get('sql', '').strip()
        head = sql.split()[0].upper() if sql else ''
        if head not in ('SELECT', 'INSERT', 'UPDATE', 'DELETE', 'REPLACE', 'WITH'):
            raise ValueError('sql op 只允许 DML，拒绝: %s' % head)
        cur = conn.execute(sql, o.get('params') or [])
        return cur.rowcount, 'sql %s' % head
    table = ident(o.get('table'))
    if kind == 'insert':
        values = o.get('values') or {}
        if not values:
            raise ValueError('insert 缺 values')
        cur = conn.execute('INSERT INTO %s(%s) VALUES(%s)' % (
            table, ','.join(ident(k) for k in values), ','.join('?' * len(values))),
            list(values.values()))
        return cur.rowcount, 'insert %s' % table
    where = o.get('where') or {}
    if not where and not o.get('allow_all', False):
        raise ValueError('%s 没带 where（要全表操作请显式 allow_all:true）' % kind)
    clause, params = build_where(where)
    if kind == 'update':
        values = o.get('values') or {}
        if not values:
            raise ValueError('update 缺 values')
        cur = conn.execute('UPDATE %s SET %s WHERE %s' % (
            table, ','.join('%s=?' % ident(k) for k in values), clause),
            list(values.values()) + params)
        return cur.rowcount, 'update %s' % table
    if kind == 'delete':
        cur = conn.execute('DELETE FROM %s WHERE %s' % (table, clause), params)
        return cur.rowcount, 'delete %s' % table
    raise ValueError('未知 op: %s' % kind)


def resolve_db(data_dir, name):
    if not name or name == 'chat':
        return os.path.join(data_dir, 'chat.db')
    if name == 'tasks':
        return os.path.join(data_dir, 'tasks.db')
    if os.path.isabs(name) or '/' in name or '\\' in name:
        return name      # 带分隔符的按路径处理（相对当前目录）
    return os.path.join(data_dir, name)


def query_task_rows(data_dir, since_ms=0, until_ms=0):
    """只读查询 tasks.db.tasks，返回规范化 dict 列表，供统计脚本使用。

    这是 db_edit.py 作为"所有数据库接口封装"对统计提供的只读入口：
    stats.py 只调本函数、不直接碰 sqlite。PRAGMA query_only=ON 保证只读，
    不干扰 server 这个唯一写者。usage_json / usage_turn_json / billing_json
    解析成 dict（键名去掉 _json）；payload_json 不解析（体积大、与统计无关）。
    """
    path = resolve_db(data_dir, 'tasks')
    if not os.path.isfile(path):
        raise ValueError('数据库不存在: %s（用 --data 指定目录）' % path)
    conn = sqlite3.connect(path)
    conn.execute('PRAGMA query_only=ON')
    try:
        cols = [r[1] for r in conn.execute('PRAGMA table_info(tasks)')]
        sql = 'SELECT %s FROM tasks' % ','.join('"%s"' % c for c in cols)
        cond, params = [], []
        if since_ms:
            cond.append('start_ms>=?')
            params.append(since_ms)
        if until_ms:
            cond.append('start_ms<?')
            params.append(until_ms)
        if cond:
            sql += ' WHERE ' + ' AND '.join(cond)
        sql += ' ORDER BY start_ms ASC'
        rows = []
        for tup in conn.execute(sql, params):
            d = dict(zip(cols, tup))
            for k in ('usage_json', 'usage_turn_json', 'billing_json'):
                raw = d.pop(k, '') or ''
                try:
                    d[k[:-5]] = json.loads(raw) if raw.startswith('{') else {}
                except ValueError:
                    d[k[:-5]] = {}
            rows.append(d)
        return rows
    finally:
        conn.close()


def main():
    sys.stdout.reconfigure(encoding='utf-8')
    ap = argparse.ArgumentParser(description='用一个 JSON 文件初始化 chat.db')
    ap.add_argument('source', nargs='?', default='', help='JSON 文件路径')
    ap.add_argument('--input', default='', help='JSON 文件路径（与位置参数二选一）')
    ap.add_argument('--data', default=DEFAULT_DATA, help='data 目录')
    ap.add_argument('--db', default='chat', help='chat / tasks / 具体 db 路径')
    ap.add_argument('--reset', action='store_true', help='先清空用户/空间/群/消息再初始化')
    ap.add_argument('--reorder', action='store_true',
                    help='追加早时间消息不报错，整表按时间重排 seq 后清空写回')
    ap.add_argument('--dry-run', action='store_true', help='只执行不落盘')
    ap.add_argument('--backup', default='', help='改前备份到这个路径（含 WAL）')
    args = ap.parse_args()

    path = args.input or args.source
    if not path:
        raise ValueError('必须给 JSON 文件路径：db_edit.py init.json [--data <dir>]')
    with open(path, encoding='utf-8-sig') as f:
        doc = json.load(f)
    if not isinstance(doc, dict):
        raise ValueError('JSON 顶层必须是对象: {admin, spaces, users, messages, ops?}')

    db_path = resolve_db(args.data, doc.get('db') or args.db)
    if not os.path.exists(db_path):
        raise ValueError('数据库不存在: %s（用 --data 指定目录；或先用 init_db.py 建库）' % db_path)

    conn = sqlite3.connect(db_path)
    if args.backup:
        dst = sqlite3.connect(args.backup)
        conn.backup(dst)
        dst.close()
    try:
        if args.reset:
            for t in message_tables(conn):
                conn.execute('DROP TABLE IF EXISTS "%s"' % t)
            for t in ('space_members', 'channels', 'spaces', 'bots',
                      'channel_meta', 'channel_epochs', 'invites', 'sessions', 'users'):
                conn.execute('DELETE FROM ' + t)
            print('[db_edit] reset: 已清空用户/空间/群/bot/消息')

        admin_id = admin_name = ''
        if doc.get('admin'):
            admin_id, admin_name = init_admin(conn, doc['admin'])
            print('[db_edit] admin: %s' % admin_name)
        all_space_ids, _ = init_spaces(conn, doc.get('spaces'), admin_id)
        print('[db_edit] spaces=%d channels=%d' % (
            len(all_space_ids), sum(len(s.get('channels') or []) for s in doc.get('spaces') or [])))
        name_to_id = init_users(conn, doc.get('users'), all_space_ids)
        if admin_name:
            name_to_id[admin_name] = admin_id
        print('[db_edit] users=%d' % len(name_to_id))

        msgs = doc.get('messages') or []
        # 早于群内最后一条会让上下文时间线倒挂: 默认直接报错回滚。
        early = []
        tables = set(message_tables(conn))
        for ch in dict.fromkeys((m.get('channelId') or m.get('channel_id')) for m in msgs):
            if msg_table(ch) not in tables:
                continue          # 这个群还没消息表 = 也没有"最后一条"
            row = conn.execute('SELECT MAX(created_at) FROM "%s"' % msg_table(ch)).fetchone()
            if row and row[0]:
                soonest = min(parse_created_at(m) for m in msgs
                              if (m.get('channelId') or m.get('channel_id')) == ch)
                if soonest < row[0]:
                    early.append(ch)
        if early and not args.reorder:
            raise ValueError('群 %s 有新消息时间早于现有最后一条（上下文时间线会倒挂）；'
                             '加 --reorder 按时间重排全表，或用 --reset 重建' % ','.join(early))
        if early:
            print('[db_edit] 早时间消息: %s，按 --reorder 重排全表' % ','.join(early))
        # 按时间升序插入: 让本次这批消息的 seq 顺序 = 时间顺序
        decorated = [(parse_created_at(m), i, m) for i, m in enumerate(msgs)]
        decorated.sort(key=lambda x: (x[0], x[1]))
        for i, (created, _, m) in enumerate(decorated):
            m['created_at'] = created
            when = insert_one_message(conn, m, name_to_id)
            print('  msg %2d  %s  %s -> %s' % (
                i + 1, m.get('channelId'), m.get('sender') or m.get('senderName'), when))
        print('[db_edit] messages=%d' % len(msgs))
        if args.reorder:
            n = reorder_messages(conn)
            print('[db_edit] reorder: 按时间重排 %d 条消息（各群独立 seq）' % n)
            print('[db_edit] 警告: seq 已改变，tasks.db 的 lastMsgSeq 游标可能失效，'
                  '请重置群上下文')

        total = 0
        for i, op in enumerate(doc.get('ops') or []):
            n, desc = apply_op(conn, op, name_to_id)
            total += n
            print('  op  %2d  %-24s rows=%d' % (i + 1, desc, n))
        if doc.get('ops'):
            print('[db_edit] ops rows=%d' % total)

        if args.dry_run:
            conn.rollback()
            print('[db_edit] dry-run, 已回滚')
        else:
            conn.commit()
            print('[db_edit] OK -> %s' % db_path)
    except Exception:
        conn.rollback()
        raise
    finally:
        conn.close()
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except Exception as e:
        print('[db_edit] FAIL: %s' % e, file=sys.stderr)
        sys.exit(1)
