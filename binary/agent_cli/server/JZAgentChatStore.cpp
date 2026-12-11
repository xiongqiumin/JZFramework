#include "JZAgentChatStore.h"

#include "JZSqlDatabase.h"
#include "JZDateTime.h"
#include "JZDebug.h"
#include "JZDir.h"

#include <algorithm>
#include <atomic>

using namespace std;

namespace {

const char *kChatDbSchema =
    "CREATE TABLE IF NOT EXISTS users ("
    " id TEXT PRIMARY KEY,"
    " name TEXT NOT NULL UNIQUE,"
    " password_salt TEXT NOT NULL DEFAULT '',"
    " password_hash TEXT NOT NULL DEFAULT '',"
    " role TEXT NOT NULL DEFAULT 'member',"
    " status TEXT NOT NULL DEFAULT 'active',"
    " created_at INTEGER NOT NULL DEFAULT 0,"
    " last_login_at INTEGER NOT NULL DEFAULT 0,"
    " created_by TEXT"
    ");"
    "CREATE TABLE IF NOT EXISTS spaces ("
    " id TEXT PRIMARY KEY,"
    " name TEXT NOT NULL,"
    " owner_id TEXT,"
    " created_at INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE TABLE IF NOT EXISTS space_members ("
    " space_id TEXT NOT NULL,"
    " kind TEXT NOT NULL,"
    " user_id TEXT NOT NULL,"
    " added_at INTEGER NOT NULL DEFAULT 0,"
    " PRIMARY KEY(space_id, user_id)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_members_user ON space_members(user_id);"
    "CREATE TABLE IF NOT EXISTS channels ("
    " id TEXT PRIMARY KEY,"
    " space_id TEXT NOT NULL,"
    " name TEXT NOT NULL,"
    " description TEXT NOT NULL DEFAULT '',"
    " kind TEXT NOT NULL DEFAULT 'default',"
    " created_at INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_channels_space ON channels(space_id, created_at);"
    // bot 定义: 主键就是 users.id(role='bot'), 换 cli 只改 agent_id。
    "CREATE TABLE IF NOT EXISTS bots ("
    " user_id TEXT PRIMARY KEY,"
    " agent_id TEXT NOT NULL,"
    " name TEXT NOT NULL,"
    " description TEXT NOT NULL DEFAULT '',"
    " dir TEXT NOT NULL DEFAULT '',"
    " model TEXT NOT NULL DEFAULT '',"
    " tools_json TEXT NOT NULL DEFAULT '[]',"
    " memory_override INTEGER NOT NULL DEFAULT -1,"
    " enabled INTEGER NOT NULL DEFAULT 1,"
    // edit = 只在 server 上; deployed = 定义已下发到它那台 cli(只有 cli 在线才能部署)
    " phase TEXT NOT NULL DEFAULT 'edit',"
    " created_at INTEGER NOT NULL DEFAULT 0,"
    " updated_at INTEGER NOT NULL DEFAULT 0,"
    " created_by TEXT"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_bots_agent ON bots(agent_id);"
    // 群聊推进状态: 一个 (channelId, userId) 一行; 服务重启直接读这张表。
    "CREATE TABLE IF NOT EXISTS channel_meta ("
    " channel_id TEXT NOT NULL,"
    " user_id TEXT NOT NULL,"
    " current_epoch INTEGER NOT NULL DEFAULT 1,"
    " task_id TEXT NOT NULL DEFAULT '',"
    " ctx_id TEXT NOT NULL DEFAULT '',"
    " last_msg_seq INTEGER NOT NULL DEFAULT 0,"
    " updated_at INTEGER NOT NULL DEFAULT 0,"
    " PRIMARY KEY(channel_id, user_id)"
    ");"
    // 未读游标: 每人每群一行; 与 channel_meta(bot 任务链状态)分开, 互不污染。
    "CREATE TABLE IF NOT EXISTS channel_reads ("
    " channel_id TEXT NOT NULL,"
    " user_id TEXT NOT NULL,"
    " read_seq INTEGER NOT NULL DEFAULT 0,"
    " updated_at INTEGER NOT NULL DEFAULT 0,"
    " PRIMARY KEY(channel_id, user_id)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_channel_reads_user ON channel_reads(user_id);"
    // 历代上下文: 每代一行, channel_meta 的 current_* 是最新代的投影。
    "CREATE TABLE IF NOT EXISTS channel_epochs ("
    " channel_id TEXT NOT NULL,"
    " user_id TEXT NOT NULL,"
    " epoch INTEGER NOT NULL,"
    " task_id TEXT NOT NULL,"
    " ctx_id TEXT NOT NULL,"
    " reason TEXT NOT NULL DEFAULT '',"
    " seq_from INTEGER NOT NULL DEFAULT 0,"
    " seq_to INTEGER NOT NULL DEFAULT 0,"
    " created_at INTEGER NOT NULL DEFAULT 0,"
    " PRIMARY KEY(channel_id, user_id, epoch)"
    ");"
    // 定时任务: 一个 (channel_id, user_id=bot) 可以挂多条; next_run_ms 由 5s 巡检判断。
    // spec_json 是简化版 rrule(once/interval/daily/weekly), 解析在 JZAgentHttpServer 里做。
    "CREATE TABLE IF NOT EXISTS schedules ("
    " id TEXT PRIMARY KEY,"
    " channel_id TEXT NOT NULL,"
    " user_id TEXT NOT NULL,"
    " title TEXT NOT NULL DEFAULT '',"
    " prompt TEXT NOT NULL DEFAULT '',"
    " spec_json TEXT NOT NULL DEFAULT '',"
    " next_run_ms INTEGER NOT NULL DEFAULT 0,"
    " enabled INTEGER NOT NULL DEFAULT 1,"
    " created_by TEXT,"
    " created_at INTEGER NOT NULL DEFAULT 0,"
    " updated_at INTEGER NOT NULL DEFAULT 0,"
    " last_run_ms INTEGER NOT NULL DEFAULT 0,"
    " last_task_id TEXT NOT NULL DEFAULT '',"
    " last_error TEXT NOT NULL DEFAULT '',"
    " run_count INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_schedules_due ON schedules(enabled, next_run_ms);"
    "CREATE INDEX IF NOT EXISTS idx_schedules_channel ON schedules(channel_id, created_at);"
    "CREATE TABLE IF NOT EXISTS invites ("
    " id TEXT PRIMARY KEY,"
    " code TEXT NOT NULL UNIQUE,"
    " created_by TEXT,"
    " created_at INTEGER NOT NULL DEFAULT 0,"
    " expires_at INTEGER NOT NULL DEFAULT 0,"
    " used_by TEXT,"
    " used_at INTEGER NOT NULL DEFAULT 0"
    ");"
    // 会话缓存: 只存 sha256(token), 过期即失效; 改密会整批删除。
    "CREATE TABLE IF NOT EXISTS sessions ("
    " token_hash TEXT PRIMARY KEY,"
    " user_id TEXT NOT NULL,"
    " created_at INTEGER NOT NULL DEFAULT 0,"
    " expires_at INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_sessions_user ON sessions(user_id);";

bool tableHasColumn(JZSqlDatabase *db, const char *table, const char *column)
{
    JZSqlQuery q;
    if (!q.prepare(*db, string("PRAGMA table_info(") + table + ")"))
        return false;
    while (q.step())
    {
        if (q.columnText(1) == column)
            return true;
    }
    return false;
}

long long nowMs()
{
    return (long long)JZDateTime::currentMSecsSinceEpoch();
}

JZChatMessage readMessage(const JZSqlQuery &q, const string &channelId)
{
    JZChatMessage m;
    m.channelId = channelId;   // 群由表名标识, 表里不再存 channel_id
    m.id = q.columnText(0);
    m.seq = q.columnInt64(1);
    m.senderKind = q.columnText(2);
    m.senderId = q.columnText(3);
    m.senderName = q.columnText(4);
    m.text = q.columnText(5);
    m.taskId = q.columnText(6);
    m.ctxId = q.columnText(7);
    m.mentionsJson = q.columnText(8);
    m.linksJson = q.columnText(9);
    m.imagesJson = q.columnText(10);
    m.createdAt = q.columnInt64(11);
    m.deleted = q.columnInt(12) != 0;
    m.status = q.columnText(13);
    return m;
}

const char *kMessageColumns =
    "id, seq, user_kind, user_id, user_name, text, task_id, ctx_id,"
    " mentions, links, images, created_at, deleted, status";

} // namespace

