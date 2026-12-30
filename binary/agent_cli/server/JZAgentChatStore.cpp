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
    " created_by TEXT,"
    " settings_json TEXT NOT NULL DEFAULT ''"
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
    // kind: group(群聊) / dm(单聊) —— dm 的 space_id='' (单聊没有协作空间)
    " kind TEXT NOT NULL DEFAULT 'default',"
    " created_at INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_channels_space ON channels(space_id, created_at);"
    // 会话成员: 单聊/群聊统一的"谁能看到这个会话"。群聊的成员权威仍在 space_members
    // (这里只给 dm 用, 群聊不从这张表读), 单独一张表是为了不动几十处 space 维度判定。
    "CREATE TABLE IF NOT EXISTS channel_members ("
    " channel_id TEXT NOT NULL,"
    " kind TEXT NOT NULL,"
    " user_id TEXT NOT NULL,"
    " added_at INTEGER NOT NULL DEFAULT 0,"
    " PRIMARY KEY(channel_id, user_id)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_channel_members_user ON channel_members(user_id);"
    // ⚠ 这里**没有** friendships 表: 企业内部用户之间没有"好友/审批"这回事, 同 server 的
    //   账号天然能聊(点一下直接 getOrCreateDmChannel)。上一版建过这张表, 老库里的残留
    //   在 open() 里一次性 DROP 掉(见 dropLegacyFriendTable)。
    // 聊天消息: **单聊群聊一张表**, 按 channel_id 分组、组内 seq 单调。
    //   ⚠ 历史上是"一会话一表"(msg_<channelId>), IM 后会话数不再可控(单聊 ~ 用户数²),
    //     DDL + 索引数会线性膨胀, 所以合并成一张 (channel_id, seq) 复合键的表。
    //     老库里的 msg_* 表在 ensureMessagesTable() 里一次性搬进来后删掉(见那里)。
    "CREATE TABLE IF NOT EXISTS messages ("
    " id TEXT PRIMARY KEY,"
    " channel_id TEXT NOT NULL,"
    " seq INTEGER NOT NULL,"
    " user_kind TEXT NOT NULL DEFAULT 'user',"
    " user_id TEXT NOT NULL DEFAULT '',"
    " user_name TEXT NOT NULL DEFAULT '',"
    " text TEXT NOT NULL DEFAULT '',"
    " task_id TEXT NOT NULL DEFAULT '',"
    " ctx_id TEXT NOT NULL DEFAULT '',"
    " mentions TEXT,"
    " links TEXT,"
    " images TEXT,"
    " attachments TEXT,"
    " created_at INTEGER NOT NULL DEFAULT 0,"
    " deleted INTEGER NOT NULL DEFAULT 0,"
    " status TEXT NOT NULL DEFAULT '',"
    " UNIQUE(channel_id, seq)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_messages_time ON messages(channel_id, created_at);"
    "CREATE INDEX IF NOT EXISTS idx_messages_task ON messages(task_id);"
    "CREATE INDEX IF NOT EXISTS idx_messages_seq ON messages(channel_id, seq);"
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
    // bot 路由: '' = 它自己干活 / 'bot' = 前台接待(只做路由, 不做任务) /
    // 'user:<userId>' = 委托后台(由那个人身份的任务来做)。见 JZChatBot::route。
    " route TEXT NOT NULL DEFAULT '',"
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
    // 当前这一代上下文对应的最后一条群消息时刻(新鲜度窗口用它算"隔了多久"):
    // 老库没这一列, 在 open() 里 ALTER TABLE 补(见 ensureContextFreshness)。
    " ctx_at INTEGER NOT NULL DEFAULT 0,"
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
    "CREATE INDEX IF NOT EXISTS idx_sessions_user ON sessions(user_id);"
    // 端点注册表(cli + node 同表): 唯一真源在 chat.db, 取代 agents.json。
    //   id 由 server 分配(AUTOINCREMENT 全局唯一整数), 直接作为 JZNetFileTrans 的路由 id。
    //   kind='cli' : agent_id=自身 agentId; name=展示名(可空); token=接入凭据(明文)。
    //   kind='node': agent_id=归属 cli 的 agentId; name=节点名(全局唯一); host/port/token=连接参数。
    "CREATE TABLE IF NOT EXISTS endpoints ("
    " id INTEGER PRIMARY KEY AUTOINCREMENT,"
    " kind TEXT NOT NULL,"
    " agent_id TEXT NOT NULL DEFAULT '',"
    " name TEXT NOT NULL DEFAULT '',"
    " host TEXT NOT NULL DEFAULT '',"
    " port INTEGER NOT NULL DEFAULT 0,"
    " token TEXT NOT NULL DEFAULT '',"
    " enabled INTEGER NOT NULL DEFAULT 1,"
    " version TEXT NOT NULL DEFAULT '',"
    " root_dir TEXT NOT NULL DEFAULT '',"
    " project TEXT NOT NULL DEFAULT '',"
    " model_name TEXT NOT NULL DEFAULT '',"
    " model_windows TEXT NOT NULL DEFAULT '',"
    " first_seen INTEGER NOT NULL DEFAULT 0,"
    " last_seen INTEGER NOT NULL DEFAULT 0,"
    " connects INTEGER NOT NULL DEFAULT 0,"
    " created_at INTEGER NOT NULL DEFAULT 0,"
    " updated_at INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE UNIQUE INDEX IF NOT EXISTS idx_endpoints_cli ON endpoints(agent_id) WHERE kind='cli';"
    "CREATE UNIQUE INDEX IF NOT EXISTS idx_endpoints_name ON endpoints(name) WHERE kind='node' AND name <> '';"
    "CREATE INDEX IF NOT EXISTS idx_endpoints_owner ON endpoints(agent_id);";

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
    m.ctxId = q.columnText(8);
    m.mentionsJson = q.columnText(9);
    m.linksJson = q.columnText(10);
    m.imagesJson = q.columnText(11);
    m.attachmentsJson = q.columnText(12);
    m.createdAt = q.columnInt64(13);
    m.deleted = q.columnInt(14) != 0;
    m.status = q.columnText(15);
    return m;
}

