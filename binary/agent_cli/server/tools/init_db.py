#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
初始化 agent_cli server 的账号库(chat.db)并创建第一个管理员。

  python tools/init_db.py --data build/binary/bin/Debug/data
  python tools/init_db.py --data ... --reset        # 删库重建(用户/空间/消息全没)

为什么单独一个脚本而不是 server 自己 bootstrap:
  · 管理员只该由"有机器权限的人"创建, 不能是"谁先访问谁当管理员";
  · token 要在创建这一刻显示给人复制, server 跑到后台去了就没地方显示。

表结构与 server 侧 JZAgentChatStore 里 CREATE TABLE 完全一致(两边改要一起改)。
"""

import argparse
import hashlib
import os
import secrets
import sqlite3
import sys
import time

SCHEMA = """
CREATE TABLE IF NOT EXISTS users (
 id TEXT PRIMARY KEY,
 name TEXT NOT NULL UNIQUE,
 token_hash TEXT NOT NULL UNIQUE,
 role TEXT NOT NULL DEFAULT 'member',
 status TEXT NOT NULL DEFAULT 'active',
 created_at INTEGER NOT NULL DEFAULT 0,
 last_login_at INTEGER NOT NULL DEFAULT 0,
 created_by TEXT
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
 ref_id TEXT NOT NULL,
 added_at INTEGER NOT NULL DEFAULT 0,
 PRIMARY KEY(space_id, kind, ref_id)
);
CREATE INDEX IF NOT EXISTS idx_members_ref ON space_members(ref_id);
CREATE TABLE IF NOT EXISTS channels (
 id TEXT PRIMARY KEY,
 space_id TEXT NOT NULL,
 name TEXT NOT NULL,
 kind TEXT NOT NULL DEFAULT 'default',
 created_at INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS idx_channels_space ON channels(space_id, created_at);
CREATE TABLE IF NOT EXISTS messages (
 id TEXT PRIMARY KEY,
 channel_id TEXT NOT NULL,
 seq INTEGER NOT NULL,
 sender_kind TEXT NOT NULL,
 sender_id TEXT NOT NULL,
 sender_name TEXT NOT NULL,
 text TEXT NOT NULL,
 task_id TEXT,
 mentions TEXT,
 links TEXT,
 created_at INTEGER NOT NULL DEFAULT 0,
 deleted INTEGER NOT NULL DEFAULT 0
);
CREATE UNIQUE INDEX IF NOT EXISTS idx_msg_channel_seq ON messages(channel_id, seq);
CREATE INDEX IF NOT EXISTS idx_msg_channel_time ON messages(channel_id, created_at);
"""


def token_hash(token: str) -> str:
    # 与服务端 jzAuthHashToken 一致: sha256 的十六进制小写
    return hashlib.sha256(token.encode("utf-8")).hexdigest()


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")

    ap = argparse.ArgumentParser(description="初始化 agent_cli server 账号库")
    ap.add_argument("--data", required=True,
                    help="数据目录(与 server 配置里的 dataDir 一致, 例如 build/binary/bin/Debug/data)")
    ap.add_argument("--name", default="admin", help="管理员用户名(默认 admin)")
    ap.add_argument("--reset", action="store_true", help="删掉已有 chat.db 重建(危险)")
    args = ap.parse_args()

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
        conn.commit()

        cur = conn.execute("SELECT COUNT(*) FROM users")
        count = cur.fetchone()[0]

        if count > 0 and not args.reset:
            print("库已存在且有 %d 个账号: %s" % (count, db_path))
            print("（只想加账号请到 /manage 后台新建；要重建请加 --reset）")
            return 0

        token = secrets.token_hex(24)   # 48 位十六进制
        now = int(time.time() * 1000)
        uid = "u%d-1" % now
        try:
            conn.execute(
                "INSERT INTO users(id, name, token_hash, role, status, created_at,"
                " last_login_at, created_by) VALUES(?,?,?,?,?,?,?,?)",
                (uid, args.name, token_hash(token), "admin", "active", now, 0, "init_db"))
            conn.commit()
        except sqlite3.IntegrityError as e:
            print("创建失败(用户名已存在?): %s" % e)
            return 1

        print("")
        print("数据库: %s" % db_path)
        print("管理员: %s" % args.name)
        print("登录 token: %s" % token)
        print("")
        print("⚠ token 只显示这一次。打开 http(s)://<server>/login 输入它即可。")
        print("  脚本调用: Authorization: Bearer %s" % token)
        return 0
    finally:
        conn.close()


if __name__ == "__main__":
    sys.exit(main())