string jzChatNewId(const char *prefix)
{
    static atomic<int> s_seq(0);
    const int n = ++s_seq;
    char buf[64];
    snprintf(buf, sizeof(buf), "%s%lld-%d", prefix ? prefix : "",
             (long long)JZDateTime::currentMSecsSinceEpoch(), n);
    return string(buf);
}

JZAgentChatStore::JZAgentChatStore(const std::string &dataDir)
{
    m_dataDir = dataDir;
    m_dbFile = dataDir + "/chat.db";
}

JZAgentChatStore::~JZAgentChatStore()
{
    close();
}

bool JZAgentChatStore::open(std::string &error)
{
    close();

    JZDir dataDir;
    dataDir.mkpath(m_dataDir);

    m_db = new JZSqlDatabase();
    if (!m_db->open(m_dbFile))
    {
        error = m_db->lastError();
        jzWarning() << "群聊库打不开:" << m_db->lastError();
        delete m_db;
        m_db = nullptr;
        return false;
    }
    m_db->setBusyTimeout(3000);
    if (!m_db->exec("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;"))
    {
        error = m_db->lastError();
        jzWarning() << "群聊库初始化失败:" << m_db->lastError();
        m_db->close();
        delete m_db;
        m_db = nullptr;
        return false;
    }

    // 旧结构(全局 messages 表 / space_members.ref_id)不迁移: 直接删掉相关表, 由下面的
    // schema 重建。账号 users/spaces/channels 保留, bot 定义与群状态需要重新配置。
    if (tableHasColumn(m_db, "space_members", "ref_id") ||
        tableHasColumn(m_db, "messages", "id"))
    {
        jzWarning() << "群聊库是旧结构, 按约定不迁移: 删除 messages/space_members/bots/channel_*";
        vector<string> stale;
        {
            JZSqlQuery q;
            if (q.prepare(*m_db, "SELECT name FROM sqlite_master WHERE type='table' AND name LIKE 'msg\\_%' ESCAPE '\\'"))
            {
                while (q.step())
                    stale.push_back(q.columnText(0));
            }
        }
        string sql = "DROP TABLE IF EXISTS messages;"
                     "DROP TABLE IF EXISTS space_members;"
                     "DROP TABLE IF EXISTS bots;"
                     "DROP TABLE IF EXISTS channel_meta;"
                     "DROP TABLE IF EXISTS channel_epochs;";
        for (size_t i = 0; i < stale.size(); ++i)
        {
            string t = stale[i];
            if (t.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != string::npos)
                continue;
            sql += "DROP TABLE IF EXISTS \"" + t + "\";";
        }
        if (!m_db->exec(sql))
        {
            error = m_db->lastError();
            jzWarning() << "群聊库清理旧表失败:" << m_db->lastError();
            m_db->close();
            delete m_db;
            m_db = nullptr;
            return false;
        }
    }

    if (!m_db->exec(kChatDbSchema))
    {
        error = m_db->lastError();
        jzWarning() << "群聊库初始化失败:" << m_db->lastError();
        m_db->close();
        delete m_db;
        m_db = nullptr;
        return false;
    }

    // 旧库升级: CREATE TABLE IF NOT EXISTS 不会补列, 这里幂等加密码列。
    // 老账号 password_hash 为空 → 无法登录, 必须由 init_db.py / 后台重置一次密码。
    if ((!tableHasColumn(m_db, "users", "password_salt") &&
         !m_db->exec("ALTER TABLE users ADD COLUMN password_salt TEXT NOT NULL DEFAULT ''")) ||
        (!tableHasColumn(m_db, "users", "password_hash") &&
         !m_db->exec("ALTER TABLE users ADD COLUMN password_hash TEXT NOT NULL DEFAULT ''")))
    {
        error = m_db->lastError();
        jzWarning() << "群聊库升级失败:" << m_db->lastError();
        m_db->close();
        delete m_db;
        m_db = nullptr;
        return false;
    }
    // bots.phase(旧库补列): edit = 只存在 server / deployed = 已下发到 cli
    if (!tableHasColumn(m_db, "bots", "phase") &&
        !m_db->exec("ALTER TABLE bots ADD COLUMN phase TEXT NOT NULL DEFAULT 'edit'"))
    {
        error = m_db->lastError();
        jzWarning() << "群聊库升级失败:" << m_db->lastError();
        m_db->close();
        delete m_db;
        m_db = nullptr;
        return false;
    }
    // 群简介(旧库补列; 新库建表已带)
    if (!tableHasColumn(m_db, "channels", "description") &&
        !m_db->exec("ALTER TABLE channels ADD COLUMN description TEXT NOT NULL DEFAULT ''"))
    {
        error = m_db->lastError();
        jzWarning() << "群聊库升级失败:" << m_db->lastError();
        m_db->close();
        delete m_db;
        m_db = nullptr;
        return false;
    }
    // users.token_hash 是早期"token 直接存用户表"的遗留列, 现在凭据全在 sessions 里, 删掉。
    // 老库该列是 NOT NULL UNIQUE, SQLite 删不了带唯一约束的列, 只能重建表(users 无人外键引用)。
    if (tableHasColumn(m_db, "users", "token_hash"))
    {
        if (!m_db->exec(
                "BEGIN;"
                "DROP TABLE IF EXISTS users_new;"
                "CREATE TABLE users_new ("
                " id TEXT PRIMARY KEY,"
                " name TEXT NOT NULL UNIQUE,"
                " password_salt TEXT NOT NULL DEFAULT '',"
                " password_hash TEXT NOT NULL DEFAULT '',"
                " role TEXT NOT NULL DEFAULT 'member',"
                " status TEXT NOT NULL DEFAULT 'active',"
                " created_at INTEGER NOT NULL DEFAULT 0,"
                " last_login_at INTEGER NOT NULL DEFAULT 0,"
                " created_by TEXT"
                ");"
                "INSERT INTO users_new(id, name, password_salt, password_hash, role, status,"
                " created_at, last_login_at, created_by)"
                " SELECT id, name, password_salt, password_hash, role, status,"
                " created_at, last_login_at, created_by FROM users;"
                "DROP TABLE users;"
                "ALTER TABLE users_new RENAME TO users;"
                "COMMIT;"))
        {
            m_db->exec("ROLLBACK;");
            error = m_db->lastError();
            jzWarning() << "群聊库升级失败(删 users.token_hash):" << m_db->lastError();
            m_db->close();
            delete m_db;
            m_db = nullptr;
            return false;
        }
        jzInfo() << "群聊库升级: 已删除 users.token_hash 遗留列";
    }
    return true;
}

void JZAgentChatStore::close()
{
    if (!m_db)
        return;
    m_db->close();
    delete m_db;
    m_db = nullptr;
}

bool JZAgentChatStore::isOpen() const
{
    return m_db != nullptr;
}

string JZAgentChatStore::nextId(const char *prefix)
{
    m_seq++;
    char buf[64];
    snprintf(buf, sizeof(buf), "%s%lld-%d", prefix, nowMs(), m_seq);
    return string(buf);
}