const char *kMessageColumns =
    "id, channel_id, seq, user_kind, user_id, user_name, text, task_id, ctx_id,"
    " mentions, links, images, attachments, created_at, deleted, status";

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

    if (!m_db->exec(kChatDbSchema))
    {
        error = m_db->lastError();
        jzWarning() << "群聊库初始化失败:" << m_db->lastError();
        m_db->close();
        delete m_db;
        m_db = nullptr;
        return false;
    }
    // 老库(一会话一表 msg_<channelId>) -> 单表 messages 的一次性搬家。
    // 放在 open 里: 迁移失败 = 库不可用, 直接当打开失败报出去(聊天记录不能半迁)。
    if (!ensureMessagesTable())
    {
        error = m_db->lastError();
        jzWarning() << "消息表初始化失败:" << m_db->lastError();
        m_db->close();
        delete m_db;
        m_db = nullptr;
        return false;
    }
    migrateLegacyMessageTables();
    // 老库补列: bots.route(前台/后台路由)是后加的, CREATE TABLE IF NOT EXISTS 不会给
    // 已存在的表加列 —— 不补的话老库一开库, 之后所有带 route 的 SELECT 都报"no such column"。
    m_db->exec("ALTER TABLE bots ADD COLUMN route TEXT NOT NULL DEFAULT '';");
    // channel_meta.ctx_at(这一代上下文对应的最后一条群消息时刻, 新鲜度窗口用它)也是后加的,
    // 同样要 ALTER 补 —— 否则老库开库后所有带 ctx_at 的 SELECT 都报 "no such column"。
    m_db->exec("ALTER TABLE channel_meta ADD COLUMN ctx_at INTEGER NOT NULL DEFAULT 0;");
    // 上一版为"加好友审批"建的 friendships 表: 语义已删(企业内用户不用加好友),
    // 老库里若还留着就整表丢掉, 免得有人误以为还能读到关系数据。
    m_db->exec("DROP TABLE IF EXISTS friendships;");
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
                   "SELECT id, name, role, status, created_at, last_login_at, created_by, settings_json"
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
    out.settingsJson = q.columnText(7);
    return true;
}

