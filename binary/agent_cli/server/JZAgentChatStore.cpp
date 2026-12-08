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
    " token_hash TEXT,"                       // 旧版遗留列, 不再用于登录; 新账号填 id 占位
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
    " ref_id TEXT NOT NULL,"
    " added_at INTEGER NOT NULL DEFAULT 0,"
    " PRIMARY KEY(space_id, kind, ref_id)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_members_ref ON space_members(ref_id);"
    "CREATE TABLE IF NOT EXISTS channels ("
    " id TEXT PRIMARY KEY,"
    " space_id TEXT NOT NULL,"
    " name TEXT NOT NULL,"
    " description TEXT NOT NULL DEFAULT '',"
    " kind TEXT NOT NULL DEFAULT 'default',"
    " created_at INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_channels_space ON channels(space_id, created_at);"
    "CREATE TABLE IF NOT EXISTS messages ("
    " id TEXT PRIMARY KEY,"
    " channel_id TEXT NOT NULL,"
    " seq INTEGER NOT NULL,"
    " sender_kind TEXT NOT NULL,"
    " sender_id TEXT NOT NULL,"
    " sender_name TEXT NOT NULL,"
    " text TEXT NOT NULL,"
    " task_id TEXT,"
    " mentions TEXT,"
    " links TEXT,"
    " images TEXT,"
    " created_at INTEGER NOT NULL DEFAULT 0,"
    " deleted INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE UNIQUE INDEX IF NOT EXISTS idx_msg_channel_seq ON messages(channel_id, seq);"
    "CREATE INDEX IF NOT EXISTS idx_msg_channel_time ON messages(channel_id, created_at);"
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

JZChatMessage readMessage(const JZSqlQuery &q)
{
    JZChatMessage m;
    m.id = q.columnText(0);
    m.channelId = q.columnText(1);
    m.seq = q.columnInt64(2);
    m.senderKind = q.columnText(3);
    m.senderId = q.columnText(4);
    m.senderName = q.columnText(5);
    m.text = q.columnText(6);
    m.taskId = q.columnText(7);
    m.mentionsJson = q.columnText(8);
    m.linksJson = q.columnText(9);
    m.imagesJson = q.columnText(10);
    m.createdAt = q.columnInt64(11);
    m.deleted = q.columnInt(12) != 0;
    return m;
}

const char *kMessageColumns =
    "id, channel_id, seq, sender_kind, sender_id, sender_name, text, task_id,"
    " mentions, links, images, created_at, deleted";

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
    if (!m_db->exec("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;") ||
        !m_db->exec(kChatDbSchema))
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
    // 消息图片附件(旧库补列; 新库建表已带)
    if (!tableHasColumn(m_db, "messages", "images") &&
        !m_db->exec("ALTER TABLE messages ADD COLUMN images TEXT"))
    {
        error = m_db->lastError();
        jzWarning() << "群聊库升级失败:" << m_db->lastError();
        m_db->close();
        delete m_db;
        m_db = nullptr;
        return false;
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
                   "INSERT INTO users(id, name, token_hash, password_salt, password_hash,"
                   " role, status, created_at, last_login_at, created_by)"
                   " VALUES(?,?,?,?,?,?,?,?,?,?)"))
    {
        error = q.lastError();
        return false;
    }
    q.bind(1, u.id);
    q.bind(2, u.name);
    q.bind(3, u.id);   // 旧库的 token_hash 有 UNIQUE 约束, 用主键占位; 不再当凭据用
    q.bind(4, passwordSalt);
    q.bind(5, passwordHash);
    q.bind(6, u.role.empty() ? string("member") : u.role);
    q.bind(7, u.status.empty() ? string("active") : u.status);
    q.bind(8, (int64_t)(u.createdAt > 0 ? u.createdAt : nowMs()));
    q.bind(9, (int64_t)0);
    q.bind(10, u.createdBy);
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
                   " WHERE m.kind='user' AND m.ref_id=? ORDER BY s.created_at ASC"))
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
                                 const std::string &refId)
{
    if (!m_db || spaceId.empty() || refId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "INSERT OR IGNORE INTO space_members(space_id, kind, ref_id, added_at)"
                   " VALUES(?,?,?,?)"))
        return false;
    q.bind(1, spaceId);
    q.bind(2, kind);
    q.bind(3, refId);
    q.bind(4, (int64_t)nowMs());
    q.step();
    return true;
}