// ---------------------------------------------------------------------------
// 账号
// ---------------------------------------------------------------------------
bool JZAgentChatStore::createUser(const JZChatUser &u, const std::string &passwordSalt,
                                  const std::string &passwordHash, std::string &error)
{
    if (!m_db)
    {
        error = "群聊库未打开";
        return false;
    }
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "INSERT INTO users(id, name, password_salt, password_hash,"
                   " role, status, created_at, last_login_at, created_by)"
                   " VALUES(?,?,?,?,?,?,?,?,?)"))
    {
        error = q.lastError();
        return false;
    }
    q.bind(1, u.id);
    q.bind(2, u.name);
    q.bind(3, passwordSalt);
    q.bind(4, passwordHash);
    q.bind(5, u.role.empty() ? string("member") : u.role);
    q.bind(6, u.status.empty() ? string("active") : u.status);
    q.bind(7, (int64_t)(u.createdAt > 0 ? u.createdAt : nowMs()));
    q.bind(8, (int64_t)0);
    q.bind(9, u.createdBy);
    // ⚠ INSERT/UPDATE 的 step() 返回 false 是**正常结束**(只有 SELECT 才"有行才 true"),
    //   判成功必须看 isDone(): false + isDone()=true = 语句跑完了。
    q.step();
    if (!q.isDone())
    {
        // UNIQUE 冲突时给出人能看懂的原因, 而不是 "constraint failed"
        error = q.lastError();
        if (error.find("UNIQUE") != string::npos)
            error = "用户名已存在: " + u.name;
        return false;
    }
    return true;
}

bool JZAgentChatStore::userPassword(const std::string &id,
                                    std::string &salt, std::string &hash) const
{
    if (!m_db || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT password_salt, password_hash FROM users WHERE id=?"))
        return false;
    q.bind(1, id);
    if (!q.step())
        return false;
    salt = q.columnText(0);
    hash = q.columnText(1);
    return !hash.empty();
}

bool JZAgentChatStore::findUser(const std::string &id, JZChatUser &out) const
{
    if (!m_db || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT id, name, role, status, created_at, last_login_at, created_by"
                   " FROM users WHERE id=?"))
        return false;
    q.bind(1, id);
    if (!q.step())
        return false;
    out.id = q.columnText(0);
    out.name = q.columnText(1);
    out.role = q.columnText(2);
    out.status = q.columnText(3);
    out.createdAt = q.columnInt64(4);
    out.lastLoginAt = q.columnInt64(5);
    out.createdBy = q.columnText(6);
    return true;
}

bool JZAgentChatStore::findUserByName(const std::string &name, JZChatUser &out) const
{
    if (!m_db || name.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT id, name, role, status, created_at, last_login_at, created_by"
                   " FROM users WHERE name=?"))
        return false;
    q.bind(1, name);
    if (!q.step())
        return false;
    out.id = q.columnText(0);
    out.name = q.columnText(1);
    out.role = q.columnText(2);
    out.status = q.columnText(3);
    out.createdAt = q.columnInt64(4);
    out.lastLoginAt = q.columnInt64(5);
    out.createdBy = q.columnText(6);
    return true;
}

bool JZAgentChatStore::deleteUser(const std::string &id)
{
    if (!m_db || id.empty())
        return false;
    deleteSessionsOfUser(id);
    JZSqlQuery q;
    if (!q.prepare(*m_db, "DELETE FROM users WHERE id=?"))
        return false;
    q.bind(1, id);
    q.step();
    return q.isDone() && m_db->changes() > 0;
}

vector<JZChatUser> JZAgentChatStore::listUsers() const
{
    vector<JZChatUser> out;
    if (!m_db)
        return out;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT id, name, role, status, created_at, last_login_at, created_by"
                   " FROM users ORDER BY created_at ASC"))
        return out;
    while (q.step())
    {
        JZChatUser u;
        u.id = q.columnText(0);
        u.name = q.columnText(1);
        u.role = q.columnText(2);
        u.status = q.columnText(3);
        u.createdAt = q.columnInt64(4);
        u.lastLoginAt = q.columnInt64(5);
        u.createdBy = q.columnText(6);
        out.push_back(u);
    }
    return out;
}

bool JZAgentChatStore::setUserRole(const std::string &id, const std::string &role)
{
    if (!m_db)
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "UPDATE users SET role=? WHERE id=?"))
        return false;
    q.bind(1, role);
    q.bind(2, id);
    q.step();
    return true;
}

bool JZAgentChatStore::setUserStatus(const std::string &id, const std::string &status)
{
    if (!m_db)
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "UPDATE users SET status=? WHERE id=?"))
        return false;
    q.bind(1, status);
    q.bind(2, id);
    q.step();
    return true;
}

bool JZAgentChatStore::setUserPassword(const std::string &id, const std::string &salt,
                                       const std::string &hash)
{
    if (!m_db || salt.empty() || hash.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "UPDATE users SET password_salt=?, password_hash=? WHERE id=?"))
        return false;
    q.bind(1, salt);
    q.bind(2, hash);
    q.bind(3, id);
    q.step();
    return q.isDone();
}

// ---------------------------------------------------------------------------
// 会话缓存: token 原文只给客户端, 库里只有 sha256。
//   · 单会话: 一个账号只允许一条有效会话 —— 新登录先清掉该用户的其它会话,
//     旧设备/浏览器上的 token 立即失效(下一次请求 401, 被踢回登录页);
//   · expiresAt=0 表示永不过期: 只有"重新登录(顶号)/退出/改密/删号"才会失效。
// ---------------------------------------------------------------------------
bool JZAgentChatStore::createSession(const std::string &tokenHash,
                                     const std::string &userId, long long expiresAt)
{
    if (!m_db || tokenHash.empty() || userId.empty())
        return false;
    deleteSessionsOfUser(userId);       // 单会话: 顶掉该账号已有会话
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "INSERT OR REPLACE INTO sessions(token_hash, user_id, created_at, expires_at)"
                   " VALUES(?,?,?,?)"))
        return false;
    q.bind(1, tokenHash);
    q.bind(2, userId);
    q.bind(3, (int64_t)nowMs());
    q.bind(4, (int64_t)expiresAt);
    q.step();
    return q.isDone();
}

bool JZAgentChatStore::findSessionUser(const std::string &tokenHash, JZChatUser &out) const
{
    if (!m_db || tokenHash.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT u.id, u.name, u.role, u.status, u.created_at,"
                   " u.last_login_at, u.created_by"
                   " FROM sessions s JOIN users u ON u.id=s.user_id"
                   " WHERE s.token_hash=? AND (s.expires_at=0 OR s.expires_at>?)"))
        return false;
    q.bind(1, tokenHash);
    q.bind(2, (int64_t)nowMs());
    if (!q.step())
        return false;
    out.id = q.columnText(0);
    out.name = q.columnText(1);
    out.role = q.columnText(2);
    out.status = q.columnText(3);
    out.createdAt = q.columnInt64(4);
    out.lastLoginAt = q.columnInt64(5);
    out.createdBy = q.columnText(6);
    return out.status == "active";
}

bool JZAgentChatStore::deleteSession(const std::string &tokenHash)
{
    if (!m_db || tokenHash.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "DELETE FROM sessions WHERE token_hash=?"))
        return false;
    q.bind(1, tokenHash);
    q.step();
    return q.isDone();
}

bool JZAgentChatStore::deleteSessionsOfUser(const std::string &userId)
{
    if (!m_db || userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "DELETE FROM sessions WHERE user_id=?"))
        return false;
    q.bind(1, userId);
    q.step();
    return q.isDone();
}

int JZAgentChatStore::pruneSessions()
{
    if (!m_db)
        return 0;
    JZSqlQuery q;
    // expires_at=0 是"永久会话", 不能被当成"已过期"(0 <= now)清掉
    if (!q.prepare(*m_db, "DELETE FROM sessions WHERE expires_at>0 AND expires_at<=?"))
        return 0;
    q.bind(1, (int64_t)nowMs());
    q.step();
    return q.isDone() ? m_db->changes() : 0;
}

bool JZAgentChatStore::touchUserLogin(const std::string &id)
{
    if (!m_db)
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "UPDATE users SET last_login_at=? WHERE id=?"))
        return false;
    q.bind(1, (int64_t)nowMs());
    q.bind(2, id);
    q.step();
    return true;
}

int JZAgentChatStore::countUsers() const
{
    if (!m_db)
        return 0;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT COUNT(*) FROM users"))
        return 0;
    if (!q.step())
        return 0;
    return q.columnInt(0);
}