bool JZAgentChatStore::findUserByName(const std::string &name, JZChatUser &out) const
{
    if (!m_db || name.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT id, name, role, status, created_at, last_login_at, created_by, settings_json"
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
    out.settingsJson = q.columnText(7);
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
                   "SELECT id, name, role, status, created_at, last_login_at, created_by, settings_json"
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
        u.settingsJson = q.columnText(7);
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

bool JZAgentChatStore::getUserSettings(const std::string &id, std::string &out) const
{
    if (!m_db || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT settings_json FROM users WHERE id=?"))
        return false;
    q.bind(1, id);
    if (!q.step())
        return false;
    out = q.columnText(0);
    return true;
}

bool JZAgentChatStore::setUserSettings(const std::string &id, const std::string &settings)
{
    if (!m_db || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "UPDATE users SET settings_json=? WHERE id=?"))
        return false;
    q.bind(1, settings);
    q.bind(2, id);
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
    // 解散: 消息 + 成员 + 上下文代/派活游标 + 未读游标 + 该群的定时任务, 一起清掉;
    // 任务历史(tasks.db)/计费明细不动(那是审计数据, 留着才能说清"这个群跑过什么")。
    {
        JZSqlQuery q;
        if (q.prepare(*m_db, "DELETE FROM messages WHERE channel_id=?"))
        {
            q.bind(1, id);
            q.step();
        }
    }
    {
        JZSqlQuery q;
        if (q.prepare(*m_db, "DELETE FROM channel_members WHERE channel_id=?"))
        {
            q.bind(1, id);
            q.step();
        }
    }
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

// ---------------------------------------------------------------------------
// 会话成员 / 单聊 / 好友
// ---------------------------------------------------------------------------
// 单聊会话 id: 由两端 users.id 确定性派生 —— 同一个两人对无论谁发起多少次都落同一个会话,
// 不用查"是不是已经聊过", 也不会出现重复单聊。
// 前缀 "dm-", 顺序按 id 字典序定死(避免 (A,B) 与 (B,A) 生成两个 id)。
string JZAgentChatStore::dmChannelId(const std::string &uidA, const std::string &uidB) const
{
    if (uidA.empty() || uidB.empty() || uidA == uidB)
        return string();
    // users.id 只含 [A-Za-z0-9_-] (server 生成), 但拼进表名/路径前仍做一次白名单。
    const string bad = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-";
    if (uidA.find_first_not_of(bad) != string::npos || uidB.find_first_not_of(bad) != string::npos)
        return string();
    const string &lo = (uidA < uidB) ? uidA : uidB;
    const string &hi = (uidA < uidB) ? uidB : uidA;
    return "dm-" + lo + "-" + hi;
}

string JZAgentChatStore::getOrCreateDmChannel(const std::string &uidA, const std::string &uidB,
                                              bool &created)
{
    created = false;
    if (!m_db)
        return string();
    const string cid = dmChannelId(uidA, uidB);
    if (cid.empty())
        return string();
    JZChatChannel existing;
    if (findChannel(cid, existing))
        return cid;

    // 建会话行: space_id 空(单聊不属于任何协作空间), kind=dm, name 先空 ——
    // 显示标题(对端名字)由 server 拼, 存在库里那刻还没定"谁看谁是"半边, 所以留空。
    JZChatChannel c;
    c.id = cid;
    c.spaceId = string();
    c.name = string();
    c.description = string();
    c.kind = "dm";
    c.createdAt = nowMs();
    {
        JZSqlQuery q;
        if (!q.prepare(*m_db,
                       "INSERT OR IGNORE INTO channels(id, space_id, name, description, kind, created_at)"
                       " VALUES(?,?,?,?,?,?)"))
            return string();
        q.bind(1, c.id);
        q.bind(2, c.spaceId);
        q.bind(3, c.name);
        q.bind(4, c.description);
        q.bind(5, c.kind);
        q.bind(6, (int64_t)c.createdAt);
        q.step();
        if (!q.isDone())
            return string();
    }
    // 两个成员(user kind; bot 也可能是会话一方, 但成员表里先统一写 user —— 与 space_members 的
    // "kind 只是标签" 同理, 权威仍是 users.role)
    addChannelMember(cid, "user", uidA);
    addChannelMember(cid, "user", uidB);
    created = true;
    return cid;
}

bool JZAgentChatStore::findDmChannel(const std::string &uidA, const std::string &uidB,
                                     JZChatChannel &out) const
{
    const string cid = dmChannelId(uidA, uidB);
    if (cid.empty())
        return false;
    return findChannel(cid, out);
}

bool JZAgentChatStore::addChannelMember(const std::string &channelId, const std::string &kind,
                                        const std::string &userId)
{
    if (!m_db || channelId.empty() || userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "INSERT OR IGNORE INTO channel_members(channel_id, kind, user_id, added_at)"
                   " VALUES(?,?,?,?)"))
        return false;
    q.bind(1, channelId);
    q.bind(2, kind.empty() ? string("user") : kind);
    q.bind(3, userId);
    q.bind(4, (int64_t)nowMs());
    q.step();
    return q.isDone();
}

bool JZAgentChatStore::removeChannelMember(const std::string &channelId, const std::string &userId)
{
    if (!m_db || channelId.empty() || userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "DELETE FROM channel_members WHERE channel_id=? AND user_id=?"))
        return false;
    q.bind(1, channelId);
    q.bind(2, userId);
    q.step();
    return q.isDone();
}

vector<pair<string, string> > JZAgentChatStore::channelMembers(const std::string &channelId) const
{
    vector<pair<string, string> > out;
    if (!m_db || channelId.empty())
        return out;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT kind, user_id FROM channel_members WHERE channel_id=? ORDER BY added_at ASC"))
        return out;
    q.bind(1, channelId);
    while (q.step())
        out.push_back(make_pair(q.columnText(0), q.columnText(1)));
    return out;
}

bool JZAgentChatStore::isChannelMember(const std::string &channelId, const std::string &userId) const
{
    if (!m_db || channelId.empty() || userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT 1 FROM channel_members WHERE channel_id=? AND user_id=? LIMIT 1"))
        return false;
    q.bind(1, channelId);
    q.bind(2, userId);
    return q.step();
}

vector<string> JZAgentChatStore::channelIdsOfUser(const std::string &userId) const
{
    vector<string> out;
    if (!m_db || userId.empty())
        return out;
    JZSqlQuery q;
    // 群(space 成员) + 单聊(channel_members) 一次并出来; 谁先谁后由 server 按最后消息排。
    if (!q.prepare(*m_db,
                   "SELECT c.id FROM channels c"
                   " JOIN space_members m ON m.space_id=c.space_id"
                   " WHERE m.kind='user' AND m.user_id=? AND c.kind<>'dm'"
                   " UNION "
                   "SELECT c.id FROM channels c"
                   " JOIN channel_members cm ON cm.channel_id=c.id"
                   " WHERE cm.user_id=?"))
        return out;
    q.bind(1, userId);
    q.bind(2, userId);
    while (q.step())
        out.push_back(q.columnText(0));
    return out;
}

vector<JZChatChannel> JZAgentChatStore::listDmChannels() const
{
    vector<JZChatChannel> out;
    if (!m_db)
        return out;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT id, space_id, name, kind, created_at, description FROM channels"
                   " WHERE kind='dm'"))
        return out;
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

vector<string> JZAgentChatStore::allChannelIds() const
{
    vector<string> out;
    if (!m_db)
        return out;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT id FROM channels"))
        return out;
    while (q.step())
        out.push_back(q.columnText(0));
    return out;
}

// ---------------------------------------------------------------------------
// 联系人: 企业内部用户, 没有"好友关系"这回事
// ---------------------------------------------------------------------------
// 历史上这里有过 friendships 表 + addFriend/removeFriend/areFriends(模拟"加好友 ->
// 对方同意 -> 才能聊")。已删除: 企业内 IM 不需要审批语义 —— 同 server 的账号天然能聊,
// 点一下直接 getOrCreateDmChannel。所以"联系人列表"就是 users 表的一次查询。
vector<JZChatUser> JZAgentChatStore::listContacts(const std::string &meId,
                                                  const std::string &keyword, int limit) const
{
    vector<JZChatUser> out;
    if (!m_db)
        return out;
    if (limit <= 0 || limit > 500)
        limit = 200;
    // 名字模糊匹配(不分大小写)。SQLite 的 LIKE 默认只对 ASCII 不分大小写, 中文按原样匹配,
    // 对"按名字找人"够用。keyword 为空 = 全部联系人(侧栏那一列)。
    // **bot 也在联系人里**(用户: "联系人可以添加 bot"): bot 也是 users 一行, 和同事并列;
    // 点它开单聊 = 直接和它说话(dm 里每句话都归它, 不用 @, 见 onApiMessages 的派活分支)。
    // 排除自己(不能和自己聊)、排除已禁用(disabled = 停用的账号/bot)。
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT id, name, role, status, created_at, last_login_at, created_by, settings_json"
                   " FROM users WHERE status='active' AND id<>?"
                   " AND name LIKE ? ORDER BY (role='bot'), name ASC LIMIT ?"))
        return out;
    q.bind(1, meId);
    q.bind(2, "%" + keyword + "%");
    q.bind(3, limit);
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
        u.settingsJson = q.columnText(7);
        out.push_back(u);
    }
    return out;
}

