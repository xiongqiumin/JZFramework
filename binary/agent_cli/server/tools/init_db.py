#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
初始化 agent_cli server 的账号库(chat.db)并创建/重置第一个超级管理员密码。

  python tools/init_db.py --data build/binary/bin/Debug/data
  python tools/init_db.py --data ... --password my-secret
  python tools/init_db.py --data ... --reset       # 删库重建(用户/空间/消息全没)

为什么单独一个脚本而不是 server 自己 bootstrap:
  · 管理员只该由"有机器权限的人"创建, 不能是"谁先访问谁当管理员";
  · 密码要在创建这一刻显示给人复制, server 跑到后台去了就没地方显示。

登录用用户名 + 密码; token 只是登录成功后随机生成的会话缓存, 由 server 自己签发,
不需要也不能在这里预设。表结构与 JZAgentChatStore / JZAgentAuth 保持一致(两处改要一起改)。
"""

import argparse
import hashlib
import os
import secrets
import sqlite3
import sys
import time

# ⚠ 与 JZAgentAuth.cpp 的 kPbkdf2* 常量一致
PBKDF2_ITERATIONS = 60000
SALT_BYTES = 16
KEY_BYTES = 32

SCHEMA = """
CREATE TABLE IF NOT EXISTS users (
 id TEXT PRIMARY KEY,
 name TEXT NOT NULL UNIQUE,
 password_salt TEXT NOT NULL DEFAULT '',
 password_hash TEXT NOT NULL DEFAULT '',
 role TEXT NOT NULL DEFAULT 'member',
 status TEXT NOT NULL DEFAULT 'active',
 created_at INTEGER NOT NULL DEFAULT 0,
 last_login_at INTEGER NOT NULL DEFAULT 0,
 created_by TEXT,
 settings_json TEXT NOT NULL DEFAULT ''
);
CREATE TABLE IF NOT EXISTS spaces (
 id TEXT PRIMARY KEY,
 name TEXT NOT NULL,
 owner_id TEXT,
 created_at INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE IF NOT EXISTS space_members (
 space_id TEXT NOT NULL,
 kind TEXT NOT NULL,
 user_id TEXT NOT NULL,
 added_at INTEGER NOT NULL DEFAULT 0,
 PRIMARY KEY(space_id, user_id)
);
CREATE INDEX IF NOT EXISTS idx_members_user ON space_members(user_id);
CREATE TABLE IF NOT EXISTS channels (
 id TEXT PRIMARY KEY,
 space_id TEXT NOT NULL,
 name TEXT NOT NULL,
 description TEXT NOT NULL DEFAULT '',
 kind TEXT NOT NULL DEFAULT 'default',
 created_at INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS idx_channels_space ON channels(space_id, created_at);
-- bot 定义: 主键就是 users.id(role='bot')。换 cli 只改 agent_id。
CREATE TABLE IF NOT EXISTS bots (
 user_id TEXT PRIMARY KEY,
 agent_id TEXT NOT NULL,
 name TEXT NOT NULL,
 description TEXT NOT NULL DEFAULT '',
 dir TEXT NOT NULL DEFAULT '',
 model TEXT NOT NULL DEFAULT '',
 tools_json TEXT NOT NULL DEFAULT '[]',
 memory_override INTEGER NOT NULL DEFAULT -1,
 enabled INTEGER NOT NULL DEFAULT 1,
 -- edit = 只在 server 上; deployed = 定义已下发到它那台 cli(与 JZAgentChatStore 的 readBot 同一个列)
 phase TEXT NOT NULL DEFAULT 'edit',
 created_at INTEGER NOT NULL DEFAULT 0,
 updated_at INTEGER NOT NULL DEFAULT 0,
 created_by TEXT
);
CREATE INDEX IF NOT EXISTS idx_bots_agent ON bots(agent_id);
-- 群聊推进状态: 一个 (channelId, userId) 一行。
CREATE TABLE IF NOT EXISTS channel_meta (
 channel_id TEXT NOT NULL,
 user_id TEXT NOT NULL,
 current_epoch INTEGER NOT NULL DEFAULT 1,
 task_id TEXT NOT NULL DEFAULT '',
 ctx_id TEXT NOT NULL DEFAULT '',
 last_msg_seq INTEGER NOT NULL DEFAULT 0,
 updated_at INTEGER NOT NULL DEFAULT 0,
 PRIMARY KEY(channel_id, user_id)
);
-- 未读游标: 每人每群一行(与 channel_meta 的 bot 任务链状态分开)
CREATE TABLE IF NOT EXISTS channel_reads (
 channel_id TEXT NOT NULL,
 user_id TEXT NOT NULL,
 read_seq INTEGER NOT NULL DEFAULT 0,
 updated_at INTEGER NOT NULL DEFAULT 0,
 PRIMARY KEY(channel_id, user_id)
);
CREATE INDEX IF NOT EXISTS idx_channel_reads_user ON channel_reads(user_id);
-- 历代上下文: 每代一行, channel_meta 的 current_* 是最新代的投影。
CREATE TABLE IF NOT EXISTS channel_epochs (
 channel_id TEXT NOT NULL,
 user_id TEXT NOT NULL,
 epoch INTEGER NOT NULL,
 task_id TEXT NOT NULL,
 ctx_id TEXT NOT NULL,
 reason TEXT NOT NULL DEFAULT '',
 seq_from INTEGER NOT NULL DEFAULT 0,
 seq_to INTEGER NOT NULL DEFAULT 0,
 created_at INTEGER NOT NULL DEFAULT 0,
 PRIMARY KEY(channel_id, user_id, epoch)
);
CREATE TABLE IF NOT EXISTS invites (
 id TEXT PRIMARY KEY,
 code TEXT NOT NULL UNIQUE,
 created_by TEXT,
 created_at INTEGER NOT NULL DEFAULT 0,
 expires_at INTEGER NOT NULL DEFAULT 0,
 used_by TEXT,
 used_at INTEGER NOT NULL DEFAULT 0
);
-- 单会话: 一个 user_id 只保留一行(server 登录时先删旧的)。
-- expires_at=0 表示永不过期, 只有重新登录/退出/改密/删号才失效。
CREATE TABLE IF NOT EXISTS sessions (
 token_hash TEXT PRIMARY KEY,
 user_id TEXT NOT NULL,
 created_at INTEGER NOT NULL DEFAULT 0,
 expires_at INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS idx_sessions_user ON sessions(user_id);
-- 端点注册表(cli + node 同表): 唯一真源在 chat.db, 取代 agents.json。
--   id 由 server 分配(AUTOINCREMENT 全局唯一整数), 直接作为 JZNetFileTrans 的路由 id。
--   kind='cli' : agent_id=自身 agentId; name=展示名(可空); token=接入凭据(明文, 600)。
--   kind='node': agent_id=归属 cli 的 agentId; name=节点名(全局唯一); host/port/token=节点连接参数。
CREATE TABLE IF NOT EXISTS endpoints (
 id INTEGER PRIMARY KEY AUTOINCREMENT,
 kind TEXT NOT NULL,
 agent_id TEXT NOT NULL DEFAULT '',
 name TEXT NOT NULL DEFAULT '',
 host TEXT NOT NULL DEFAULT '',
 port INTEGER NOT NULL DEFAULT 0,
 token TEXT NOT NULL DEFAULT '',
 enabled INTEGER NOT NULL DEFAULT 1,
 version TEXT NOT NULL DEFAULT '',
 root_dir TEXT NOT NULL DEFAULT '',
 project TEXT NOT NULL DEFAULT '',
 model_name TEXT NOT NULL DEFAULT '',
 model_windows TEXT NOT NULL DEFAULT '',
 first_seen INTEGER NOT NULL DEFAULT 0,
 last_seen INTEGER NOT NULL DEFAULT 0,
 connects INTEGER NOT NULL DEFAULT 0,
 created_at INTEGER NOT NULL DEFAULT 0,
 updated_at INTEGER NOT NULL DEFAULT 0
);
CREATE UNIQUE INDEX IF NOT EXISTS idx_endpoints_cli ON endpoints(agent_id) WHERE kind='cli';
CREATE UNIQUE INDEX IF NOT EXISTS idx_endpoints_name ON endpoints(name) WHERE kind='node' AND name <> '';
CREATE INDEX IF NOT EXISTS idx_endpoints_owner ON endpoints(agent_id);
"""


def hash_password(password: str):
    salt = secrets.token_bytes(SALT_BYTES)
    digest = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt,
                                 PBKDF2_ITERATIONS, dklen=KEY_BYTES)
    return salt.hex(), digest.hex()



def ensure_columns(conn) -> None:
    """把现有库的结构对齐到 SCHEMA: 缺的列直接 ALTER TABLE ADD COLUMN。

    **只在部署时跑**(server 代码里不做运行时兼容): 升级流程是"server 先停 → 把 chat.db
    拉回本地 → 这里改结构 → 传回去 → 再起"。除 chat.db 之外的库文件(tasks.db、
    *.db-wal/-shm)一律丢弃, 由 server 自己重建。

    "应然"直接从 SCHEMA 在内存库里建一份取, 免得再手工维护一份列清单(加列时只改 SCHEMA)。
    """
    ref = sqlite3.connect(":memory:")
    try:
        ref.executescript(SCHEMA)
        tables = [r[0] for r in ref.execute(
            "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'")]
        for table in tables:
            want = ref.execute("PRAGMA table_info(%s)" % table).fetchall()
            have = {r[1] for r in conn.execute("PRAGMA table_info(%s)" % table)}
            if not have:
                continue        # 表刚由 executescript 新建, 不会缺列
            for _cid, name, ctype, notnull, dflt, pk in want:
                if name in have or pk:
                    continue
                sql = "ALTER TABLE %s ADD COLUMN %s %s" % (table, name, ctype or "")
                if notnull:
                    sql += " NOT NULL"
                if dflt is not None:
                    sql += " DEFAULT %s" % dflt
                conn.execute(sql)
                print("[migrate] %s.%s 已补上" % (table, name))
    finally:
        ref.close()


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")

    ap = argparse.ArgumentParser(description="初始化 agent_cli server 账号库")
    ap.add_argument("--data", required=True,
                    help="数据目录(与 server 配置里的 dataDir 一致, 例如 build/binary/bin/Debug/data)")
    ap.add_argument("--name", default="admin", help="管理员用户名(默认 admin)")
    ap.add_argument("--password", default="",
                    help="管理员密码(不传则随机生成并只打印一次)")
    ap.add_argument("--reset", action="store_true", help="删掉已有 chat.db 重建(危险)")
    args = ap.parse_args()

    if args.password and len(args.password) < 6:
        print("密码至少 6 个字符")
        return 1

    data_dir = os.path.abspath(args.data)
    os.makedirs(data_dir, exist_ok=True)
    db_path = os.path.join(data_dir, "chat.db")

    if args.reset and os.path.exists(db_path):
        for suffix in ("", "-wal", "-shm"):
            p = db_path + suffix
            if os.path.exists(p):
                os.remove(p)
        print("[reset] 已删除旧库: " + db_path)

    conn = sqlite3.connect(db_path)
    try:
        conn.executescript(SCHEMA)
        ensure_columns(conn)
        conn.commit()

        row = conn.execute("SELECT id FROM users WHERE name=?", (args.name,)).fetchone()
        if row and not args.reset and not args.password:
            print("管理员 %s 已存在: %s" % (args.name, db_path))
            print("（要改密码请带 --password；要重建请加 --reset）")
            return 0

        password = args.password or secrets.token_hex(12)
        salt, digest = hash_password(password)
        now = int(time.time() * 1000)
        if row:
            uid = row[0]
            conn.execute(
                "UPDATE users SET password_salt=?, password_hash=?,"
                " role='superadmin', status='active' WHERE id=?",
                (salt, digest, uid))
        else:
            uid = "u%d-1" % now
            conn.execute(
                "INSERT INTO users(id, name, password_salt, password_hash,"
                " role, status, created_at, last_login_at, created_by)"
                " VALUES(?,?,?,?,?,?,?,?,?)",
                (uid, args.name, salt, digest, "superadmin", "active", now, 0, "init_db"))
        # 改密后旧会话必须全部失效
        conn.execute("DELETE FROM sessions WHERE user_id=?", (uid,))
        conn.commit()

        print("")
        print("数据库: %s" % db_path)
        print("超级管理员: %s" % args.name)
        print("登录密码: %s" % password)
        print("")
        print("⚠ 密码只显示这一次。打开 http(s)://<server>/login 用账号密码登录。")
        print("  脚本调用: POST /api/auth/login {\"name\":\"%s\",\"password\":\"<密码>\"}" % args.name)
        print("  拿到响应里的 token 后用 Authorization: Bearer <token>；token 是会话缓存，不用保存。")
        return 0
    finally:
        conn.close()


if __name__ == "__main__":
    sys.exit(main())