// ---------------------------------------------------------------------------
// 注册邀请
// ---------------------------------------------------------------------------
string JZAgentChatStore::createInvite(const std::string &code, const std::string &createdBy,
                                      long long expiresAt)
{
    if (!m_db || code.empty())
        return string();
    JZChatInvite inv;
    inv.id = nextId("inv");
    inv.code = code;
    inv.createdBy = createdBy;
    inv.createdAt = nowMs();
    inv.expiresAt = expiresAt;

    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "INSERT INTO invites(id, code, created_by, created_at, expires_at,"
                   " used_by, used_at) VALUES(?,?,?,?,?,?,?)"))
        return string();
    q.bind(1, inv.id);
    q.bind(2, inv.code);
    q.bind(3, inv.createdBy);
    q.bind(4, (int64_t)inv.createdAt);
    q.bind(5, (int64_t)inv.expiresAt);
    q.bind(6, string());
    q.bind(7, (int64_t)0);
    q.step();
    return q.isDone() ? inv.id : string();
}

static JZChatInvite readInvite(const JZSqlQuery &q)
{
    JZChatInvite inv;
    inv.id = q.columnText(0);
    inv.code = q.columnText(1);
    inv.createdBy = q.columnText(2);
    inv.createdAt = q.columnInt64(3);
    inv.expiresAt = q.columnInt64(4);
    inv.usedBy = q.columnText(5);
    inv.usedAt = q.columnInt64(6);
    return inv;
}

bool JZAgentChatStore::findInvite(const std::string &code, JZChatInvite &out) const
{
    if (!m_db || code.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT id, code, created_by, created_at, expires_at, used_by, used_at"
                   " FROM invites WHERE code = ?"))
        return false;
    q.bind(1, code);
    if (!q.step())
        return false;
    out = readInvite(q);
    return true;
}

bool JZAgentChatStore::consumeInvite(const std::string &code, const std::string &userId)
{
    if (!m_db || code.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "UPDATE invites SET used_by = ?, used_at = ?"
                          " WHERE code = ? AND (used_by IS NULL OR used_by = '')"))
        return false;
    q.bind(1, userId);
    q.bind(2, (int64_t)nowMs());
    q.bind(3, code);
    q.step();
    return q.isDone() && m_db->changes() > 0;
}

vector<JZChatInvite> JZAgentChatStore::listInvites(int limit) const
{
    vector<JZChatInvite> out;
    if (!m_db)
        return out;
    if (limit <= 0 || limit > 200)
        limit = 50;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT id, code, created_by, created_at, expires_at, used_by, used_at"
                   " FROM invites ORDER BY created_at DESC LIMIT ?"))
        return out;
    q.bind(1, limit);
    while (q.step())
        out.push_back(readInvite(q));
    return out;
}

// ---------------------------------------------------------------------------
// 协作空间
// ---------------------------------------------------------------------------
string JZAgentChatStore::createSpace(const std::string &name, const std::string &ownerId)
{
    if (!m_db)
        return string();
    JZChatSpace s;
    s.id = nextId("sp");
    s.name = name;
    s.ownerId = ownerId;
    s.createdAt = nowMs();

    JZSqlQuery q;
    if (!q.prepare(*m_db, "INSERT INTO spaces(id, name, owner_id, created_at) VALUES(?,?,?,?)"))
        return string();
    q.bind(1, s.id);
    q.bind(2, s.name);
    q.bind(3, s.ownerId);
    q.bind(4, (int64_t)s.createdAt);
    q.step();
    return q.isDone() ? s.id : string();
}

bool JZAgentChatStore::findSpace(const std::string &id, JZChatSpace &out) const
{
    if (!m_db || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT id, name, owner_id, created_at FROM spaces WHERE id=?"))
        return false;
    q.bind(1, id);
    if (!q.step())
        return false;
    out.id = q.columnText(0);
    out.name = q.columnText(1);
    out.ownerId = q.columnText(2);
    out.createdAt = q.columnInt64(3);
    return true;
}

vector<JZChatSpace> JZAgentChatStore::listSpaces() const
{
    vector<JZChatSpace> out;
    if (!m_db)
        return out;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT id, name, owner_id, created_at FROM spaces ORDER BY created_at ASC"))
        return out;
    while (q.step())
    {
        JZChatSpace s;
        s.id = q.columnText(0);
        s.name = q.columnText(1);
        s.ownerId = q.columnText(2);
        s.createdAt = q.columnInt64(3);
        out.push_back(s);
    }
    return out;
}

vector<JZChatSpace> JZAgentChatStore::spacesOfUser(const std::string &userId) const
{
    vector<JZChatSpace> out;
    if (!m_db || userId.empty())
        return out;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT s.id, s.name, s.owner_id, s.created_at FROM spaces s"
                   " JOIN space_members m ON m.space_id=s.id"
                   " WHERE m.kind='user' AND m.user_id=? ORDER BY s.created_at ASC"))
        return out;
    q.bind(1, userId);
    while (q.step())
    {
        JZChatSpace s;
        s.id = q.columnText(0);
        s.name = q.columnText(1);
        s.ownerId = q.columnText(2);
        s.createdAt = q.columnInt64(3);
        out.push_back(s);
    }
    return out;
}

bool JZAgentChatStore::deleteSpace(const std::string &id)
{
    if (!m_db)
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "DELETE FROM channels WHERE space_id=?"))
        return false;
    q.bind(1, id);
    q.step();

    JZSqlQuery m;
    if (!m.prepare(*m_db, "DELETE FROM space_members WHERE space_id=?"))
        return false;
    m.bind(1, id);
    m.step();

    JZSqlQuery s;
    if (!s.prepare(*m_db, "DELETE FROM spaces WHERE id=?"))
        return false;
    s.bind(1, id);
    s.step();
    return true;
}

bool JZAgentChatStore::addMember(const std::string &spaceId, const std::string &kind,
                                 const std::string &userId)
{
    if (!m_db || spaceId.empty() || userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "INSERT OR IGNORE INTO space_members(space_id, kind, user_id, added_at)"
                   " VALUES(?,?,?,?)"))
        return false;
    q.bind(1, spaceId);
    q.bind(2, kind);
    q.bind(3, userId);
    q.bind(4, (int64_t)nowMs());
    q.step();
    return true;
}

bool JZAgentChatStore::removeMember(const std::string &spaceId, const std::string &kind,
                                    const std::string &userId)
{
    if (!m_db)
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "DELETE FROM space_members WHERE space_id=? AND kind=? AND user_id=?"))
        return false;
    q.bind(1, spaceId);
    q.bind(2, kind);
    q.bind(3, userId);
    q.step();
    return true;
}

vector<pair<string, string> > JZAgentChatStore::spaceMembers(const std::string &spaceId) const
{
    vector<pair<string, string> > out;
    if (!m_db || spaceId.empty())
        return out;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT kind, user_id FROM space_members WHERE space_id=? ORDER BY added_at ASC"))
        return out;
    q.bind(1, spaceId);
    while (q.step())
        out.push_back(make_pair(q.columnText(0), q.columnText(1)));
    return out;
}

bool JZAgentChatStore::isSpaceMember(const std::string &spaceId, const std::string &userId) const
{
    if (!m_db || spaceId.empty() || userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT 1 FROM space_members WHERE space_id=? AND kind='user' AND user_id=? LIMIT 1"))
        return false;
    q.bind(1, spaceId);
    q.bind(2, userId);
    return q.step();
}

// ---------------------------------------------------------------------------
// 群聊
// ---------------------------------------------------------------------------
string JZAgentChatStore::createChannel(const std::string &spaceId, const std::string &name,
                                       const std::string &kind, const std::string &description)
{
    if (!m_db || spaceId.empty())
        return string();
    JZChatChannel c;
    c.id = nextId("ch");
    c.spaceId = spaceId;
    c.name = name;
    c.description = description;
    c.kind = kind.empty() ? string("topic") : kind;
    c.createdAt = nowMs();

    JZSqlQuery q;
    if (!q.prepare(*m_db, "INSERT INTO channels(id, space_id, name, description, kind, created_at)"
                          " VALUES(?,?,?,?,?,?)"))
        return string();
    q.bind(1, c.id);
    q.bind(2, c.spaceId);
    q.bind(3, c.name);
    q.bind(4, c.description);
    q.bind(5, c.kind);
    q.bind(6, (int64_t)c.createdAt);
    q.step();
    return q.isDone() ? c.id : string();
}

bool JZAgentChatStore::updateChannel(const std::string &id, const std::string &name,
                                     const std::string &description)
{
    // 名字是群的唯一标识(侧栏、提示词、管理台都靠它认人), 不允许改成空
    if (!m_db || id.empty() || name.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "UPDATE channels SET name=?, description=? WHERE id=?"))
        return false;
    q.bind(1, name);
    q.bind(2, description);
    q.bind(3, id);
    q.step();
    return q.isDone();
}