// 旧版"一会话一表"的表名(只用于迁移/兼容删除)。channelId 只允许 [A-Za-z0-9_-]。
string JZAgentChatStore::msgTable(const std::string &channelId) const
{
    if (channelId.empty() ||
        channelId.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != string::npos)
        return string();
    return string("\"msg_") + channelId + "\"";
}

// 单表 messages 的建表/列迁移。
// 老库(kChatDbSchema 里的 CREATE TABLE IF NOT EXISTS)已经有这张表; 这里只补可能缺的列
// (目前就是 attachments 那一列, 与老库同口径: 只加列, 绝不删表)。
bool JZAgentChatStore::ensureMessagesTable()
{
    if (!m_db)
        return false;
    if (!m_db->exec(kChatDbSchema))
        return false;
    bool hasAttach = false;
    JZSqlQuery q;
    if (q.prepare(*m_db, "PRAGMA table_info(messages)"))
    {
        while (q.step())
        {
            if (q.columnText(1) == "attachments")
            {
                hasAttach = true;
                break;
            }
        }
    }
    if (!hasAttach)
        return m_db->exec("ALTER TABLE messages ADD COLUMN attachments TEXT;");
    return true;
}

// 一次性搬家: 老库里每个会话有一张 msg_<channelId> 表, 这里把它们整表搬进 messages
// (channel_id 由表名还原), 搬完把旧表删掉 —— 留着会跟新表双份数据, 而且每会话一表在
// IM 的会话数下本来就撑不住。
// 幂等: 旧表搬完就 DROP, 下次 open 时 sqlite_master 里已经没有它了。
void JZAgentChatStore::migrateLegacyMessageTables()
{
    if (!m_db)
        return;
    // 先收集表名(sqlite_master 的扫描结果不能边读边删同一个连接上的语句)
    vector<string> legacy;
    {
        JZSqlQuery q;
        if (!q.prepare(*m_db, "SELECT name FROM sqlite_master WHERE type='table' AND name LIKE 'msg\\_%' ESCAPE '\\'"))
            return;
        while (q.step())
        {
            const string name = q.columnText(0);
            if (name.size() > 4)          // "msg_" + channelId
                legacy.push_back(name);
        }
    }
    for (size_t i = 0; i < legacy.size(); ++i)
    {
        const string &table = legacy[i];               // 已是库里真名(不带引号)
        const string channelId = table.substr(4);
        // 逐行搬。老表缺 attachments 列时读不到那一格 → 用 SELECT * 的列数兜不住,
        // 所以先探一下有没有 attachments(没有就当空串)。
        bool hasAttach = false;
        {
            JZSqlQuery p;
            if (p.prepare(*m_db, "PRAGMA table_info(\"" + table + "\")"))
            {
                while (p.step())
                    if (p.columnText(1) == "attachments") { hasAttach = true; break; }
            }
        }
        string cols = "SELECT id, seq, user_kind, user_id, user_name, text, task_id, ctx_id,"
                      " mentions, links, images, created_at, deleted, status";
        cols += hasAttach ? ", attachments" : ", '' AS attachments";
        cols += " FROM \"" + table + "\"";

        int moved = 0;
        {
            JZSqlQuery r;
            if (!r.prepare(*m_db, cols))
                continue;
            while (r.step())
            {
                JZSqlQuery ins;
                if (!ins.prepare(*m_db,
                                 "INSERT OR IGNORE INTO messages(id, channel_id, seq, user_kind,"
                                 " user_id, user_name, text, task_id, ctx_id, mentions, links,"
                                 " images, attachments, created_at, deleted, status)"
                                 " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"))
                    break;
                ins.bind(1, r.columnText(0));
                ins.bind(2, channelId);
                ins.bind(3, r.columnInt64(1));
                ins.bind(4, r.columnText(2));
                ins.bind(5, r.columnText(3));
                ins.bind(6, r.columnText(4));
                ins.bind(7, r.columnText(5));
                ins.bind(8, r.columnText(6));
                ins.bind(9, r.columnText(7));
                ins.bind(10, r.columnText(8));
                ins.bind(11, r.columnText(9));
                ins.bind(12, r.columnText(10));
                ins.bind(13, r.columnText(14));
                ins.bind(14, r.columnInt64(11));
                ins.bind(15, (int64_t)r.columnInt(12));
                ins.bind(16, r.columnText(13));
                ins.step();
                if (ins.isDone())
                    ++moved;
            }
        }
        m_db->exec("DROP TABLE IF EXISTS \"" + table + "\"");
        jzInfo().noquote() << "老消息表已迁入 messages: " << table << " (" << moved << " 条)";
    }
}