bool JZAgentChatStore::removeMember(const std::string &spaceId, const std::string &kind,
                                    const std::string &refId)
{
    if (!m_db)
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "DELETE FROM space_members WHERE space_id=? AND kind=? AND ref_id=?"))
        return false;
    q.bind(1, spaceId);
    q.bind(2, kind);
    q.bind(3, refId);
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
                   "SELECT kind, ref_id FROM space_members WHERE space_id=? ORDER BY added_at ASC"))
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
                   "SELECT 1 FROM space_members WHERE space_id=? AND kind='user' AND ref_id=? LIMIT 1"))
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
    JZSqlQuery q;
    if (!q.prepare(*m_db, "DELETE FROM messages WHERE channel_id=?"))
        return false;
    q.bind(1, id);
    q.step();

    JZSqlQuery c;
    if (!c.prepare(*m_db, "DELETE FROM channels WHERE id=?"))
        return false;
    c.bind(1, id);
    c.step();
    return true;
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

    // seq 是 **channel 内** 的单调序号: 客户端按它增量拉, 不受别的群影响。
    {
        JZSqlQuery s;
        if (!s.prepare(*m_db, "SELECT COALESCE(MAX(seq), 0) FROM messages WHERE channel_id=?"))
        {
            error = s.lastError();
            return false;
        }
        s.bind(1, msg.channelId);
        msg.seq = s.step() ? s.columnInt64(0) + 1 : 1;
    }

    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "INSERT INTO messages(id, channel_id, seq, sender_kind, sender_id, sender_name,"
                   " text, task_id, mentions, links, images, created_at, deleted)"
                   " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,0)"))
    {
        error = q.lastError();
        return false;
    }
    q.bind(1, msg.id);
    q.bind(2, msg.channelId);
    q.bind(3, (int64_t)msg.seq);
    q.bind(4, msg.senderKind);
    q.bind(5, msg.senderId);
    q.bind(6, msg.senderName);
    q.bind(7, msg.text);
    q.bind(8, msg.taskId);
    q.bind(9, msg.mentionsJson);
    q.bind(10, msg.linksJson);
    q.bind(11, msg.imagesJson);
    q.bind(12, (int64_t)msg.createdAt);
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
    if (limit <= 0)
        limit = 50;
    if (limit > 500)
        limit = 500;

    JZSqlQuery q;
    if (afterSeq >= 0)
    {
        if (!q.prepare(*m_db,
                       "SELECT id, channel_id, seq, sender_kind, sender_id, sender_name, text,"
                       " task_id, mentions, links, created_at, deleted FROM messages"
                       " WHERE channel_id=? AND seq>? AND deleted=0 ORDER BY seq ASC LIMIT ?"))
            return out;
        q.bind(1, channelId);
        q.bind(2, (int64_t)afterSeq);
        q.bind(3, limit);
        while (q.step())
            out.push_back(readMessage(q));
        return out;
    }

    // beforeSeq > 0: 往前翻(取最近的 beforeSeq 条, 再翻成升序)
    if (!q.prepare(*m_db,
                   "SELECT id, channel_id, seq, sender_kind, sender_id, sender_name, text,"
                   " task_id, mentions, links, created_at, deleted FROM messages"
                   " WHERE channel_id=? AND seq<? AND deleted=0 ORDER BY seq DESC LIMIT ?"))
        return out;
    q.bind(1, channelId);
    q.bind(2, (int64_t)(beforeSeq > 0 ? beforeSeq : 0x7fffffffffffffffLL));
    q.bind(3, limit);
    while (q.step())
        out.push_back(readMessage(q));
    std::reverse(out.begin(), out.end());
    return out;
}

bool JZAgentChatStore::findMessage(const std::string &id, JZChatMessage &out) const
{
    if (!m_db || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT id, channel_id, seq, sender_kind, sender_id, sender_name, text,"
                   " task_id, mentions, links, created_at, deleted FROM messages WHERE id=?"))
        return false;
    q.bind(1, id);
    if (!q.step())
        return false;
    out = readMessage(q);
    return true;
}

bool JZAgentChatStore::deleteMessage(const std::string &id)
{
    if (!m_db)
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "UPDATE messages SET deleted=1, text='' WHERE id=?"))
        return false;
    q.bind(1, id);
    q.step();
    return true;
}

int JZAgentChatStore::messageCount(const std::string &channelId) const
{
    if (!m_db)
        return 0;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT COUNT(*) FROM messages WHERE channel_id=? AND deleted=0"))
        return 0;
    q.bind(1, channelId);
    if (!q.step())
        return 0;
    return q.columnInt(0);
}