bool JZAgentChatStore::findChannel(const std::string &id, JZChatChannel &out) const
{
    if (!m_db || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT id, space_id, name, kind, created_at, description FROM channels WHERE id=?"))
        return false;
    q.bind(1, id);
    if (!q.step())
        return false;
    out.id = q.columnText(0);
    out.spaceId = q.columnText(1);
    out.name = q.columnText(2);
    out.kind = q.columnText(3);
    out.createdAt = q.columnInt64(4);
    out.description = q.columnText(5);
    return true;
}

vector<JZChatChannel> JZAgentChatStore::listChannels(const std::string &spaceId) const
{
    vector<JZChatChannel> out;
    if (!m_db || spaceId.empty())
        return out;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT id, space_id, name, kind, created_at, description FROM channels"
                   " WHERE space_id=? ORDER BY created_at ASC"))
        return out;
    q.bind(1, spaceId);
    while (q.step())
    {
        JZChatChannel c;
        c.id = q.columnText(0);
        c.spaceId = q.columnText(1);
        c.name = q.columnText(2);
        c.kind = q.columnText(3);
        c.createdAt = q.columnInt64(4);
        c.description = q.columnText(5);
        out.push_back(c);
    }
    return out;
}

bool JZAgentChatStore::deleteChannel(const std::string &id)
{
    if (!m_db)
        return false;
    // 解散: 消息表 + 上下文代/派活游标 + 未读游标 + 该群的定时任务, 一起清掉;
    // 任务历史(tasks.db)/计费明细不动(那是审计数据, 留着才能说清"这个群跑过什么")。
    dropMessageTable(id);
    deleteChannelStates(id);
    {
        JZSqlQuery q;
        if (q.prepare(*m_db, "DELETE FROM channel_reads WHERE channel_id=?"))
        {
            q.bind(1, id);
            q.step();
        }
    }
    {
        JZSqlQuery q;
        if (q.prepare(*m_db, "DELETE FROM schedules WHERE channel_id=?"))
        {
            q.bind(1, id);
            q.step();
        }
    }

    JZSqlQuery c;
    if (!c.prepare(*m_db, "DELETE FROM channels WHERE id=?"))
        return false;
    c.bind(1, id);
    c.step();
    return true;
}

// 一群一表: 表名 = "msg_<channelId>"。channelId 由 server 生成(ch<ms>-<n>),
// 但仍做字符白名单, 不把外部字符串直接拼进 DDL。
string JZAgentChatStore::msgTable(const std::string &channelId) const
{
    if (channelId.empty() ||
        channelId.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != string::npos)
        return string();
    return string("\"msg_") + channelId + "\"";
}

bool JZAgentChatStore::ensureMessageTable(const std::string &channelId)
{
    if (!m_db)
        return false;
    const string t = msgTable(channelId);
    if (t.empty())
        return false;
    if (!m_db->exec(
            "CREATE TABLE IF NOT EXISTS " + t + " ("
            " id TEXT PRIMARY KEY,"
            " seq INTEGER NOT NULL UNIQUE,"
            " user_kind TEXT NOT NULL,"
            " user_id TEXT NOT NULL,"
            " user_name TEXT NOT NULL,"
            " text TEXT NOT NULL,"
            " task_id TEXT NOT NULL DEFAULT '',"
            " ctx_id TEXT NOT NULL DEFAULT '',"
            " mentions TEXT,"
            " links TEXT,"
            " images TEXT,"
            " created_at INTEGER NOT NULL DEFAULT 0,"
            " deleted INTEGER NOT NULL DEFAULT 0,"
            " status TEXT NOT NULL DEFAULT ''"
            ");"
            "CREATE INDEX IF NOT EXISTS \"idx_" + t.substr(1, t.size() - 2) + "_time\" ON " + t + "(created_at);"
            "CREATE INDEX IF NOT EXISTS \"idx_" + t.substr(1, t.size() - 2) + "_task\" ON " + t + "(task_id);"))
        return false;
    // 不做列迁移: 表结构以本函数的 CREATE 为准, 老库缺列就删库重建(不写 ALTER 兼容)。
    return true;
}

void JZAgentChatStore::dropMessageTable(const std::string &channelId)
{
    if (!m_db)
        return;
    const string t = msgTable(channelId);
    if (t.empty())
        return;
    m_db->exec("DROP TABLE IF EXISTS " + t);
}

bool JZAgentChatStore::addMessage(JZChatMessage &msg, std::string &error)
{
    if (!m_db)
    {
        error = "群聊库未打开";
        return false;
    }
    if (msg.channelId.empty())
    {
        error = "缺少 channelId";
        return false;
    }
    if (msg.id.empty())
        msg.id = nextId("m");
    if (msg.createdAt <= 0)
        msg.createdAt = nowMs();
    if (!ensureMessageTable(msg.channelId))
    {
        error = "消息表建不起来: " + msg.channelId;
        return false;
    }
    const string t = msgTable(msg.channelId);

    // seq 是 **channel 内** 的单调序号: 客户端按它增量拉, 不受别的群影响。
    {
        JZSqlQuery s;
        if (!s.prepare(*m_db, "SELECT COALESCE(MAX(seq), 0) FROM " + t))
        {
            error = s.lastError();
            return false;
        }
        msg.seq = s.step() ? s.columnInt64(0) + 1 : 1;
    }

    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "INSERT INTO " + t + "(id, seq, user_kind, user_id, user_name,"
                   " text, task_id, ctx_id, mentions, links, images, created_at, deleted, status)"
                   " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,0,?)"))
    {
        error = q.lastError();
        return false;
    }
    q.bind(1, msg.id);
    q.bind(2, (int64_t)msg.seq);
    q.bind(3, msg.senderKind);
    q.bind(4, msg.senderId);
    q.bind(5, msg.senderName);
    q.bind(6, msg.text);
    q.bind(7, msg.taskId);
    q.bind(8, msg.ctxId);
    q.bind(9, msg.mentionsJson);
    q.bind(10, msg.linksJson);
    q.bind(11, msg.imagesJson);
    q.bind(12, (int64_t)msg.createdAt);
    q.bind(13, msg.status);
    q.step();
    if (!q.isDone())
    {
        error = q.lastError();
        return false;
    }
    return true;
}

vector<JZChatMessage> JZAgentChatStore::listMessages(const std::string &channelId,
                                                     long long afterSeq, long long beforeSeq,
                                                     int limit) const
{
    vector<JZChatMessage> out;
    if (!m_db || channelId.empty())
        return out;
    const string t = msgTable(channelId);
    if (t.empty())
        return out;
    if (limit <= 0)
        limit = 50;
    if (limit > 500)
        limit = 500;

    JZSqlQuery q;
    if (afterSeq >= 0)
    {
        if (!q.prepare(*m_db,
                       string("SELECT ") + kMessageColumns + " FROM " + t +
                       " WHERE seq>? AND deleted=0 ORDER BY seq ASC LIMIT ?"))
            return out;
        q.bind(1, (int64_t)afterSeq);
        q.bind(2, limit);
        while (q.step())
            out.push_back(readMessage(q, channelId));
        return out;
    }

    // beforeSeq > 0: 往前翻(取最近的 beforeSeq 条, 再翻成升序)
    if (!q.prepare(*m_db,
                   string("SELECT ") + kMessageColumns + " FROM " + t +
                   " WHERE seq<? AND deleted=0 ORDER BY seq DESC LIMIT ?"))
        return out;
    q.bind(1, (int64_t)(beforeSeq > 0 ? beforeSeq : 0x7fffffffffffffffLL));
    q.bind(2, limit);
    while (q.step())
        out.push_back(readMessage(q, channelId));
    std::reverse(out.begin(), out.end());
    return out;
}