// ---------------------------------------------------------------------------
// 端点注册表(cli + node 同表): id 为 AUTOINCREMENT 全局唯一整数, 由 server 分配。
// ---------------------------------------------------------------------------
static const char *kEndpointColumns =
    "id, kind, agent_id, name, host, port, token, enabled, version, root_dir,"
    " project, model_name, model_windows, first_seen, last_seen, connects,"
    " created_at, updated_at";

static JZEndpoint readEndpoint(const JZSqlQuery &q)
{
    JZEndpoint e;
    e.id = q.columnInt64(0);
    e.kind = q.columnText(1);
    e.agentId = q.columnText(2);
    e.name = q.columnText(3);
    e.host = q.columnText(4);
    e.port = q.columnInt(5);
    e.token = q.columnText(6);
    e.enabled = q.columnInt(7) != 0;
    e.version = q.columnText(8);
    e.rootDir = q.columnText(9);
    e.project = q.columnText(10);
    e.modelName = q.columnText(11);
    e.modelWindowsJson = q.columnText(12);
    e.firstSeen = q.columnInt64(13);
    e.lastSeen = q.columnInt64(14);
    e.connects = q.columnInt(15);
    e.createdAt = q.columnInt64(16);
    e.updatedAt = q.columnInt64(17);
    return e;
}

bool JZAgentChatStore::insertEndpoint(JZEndpoint &ep, std::string &error)
{
    if (!m_db)
    {
        error = "群聊库未打开";
        return false;
    }
    const long long now = nowMs();
    if (ep.createdAt <= 0)
        ep.createdAt = now;
    ep.updatedAt = now;

    // id>0 = 显式指定(全量重写保号用, 防止 AUTOINCREMENT 漂移); 否则交给 sqlite 分配。
    const bool hasId = ep.id > 0;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   hasId
                   ? "INSERT INTO endpoints(id, kind, agent_id, name, host, port, token, enabled,"
                     " version, root_dir, project, model_name, model_windows, first_seen,"
                     " last_seen, connects, created_at, updated_at)"
                     " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"
                   : "INSERT INTO endpoints(kind, agent_id, name, host, port, token, enabled,"
                     " version, root_dir, project, model_name, model_windows, first_seen,"
                     " last_seen, connects, created_at, updated_at)"
                     " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"))
    {
        error = q.lastError();
        return false;
    }
    int col = 1;
    if (hasId)
        q.bind(col++, (int64_t)ep.id);
    q.bind(col++, ep.kind);
    q.bind(col++, ep.agentId);
    q.bind(col++, ep.name);
    q.bind(col++, ep.host);
    q.bind(col++, (int64_t)ep.port);
    q.bind(col++, ep.token);
    q.bind(col++, ep.enabled ? 1 : 0);
    q.bind(col++, ep.version);
    q.bind(col++, ep.rootDir);
    q.bind(col++, ep.project);
    q.bind(col++, ep.modelName);
    q.bind(col++, ep.modelWindowsJson);
    q.bind(col++, (int64_t)ep.firstSeen);
    q.bind(col++, (int64_t)ep.lastSeen);
    q.bind(col++, (int64_t)ep.connects);
    q.bind(col++, (int64_t)ep.createdAt);
    q.bind(col++, (int64_t)ep.updatedAt);
    q.step();
    if (!q.isDone())
    {
        error = q.lastError();
        return false;
    }
    if (!hasId)
        ep.id = m_db->lastInsertRowId();
    return true;
}

bool JZAgentChatStore::updateEndpoint(const JZEndpoint &ep, std::string &error)
{
    if (!m_db)
    {
        error = "群聊库未打开";
        return false;
    }
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "UPDATE endpoints SET agent_id=?, name=?, host=?, port=?, token=?, enabled=?,"
                   " version=?, root_dir=?, project=?, model_name=?, model_windows=?,"
                   " first_seen=?, last_seen=?, connects=?, updated_at=? WHERE id=?"))
    {
        error = q.lastError();
        return false;
    }
    q.bind(1, ep.agentId);
    q.bind(2, ep.name);
    q.bind(3, ep.host);
    q.bind(4, (int64_t)ep.port);
    q.bind(5, ep.token);
    q.bind(6, ep.enabled ? 1 : 0);
    q.bind(7, ep.version);
    q.bind(8, ep.rootDir);
    q.bind(9, ep.project);
    q.bind(10, ep.modelName);
    q.bind(11, ep.modelWindowsJson);
    q.bind(12, (int64_t)ep.firstSeen);
    q.bind(13, (int64_t)ep.lastSeen);
    q.bind(14, (int64_t)ep.connects);
    q.bind(15, (int64_t)nowMs());
    q.bind(16, (int64_t)ep.id);
    q.step();
    if (!q.isDone())
    {
        error = q.lastError();
        return false;
    }
    return true;
}

bool JZAgentChatStore::deleteEndpoint(int64_t id)
{
    if (!m_db)
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "DELETE FROM endpoints WHERE id=?"))
        return false;
    q.bind(1, (int64_t)id);
    q.step();
    return q.isDone();
}

bool JZAgentChatStore::findEndpoint(int64_t id, JZEndpoint &out) const
{
    if (!m_db)
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, (string("SELECT ") + kEndpointColumns + " FROM endpoints WHERE id=?")))
        return false;
    q.bind(1, (int64_t)id);
    if (!q.step())
        return false;
    out = readEndpoint(q);
    return true;
}

bool JZAgentChatStore::findEndpointByName(const std::string &name, JZEndpoint &out) const
{
    if (!m_db || name.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, (string("SELECT ") + kEndpointColumns + " FROM endpoints WHERE name=?")))
        return false;
    q.bind(1, name);
    if (!q.step())
        return false;
    out = readEndpoint(q);
    return true;
}

vector<JZEndpoint> JZAgentChatStore::listEndpoints(const std::string &kind) const
{
    vector<JZEndpoint> out;
    if (!m_db)
        return out;
    JZSqlQuery q;
    const string sql = string("SELECT ") + kEndpointColumns + " FROM endpoints" +
                       (kind.empty() ? string() : (" WHERE kind='" + kind + "'")) +
                       " ORDER BY id";
    if (!q.prepare(*m_db, sql))
        return out;
    while (q.step())
        out.push_back(readEndpoint(q));
    return out;
}

bool JZAgentChatStore::clearEndpoints()
{
    if (!m_db)
        return false;
    return m_db->exec("DELETE FROM endpoints;");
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

    // seq 是 **channel 内** 的单调序号: 客户端按它增量拉, 不受别的会话影响。
    // 单表后 seq 不再全局唯一, 唯一键是 (channel_id, seq)。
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
                   "INSERT INTO messages(id, channel_id, seq, user_kind, user_id, user_name,"
                   " text, task_id, ctx_id, mentions, links, images, attachments, created_at,"
                   " deleted, status)"
                   " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,0,?)"))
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
    q.bind(9, msg.ctxId);
    q.bind(10, msg.mentionsJson);
    q.bind(11, msg.linksJson);
    q.bind(12, msg.imagesJson);
    q.bind(13, msg.attachmentsJson);
    q.bind(14, (int64_t)msg.createdAt);
    q.bind(15, msg.status);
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
                       string("SELECT ") + kMessageColumns + " FROM messages"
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
                   string("SELECT ") + kMessageColumns + " FROM messages"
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