bool JZAgentChatStore::findMessage(const std::string &channelId, const std::string &id,
                                   JZChatMessage &out) const
{
    if (!m_db || channelId.empty() || id.empty())
        return false;
    const string t = msgTable(channelId);
    if (t.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, string("SELECT ") + kMessageColumns + " FROM " + t + " WHERE id=?"))
        return false;
    q.bind(1, id);
    if (!q.step())
        return false;
    out = readMessage(q, channelId);
    return true;
}

bool JZAgentChatStore::deleteMessage(const std::string &channelId, const std::string &id)
{
    if (!m_db || channelId.empty() || id.empty())
        return false;
    const string t = msgTable(channelId);
    if (t.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "UPDATE " + t + " SET deleted=1, text='' WHERE id=?"))
        return false;
    q.bind(1, id);
    q.step();
    return true;
}

bool JZAgentChatStore::setMessageTask(const std::string &channelId, const std::string &id,
                                      const std::string &taskId, const std::string &ctxId)
{
    if (!m_db || channelId.empty() || id.empty())
        return false;
    const string t = msgTable(channelId);
    if (t.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "UPDATE " + t + " SET task_id=?, ctx_id=? WHERE id=?"))
        return false;
    q.bind(1, taskId);
    q.bind(2, ctxId);
    q.bind(3, id);
    q.step();
    return q.isDone();
}

int JZAgentChatStore::messageCount(const std::string &channelId) const
{
    if (!m_db || channelId.empty())
        return 0;
    const string t = msgTable(channelId);
    if (t.empty())
        return 0;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT COUNT(*) FROM " + t + " WHERE deleted=0"))
        return 0;
    if (!q.step())
        return 0;
    return q.columnInt(0);
}

// ---------------------------------------------------------------------------
// 未读游标 + 群最新消息
// ---------------------------------------------------------------------------
long long JZAgentChatStore::channelReadSeq(const std::string &channelId,
                                           const std::string &userId) const
{
    if (!m_db || channelId.empty() || userId.empty())
        return 0;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT read_seq FROM channel_reads WHERE channel_id=? AND user_id=?"))
        return 0;
    q.bind(1, channelId);
    q.bind(2, userId);
    if (!q.step())
        return 0;
    return q.columnInt64(0);
}

bool JZAgentChatStore::setChannelReadSeq(const std::string &channelId,
                                         const std::string &userId, long long seq)
{
    if (!m_db || channelId.empty() || userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "INSERT INTO channel_reads(channel_id, user_id, read_seq, updated_at)"
                   " VALUES(?,?,?,?) ON CONFLICT(channel_id, user_id) DO UPDATE SET"
                   // 只往前走: 迟到的"标已读"不能把游标拉回去
                   " read_seq=CASE WHEN excluded.read_seq>read_seq THEN excluded.read_seq"
                   " ELSE read_seq END,"
                   " updated_at=excluded.updated_at"))
        return false;
    q.bind(1, channelId);
    q.bind(2, userId);
    q.bind(3, (int64_t)seq);
    q.bind(4, (int64_t)nowMs());
    q.step();
    return q.isDone();
}

bool JZAgentChatStore::lastMessageOf(const std::string &channelId, long long &seq,
                                     long long &createdAt) const
{
    seq = 0;
    createdAt = 0;
    if (!m_db || channelId.empty())
        return false;
    const string t = msgTable(channelId);
    if (t.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT seq, created_at FROM " + t +
                              " WHERE deleted=0 ORDER BY seq DESC LIMIT 1"))
        return false;                       // 表还没建 = 这个群一条消息都没有
    if (!q.step())
        return false;
    seq = q.columnInt64(0);
    createdAt = q.columnInt64(1);
    return true;
}

bool JZAgentChatStore::unreadOf(const std::string &channelId, long long sinceSeq,
                                const std::string &meId, int &unread, int &mentions) const
{
    unread = 0;
    mentions = 0;
    if (!m_db || channelId.empty() || meId.empty())
        return false;
    const string t = msgTable(channelId);
    if (t.empty())
        return false;
    {
        JZSqlQuery q;
        if (!q.prepare(*m_db, "SELECT COUNT(*) FROM " + t +
                                  " WHERE deleted=0 AND seq>? AND user_id<>?"))
            return false;
        q.bind(1, (int64_t)sinceSeq);
        q.bind(2, meId);
        if (q.step())
            unread = q.columnInt(0);
    }
    if (unread <= 0)
        return true;
    {
        // @我: mentions 是 [{kind,id,name}] 的 JSON 数组, 自己的 id 只可能出现在 id 字段里
        // (name 是人写的显示名)。只按 "我的 id" 做子串匹配, 不依赖 JSON 的空白格式 ——
        // 落库的是紧凑 JSON, 但历史数据/别的写入方可能是带空格的, 按 "id":"x" 匹配会漏。
        JZSqlQuery q;
        if (!q.prepare(*m_db, "SELECT COUNT(*) FROM " + t +
                                  " WHERE deleted=0 AND seq>? AND user_id<>? AND mentions LIKE ?"))
            return true;                    // 未读数已经算出来了, @ 数取不到就当 0
        q.bind(1, (int64_t)sinceSeq);
        q.bind(2, meId);
        q.bind(3, "%" + meId + "%");
        if (q.step())
            mentions = q.columnInt(0);
    }
    return true;
}

// ---------------------------------------------------------------------------
// bot 定义(bots + users)
// ---------------------------------------------------------------------------
bool JZAgentChatStore::createBot(const JZChatBot &b, string &error)
{
    if (!m_db || b.userId.empty() || b.name.empty())
    {
        error = "缺少 bot userId/name";
        return false;
    }
    const long long now = nowMs();
    // 同一个事务里建 users 行(role='bot', 无密码) + bots 行: 消息/成员/群状态都指向 users.id。
    if (!m_db->exec("BEGIN;"))
    {
        error = m_db->lastError();
        return false;
    }
    {
        JZSqlQuery u;
        if (!u.prepare(*m_db, "INSERT INTO users(id, name, password_salt, password_hash, role,"
                              " status, created_at, last_login_at, created_by)"
                              " VALUES(?,?,?,?,?,?,?,?,?)"))
        {
            m_db->exec("ROLLBACK;");
            error = u.lastError();
            return false;
        }
        u.bind(1, b.userId);
        u.bind(2, b.name);
        u.bind(3, string());
        u.bind(4, string());
        u.bind(5, string("bot"));
        u.bind(6, b.enabled ? string("active") : string("disabled"));
        u.bind(7, (int64_t)(b.createdAt > 0 ? b.createdAt : now));
        u.bind(8, (int64_t)0);
        u.bind(9, b.createdBy);
        u.step();
        if (!u.isDone())
        {
            m_db->exec("ROLLBACK;");
            error = u.lastError();
            return false;
        }
    }
    {
        JZSqlQuery q;
        if (!q.prepare(*m_db,
                       "INSERT INTO bots(user_id, agent_id, name, description, dir, model,"
                       " tools_json, memory_override, enabled, created_at, updated_at, created_by, phase)"
                       " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)"))
        {
            m_db->exec("ROLLBACK;");
            error = q.lastError();
            return false;
        }
        q.bind(1, b.userId);
        q.bind(2, b.agentId);
        q.bind(3, b.name);
        q.bind(4, b.description);
        q.bind(5, b.dir);
        q.bind(6, b.model);
        q.bind(7, b.toolsJson.empty() ? string("[]") : b.toolsJson);
        q.bind(8, b.memoryOverride);
        q.bind(9, b.enabled ? 1 : 0);
        q.bind(10, (int64_t)(b.createdAt > 0 ? b.createdAt : now));
        q.bind(11, (int64_t)now);
        q.bind(12, b.createdBy);
        q.bind(13, b.phase.empty() ? string("edit") : b.phase);
        q.step();
        if (!q.isDone())
        {
            m_db->exec("ROLLBACK;");
            error = q.lastError();
            return false;
        }
    }
    if (!m_db->exec("COMMIT;"))
    {
        error = m_db->lastError();
        return false;
    }
    return true;
}

bool JZAgentChatStore::updateBot(const JZChatBot &b)
{
    if (!m_db || b.userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "UPDATE bots SET agent_id=?, name=?, description=?, dir=?, model=?,"
                   " tools_json=?, memory_override=?, enabled=?, updated_at=?, phase=? WHERE user_id=?"))
        return false;
    q.bind(1, b.agentId);
    q.bind(2, b.name);
    q.bind(3, b.description);
    q.bind(4, b.dir);
    q.bind(5, b.model);
    q.bind(6, b.toolsJson.empty() ? string("[]") : b.toolsJson);
    q.bind(7, b.memoryOverride);
    q.bind(8, b.enabled ? 1 : 0);
    q.bind(9, (int64_t)nowMs());
    q.bind(10, b.phase.empty() ? string("edit") : b.phase);
    q.bind(11, b.userId);
    q.step();
    if (!q.isDone())
        return false;
    // users.name 是全局唯一显示名, 跟着改; status 与 enabled 同步
    JZSqlQuery u;
    if (!u.prepare(*m_db, "UPDATE users SET name=?, status=? WHERE id=?"))
        return false;
    u.bind(1, b.name);
    u.bind(2, b.enabled ? string("active") : string("disabled"));
    u.bind(3, b.userId);
    u.step();
    return u.isDone();
}

static JZChatBot readBot(const JZSqlQuery &q)
{
    JZChatBot b;
    b.userId = q.columnText(0);
    b.agentId = q.columnText(1);
    b.name = q.columnText(2);
    b.description = q.columnText(3);
    b.dir = q.columnText(4);
    b.model = q.columnText(5);
    b.toolsJson = q.columnText(6);
    b.memoryOverride = q.columnInt(7);
    b.enabled = q.columnInt(8) != 0;
    b.createdAt = q.columnInt64(9);
    b.updatedAt = q.columnInt64(10);
    b.createdBy = q.columnText(11);
    b.phase = q.columnText(12);     // edit / deployed
    return b;
}

bool JZAgentChatStore::findBot(const std::string &userId, JZChatBot &out) const
{
    if (!m_db || userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT user_id, agent_id, name, description, dir, model, tools_json,"
                   " memory_override, enabled, created_at, updated_at, created_by, phase"
                   " FROM bots WHERE user_id=?"))
        return false;
    q.bind(1, userId);
    if (!q.step())
        return false;
    out = readBot(q);
    return true;
}

vector<JZChatBot> JZAgentChatStore::listBots() const
{
    vector<JZChatBot> out;
    if (!m_db)
        return out;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT user_id, agent_id, name, description, dir, model, tools_json,"
                   " memory_override, enabled, created_at, updated_at, created_by, phase"
                   " FROM bots ORDER BY created_at ASC"))
        return out;
    while (q.step())
        out.push_back(readBot(q));
    return out;
}

bool JZAgentChatStore::deleteBot(const std::string &userId)
{
    if (!m_db || userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "DELETE FROM bots WHERE user_id=?"))
        return false;
    q.bind(1, userId);
    q.step();
    JZSqlQuery u;
    if (!u.prepare(*m_db, "DELETE FROM users WHERE id=? AND role='bot'"))
        return false;
    u.bind(1, userId);
    u.step();
    // 顺手退掉所有群: 成员表 kind 只是标签, 按 user_id 删即可
    JZSqlQuery mm;
    if (mm.prepare(*m_db, "DELETE FROM space_members WHERE user_id=?"))
    {
        mm.bind(1, userId);
        mm.step();
    }
    return true;
}

// ---------------------------------------------------------------------------
// 群聊推进状态 / 历代上下文
// ---------------------------------------------------------------------------
bool JZAgentChatStore::getChannelState(const std::string &channelId, const std::string &userId,
                                       JZChatChannelState &out) const
{
    if (!m_db || channelId.empty() || userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT current_epoch, task_id, ctx_id, last_msg_seq, updated_at"
                   " FROM channel_meta WHERE channel_id=? AND user_id=?"))
        return false;
    q.bind(1, channelId);
    q.bind(2, userId);
    if (!q.step())
        return false;
    out.channelId = channelId;
    out.userId = userId;
    out.currentEpoch = q.columnInt(0);
    out.taskId = q.columnText(1);
    out.ctxId = q.columnText(2);
    out.lastMsgSeq = q.columnInt64(3);
    out.updatedAt = q.columnInt64(4);
    return true;
}

bool JZAgentChatStore::upsertChannelState(const JZChatChannelState &st)
{
    if (!m_db || st.channelId.empty() || st.userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "INSERT INTO channel_meta(channel_id, user_id, current_epoch, task_id,"
                   " ctx_id, last_msg_seq, updated_at) VALUES(?,?,?,?,?,?,?)"
                   " ON CONFLICT(channel_id, user_id) DO UPDATE SET"
                   " current_epoch=excluded.current_epoch, task_id=excluded.task_id,"
                   " ctx_id=excluded.ctx_id, last_msg_seq=excluded.last_msg_seq,"
                   " updated_at=excluded.updated_at"))
        return false;
    q.bind(1, st.channelId);
    q.bind(2, st.userId);
    q.bind(3, st.currentEpoch);
    q.bind(4, st.taskId);
    q.bind(5, st.ctxId);
    q.bind(6, (int64_t)st.lastMsgSeq);
    q.bind(7, (int64_t)(st.updatedAt > 0 ? st.updatedAt : nowMs()));
    q.step();
    return q.isDone();
}

bool JZAgentChatStore::setChannelLastSeq(const std::string &channelId, const std::string &userId,
                                         long long lastMsgSeq)
{
    if (!m_db || channelId.empty() || userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "UPDATE channel_meta SET last_msg_seq=?, updated_at=?"
                   " WHERE channel_id=? AND user_id=?"))
        return false;
    q.bind(1, (int64_t)lastMsgSeq);
    q.bind(2, (int64_t)nowMs());
    q.bind(3, channelId);
    q.bind(4, userId);
    q.step();
    return q.isDone() && m_db->changes() > 0;
}

vector<JZChatChannelState> JZAgentChatStore::listChannelStates() const
{
    vector<JZChatChannelState> out;
    if (!m_db)
        return out;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT channel_id, user_id, current_epoch, task_id, ctx_id, last_msg_seq,"
                   " updated_at FROM channel_meta ORDER BY updated_at DESC"))
        return out;
    while (q.step())
    {
        JZChatChannelState s;
        s.channelId = q.columnText(0);
        s.userId = q.columnText(1);
        s.currentEpoch = q.columnInt(2);
        s.taskId = q.columnText(3);
        s.ctxId = q.columnText(4);
        s.lastMsgSeq = q.columnInt64(5);
        s.updatedAt = q.columnInt64(6);
        out.push_back(s);
    }
    return out;
}

bool JZAgentChatStore::appendEpoch(const JZChatEpoch &e)
{
    if (!m_db || e.channelId.empty() || e.userId.empty() || e.taskId.empty() || e.ctxId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "INSERT INTO channel_epochs(channel_id, user_id, epoch, task_id, ctx_id,"
                   " reason, seq_from, seq_to, created_at) VALUES(?,?,?,?,?,?,?,?,?)"
                   " ON CONFLICT(channel_id, user_id, epoch) DO UPDATE SET"
                   " task_id=excluded.task_id, ctx_id=excluded.ctx_id, reason=excluded.reason,"
                   " seq_from=excluded.seq_from, seq_to=excluded.seq_to"))
        return false;
    q.bind(1, e.channelId);
    q.bind(2, e.userId);
    q.bind(3, e.epoch);
    q.bind(4, e.taskId);
    q.bind(5, e.ctxId);
    q.bind(6, e.reason);
    q.bind(7, (int64_t)e.seqFrom);
    q.bind(8, (int64_t)e.seqTo);
    q.bind(9, (int64_t)(e.createdAt > 0 ? e.createdAt : nowMs()));
    q.step();
    return q.isDone();
}