// 按时刻倒着取聊天记录(bot 的 chat_history 工具): beforeMs 之前的最后 limit 条, 升序返回。
// keyword 非空 = 正文 LIKE 过滤; excludeBotId 非空 = 排除这个 bot 自己的回复。
vector<JZChatMessage> JZAgentChatStore::messagesBefore(const std::string &channelId,
                                                       long long beforeMs, int limit,
                                                       const std::string &keyword,
                                                       const std::string &excludeBotId) const
{
    vector<JZChatMessage> out;
    if (!m_db || channelId.empty())
        return out;
    if (limit <= 0)
        limit = 30;
    if (limit > 500)
        limit = 500;

    JZSqlQuery q;
    string sql = string("SELECT ") + kMessageColumns + " FROM messages"
                 " WHERE channel_id=? AND deleted=0";
    if (beforeMs > 0)
        sql += " AND created_at<=?";
    if (!excludeBotId.empty())
        sql += " AND NOT(user_kind='bot' AND user_id=?)";
    if (!keyword.empty())
        sql += " AND text LIKE ? ESCAPE '\\'";
    sql += " ORDER BY seq DESC LIMIT ?";
    if (!q.prepare(*m_db, sql))
        return out;

    int idx = 1;
    q.bind(idx++, channelId);
    if (beforeMs > 0)
        q.bind(idx++, (int64_t)beforeMs);
    if (!excludeBotId.empty())
        q.bind(idx++, excludeBotId);
    if (!keyword.empty())
    {
        // LIKE 的通配符要转义, 否则用户搜 "100%" 会变成"以 100 开头"
        string pat;
        pat.reserve(keyword.size() + 8);
        for (size_t i = 0; i < keyword.size(); ++i)
        {
            const char c = keyword[i];
            if (c == '%' || c == '_' || c == '\\')
                pat += '\\';
            pat += c;
        }
        q.bind(idx++, "%" + pat + "%");
    }
    q.bind(idx, limit);
    while (q.step())
        out.push_back(readMessage(q));
    std::reverse(out.begin(), out.end());
    return out;
}

bool JZAgentChatStore::findMessage(const std::string &channelId, const std::string &id,
                                   JZChatMessage &out) const
{
    if (!m_db || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, string("SELECT ") + kMessageColumns +
                              " FROM messages WHERE id=?" + (channelId.empty() ? "" : " AND channel_id=?")))
        return false;
    q.bind(1, id);
    if (!channelId.empty())
        q.bind(2, channelId);
    if (!q.step())
        return false;
    out = readMessage(q);
    return true;
}

bool JZAgentChatStore::deleteMessage(const std::string &channelId, const std::string &id)
{
    if (!m_db || channelId.empty() || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "UPDATE messages SET deleted=1, text='' WHERE channel_id=? AND id=?"))
        return false;
    q.bind(1, channelId);
    q.bind(2, id);
    q.step();
    return q.isDone();
}

bool JZAgentChatStore::setMessageTask(const std::string &channelId, const std::string &id,
                                      const std::string &taskId, const std::string &ctxId)
{
    if (!m_db || channelId.empty() || id.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "UPDATE messages SET task_id=?, ctx_id=? WHERE channel_id=? AND id=?"))
        return false;
    q.bind(1, taskId);
    q.bind(2, ctxId);
    q.bind(3, channelId);
    q.bind(4, id);
    q.step();
    return q.isDone();
}

int JZAgentChatStore::messageCount(const std::string &channelId) const
{
    if (!m_db || channelId.empty())
        return 0;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT COUNT(*) FROM messages WHERE channel_id=? AND deleted=0"))
        return 0;
    q.bind(1, channelId);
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
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT seq, created_at FROM messages"
                          " WHERE channel_id=? AND deleted=0 ORDER BY seq DESC LIMIT 1"))
        return false;
    q.bind(1, channelId);
    if (!q.step())
        return false;
    seq = q.columnInt64(0);
    createdAt = q.columnInt64(1);
    return true;
}

bool JZAgentChatStore::lastMessagePreview(const std::string &channelId, std::string &senderName,
                                          std::string &text) const
{
    senderName.clear();
    text.clear();
    if (!m_db || channelId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT user_name, text, images, attachments FROM messages"
                          " WHERE channel_id=? AND deleted=0 ORDER BY seq DESC LIMIT 1"))
        return false;
    q.bind(1, channelId);
    if (!q.step())
        return false;
    senderName = q.columnText(0);
    text = q.columnText(1);
    // 只有附件没文字的消息: 给会话列表一个能看懂的摘要(和微信"发了一张图片"同理)
    bool blank = true;
    for (size_t i = 0; i < text.size(); ++i)
    {
        const char c = text[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
        {
            blank = false;
            break;
        }
    }
    if (blank)
    {
        const string imgs = q.columnText(2);
        const string atts = q.columnText(3);
        text = !imgs.empty() && imgs != "[]" ? string("[图片]")
             : (!atts.empty() && atts != "[]" ? string("[媒体]") : string());
    }
    return true;
}