vector<JZChatEpoch> JZAgentChatStore::listEpochs(const std::string &channelId,
                                                 const std::string &userId) const
{
    vector<JZChatEpoch> out;
    if (!m_db || channelId.empty() || userId.empty())
        return out;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT epoch, task_id, ctx_id, reason, seq_from, seq_to, created_at"
                   " FROM channel_epochs WHERE channel_id=? AND user_id=? ORDER BY epoch DESC"))
        return out;
    q.bind(1, channelId);
    q.bind(2, userId);
    while (q.step())
    {
        JZChatEpoch e;
        e.channelId = channelId;
        e.userId = userId;
        e.epoch = q.columnInt(0);
        e.taskId = q.columnText(1);
        e.ctxId = q.columnText(2);
        e.reason = q.columnText(3);
        e.seqFrom = q.columnInt64(4);
        e.seqTo = q.columnInt64(5);
        e.createdAt = q.columnInt64(6);
        out.push_back(e);
    }
    return out;
}

bool JZAgentChatStore::deleteChannelStates(const std::string &channelId)
{
    if (!m_db || channelId.empty())
        return false;
    {
        JZSqlQuery q;
        if (!q.prepare(*m_db, "DELETE FROM channel_meta WHERE channel_id=?"))
            return false;
        q.bind(1, channelId);
        q.step();
    }
    {
        JZSqlQuery q;
        if (!q.prepare(*m_db, "DELETE FROM channel_epochs WHERE channel_id=?"))
            return false;
        q.bind(1, channelId);
        q.step();
    }
    return true;
}

// ---------------------------------------------------------------------------
// 定时任务
// ---------------------------------------------------------------------------
static const char *kScheduleColumns =
    "id, channel_id, user_id, title, prompt, spec_json, next_run_ms, enabled, created_by,"
    " created_at, updated_at, last_run_ms, last_task_id, last_error, run_count";

static JZChatSchedule readSchedule(const JZSqlQuery &q)
{
    JZChatSchedule s;
    s.id = q.columnText(0);
    s.channelId = q.columnText(1);
    s.userId = q.columnText(2);
    s.title = q.columnText(3);
    s.prompt = q.columnText(4);
    s.specJson = q.columnText(5);
    s.nextRunMs = q.columnInt64(6);
    s.enabled = q.columnInt(7) != 0;
    s.createdBy = q.columnText(8);
    s.createdAt = q.columnInt64(9);
    s.updatedAt = q.columnInt64(10);
    s.lastRunMs = q.columnInt64(11);
    s.lastTaskId = q.columnText(12);
    s.lastError = q.columnText(13);
    s.runCount = q.columnInt(14);
    return s;
}

string JZAgentChatStore::createSchedule(const JZChatSchedule &s)
{
    if (!m_db || s.channelId.empty() || s.userId.empty() || s.prompt.empty())
        return string();
    JZChatSchedule in = s;
    if (in.id.empty())
        in.id = nextId("sch");
    const long long now = nowMs();
    in.createdAt = in.createdAt > 0 ? in.createdAt : now;
    in.updatedAt = now;

    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "INSERT INTO schedules(id, channel_id, user_id, title, prompt, spec_json,"
                   " next_run_ms, enabled, created_by, created_at, updated_at, last_run_ms,"
                   " last_task_id, last_error, run_count) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"))
        return string();
    q.bind(1, in.id);
    q.bind(2, in.channelId);
    q.bind(3, in.userId);
    q.bind(4, in.title);
    q.bind(5, in.prompt);
    q.bind(6, in.specJson);
    q.bind(7, (int64_t)in.nextRunMs);
    q.bind(8, in.enabled ? 1 : 0);
    q.bind(9, in.createdBy);
    q.bind(10, (int64_t)in.createdAt);
    q.bind(11, (int64_t)in.updatedAt);
    q.bind(12, (int64_t)in.lastRunMs);
    q.bind(13, in.lastTaskId);
    q.bind(14, in.lastError);
    q.bind(15, in.runCount);
    q.step();
    if (!q.isDone())
        return string();
    return in.id;
}

bool JZAgentChatStore::updateSchedule(const JZChatSchedule &s)
{
    if (!m_db || s.id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "UPDATE schedules SET title=?, prompt=?, spec_json=?, next_run_ms=?,"
                   " enabled=?, updated_at=? WHERE id=?"))
        return false;
    q.bind(1, s.title);
    q.bind(2, s.prompt);
    q.bind(3, s.specJson);
    q.bind(4, (int64_t)s.nextRunMs);
    q.bind(5, s.enabled ? 1 : 0);
    q.bind(6, (int64_t)nowMs());
    q.bind(7, s.id);
    q.step();
    return q.isDone() && m_db->changes() > 0;
}

bool JZAgentChatStore::deleteSchedule(const std::string &id)
{
    if (!m_db || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "DELETE FROM schedules WHERE id=?"))
        return false;
    q.bind(1, id);
    q.step();
    return q.isDone() && m_db->changes() > 0;
}

bool JZAgentChatStore::findSchedule(const std::string &id, JZChatSchedule &out) const
{
    if (!m_db || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, string("SELECT ") + kScheduleColumns + " FROM schedules WHERE id=?"))
        return false;
    q.bind(1, id);
    if (!q.step())
        return false;
    out = readSchedule(q);
    return true;
}

vector<JZChatSchedule> JZAgentChatStore::listSchedules(const std::string &channelId) const
{
    vector<JZChatSchedule> out;
    if (!m_db)
        return out;
    const string base = string("SELECT ") + kScheduleColumns + " FROM schedules";
    JZSqlQuery q;
    if (!channelId.empty())
    {
        if (!q.prepare(*m_db, base + " WHERE channel_id=? ORDER BY created_at ASC"))
            return out;
        q.bind(1, channelId);
    }
    else if (!q.prepare(*m_db, base + " ORDER BY created_at ASC"))
        return out;
    while (q.step())
        out.push_back(readSchedule(q));
    return out;
}

vector<JZChatSchedule> JZAgentChatStore::listDueSchedules(long long nowMs, int limit) const
{
    vector<JZChatSchedule> out;
    if (!m_db)
        return out;
    if (limit <= 0)
        limit = 8;
    JZSqlQuery q;
    if (!q.prepare(*m_db, string("SELECT ") + kScheduleColumns +
                             " FROM schedules WHERE enabled=1 AND next_run_ms>0 AND next_run_ms<=?"
                             " ORDER BY next_run_ms ASC LIMIT ?"))
        return out;
    q.bind(1, (int64_t)nowMs);
    q.bind(2, limit);
    while (q.step())
        out.push_back(readSchedule(q));
    return out;
}

bool JZAgentChatStore::markScheduleRun(const std::string &id, long long lastRunMs,
                                       long long nextRunMs, const std::string &lastTaskId,
                                       const std::string &error)
{
    if (!m_db || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "UPDATE schedules SET last_run_ms=?, next_run_ms=?, last_task_id=?,"
                   " last_error=?, run_count=run_count+1, updated_at=? WHERE id=?"))
        return false;
    q.bind(1, (int64_t)lastRunMs);
    q.bind(2, (int64_t)nextRunMs);
    q.bind(3, lastTaskId);
    q.bind(4, error);
    q.bind(5, (int64_t)nowMs());
    q.bind(6, id);
    q.step();
    return q.isDone();
}

bool JZAgentChatStore::setScheduleEnabled(const std::string &id, bool enabled)
{
    if (!m_db || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "UPDATE schedules SET enabled=?, updated_at=? WHERE id=?"))
        return false;
    q.bind(1, enabled ? 1 : 0);
    q.bind(2, (int64_t)nowMs());
    q.bind(3, id);
    q.step();
    return q.isDone() && m_db->changes() > 0;
}