bool JZAgentChatStore::unreadOf(const std::string &channelId, long long sinceSeq,
                                const std::string &meId, int &unread, int &mentions) const
{
    unread = 0;
    mentions = 0;
    if (!m_db || channelId.empty() || meId.empty())
        return false;
    {
        JZSqlQuery q;
        if (!q.prepare(*m_db, "SELECT COUNT(*) FROM messages"
                              " WHERE channel_id=? AND deleted=0 AND seq>? AND user_id<>?"))
            return false;
        q.bind(1, channelId);
        q.bind(2, (int64_t)sinceSeq);
        q.bind(3, meId);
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
        if (!q.prepare(*m_db, "SELECT COUNT(*) FROM messages"
                              " WHERE channel_id=? AND deleted=0 AND seq>? AND user_id<>?"
                              " AND mentions LIKE ?"))
            return true;                    // 未读数已经算出来了, @ 数取不到就当 0
        q.bind(1, channelId);
        q.bind(2, (int64_t)sinceSeq);
        q.bind(3, meId);
        q.bind(4, "%" + meId + "%");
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
                       " tools_json, memory_override, enabled, created_at, updated_at, created_by,"
                       " phase, route)"
                       " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)"))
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
        q.bind(14, b.route);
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
                   " tools_json=?, memory_override=?, enabled=?, updated_at=?, phase=?, route=?"
                   " WHERE user_id=?"))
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
    q.bind(11, b.route);
    q.bind(12, b.userId);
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
    b.route = q.columnText(13);     // '' / 'bot' / 'user:<id>'(见 JZChatBot::route)
    return b;
}

// bots 表的列清单(readBot 按位置读, 所以 SELECT 与它必须一一对应)。
static const char *kBotColumns =
    "user_id, agent_id, name, description, dir, model, tools_json,"
    " memory_override, enabled, created_at, updated_at, created_by, phase, route";

bool JZAgentChatStore::findBot(const std::string &userId, JZChatBot &out) const
{
    if (!m_db || userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, string("SELECT ") + kBotColumns +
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
    if (!q.prepare(*m_db, string("SELECT ") + kBotColumns +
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
                   "SELECT current_epoch, task_id, ctx_id, last_msg_seq, ctx_at, updated_at"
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
    out.ctxAt = q.columnInt64(4);
    out.updatedAt = q.columnInt64(5);
    return true;
}

bool JZAgentChatStore::upsertChannelState(const JZChatChannelState &st)
{
    if (!m_db || st.channelId.empty() || st.userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "INSERT INTO channel_meta(channel_id, user_id, current_epoch, task_id,"
                   " ctx_id, last_msg_seq, ctx_at, updated_at) VALUES(?,?,?,?,?,?,?,?)"
                   " ON CONFLICT(channel_id, user_id) DO UPDATE SET"
                   " current_epoch=excluded.current_epoch, task_id=excluded.task_id,"
                   " ctx_id=excluded.ctx_id, last_msg_seq=excluded.last_msg_seq,"
                   " ctx_at=excluded.ctx_at, updated_at=excluded.updated_at"))
        return false;
    q.bind(1, st.channelId);
    q.bind(2, st.userId);
    q.bind(3, st.currentEpoch);
    q.bind(4, st.taskId);
    q.bind(5, st.ctxId);
    q.bind(6, (int64_t)st.lastMsgSeq);
    q.bind(7, (int64_t)st.ctxAt);
    q.bind(8, (int64_t)(st.updatedAt > 0 ? st.updatedAt : nowMs()));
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

bool JZAgentChatStore::setChannelCtxAt(const std::string &channelId, const std::string &userId,
                                       long long atMs)
{
    if (!m_db || channelId.empty() || userId.empty())
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "UPDATE channel_meta SET ctx_at=?, updated_at=? WHERE channel_id=? AND user_id=?"))
        return false;
    q.bind(1, (int64_t)(atMs > 0 ? atMs : nowMs()));
    q.bind(2, (int64_t)nowMs());
    q.bind(3, channelId);
    q.bind(4, userId);
    q.step();
    return q.isDone();
}

vector<JZChatChannelState> JZAgentChatStore::listChannelStates() const
{
    vector<JZChatChannelState> out;
    if (!m_db)
        return out;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT channel_id, user_id, current_epoch, task_id, ctx_id, last_msg_seq,"
                   " ctx_at, updated_at FROM channel_meta ORDER BY updated_at DESC"))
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
        s.ctxAt = q.columnInt64(6);
        s.updatedAt = q.columnInt64(7);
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
