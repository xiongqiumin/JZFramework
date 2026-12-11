#ifndef JZ_AGENT_CHAT_STORE_H_
#define JZ_AGENT_CHAT_STORE_H_

#include <map>
#include <string>
#include <vector>

#include "JZJson.h"

class JZSqlDatabase;

// ---------------------------------------------------------------------------
// JZAgentChatStore —— 账号 / 协作空间 / 群聊消息的落盘层(data/chat.db)
//
// 与 JZAgentTaskStore 同一套约定:
//   · 打开失败不退化成内存库, 直接报错(群聊存不住就没有意义);
//   · 表结构在 open() 里 CREATE TABLE IF NOT EXISTS, 幂等;
//   · 所有时间都是 epoch 毫秒。
//
// 为什么不用 JSON 文件: 消息是追加型的, 每次整体重写会随消息数线性变慢;
// 而且"按 channel + seq 增量拉"正是 SQLite 的主键索引能直接满足的形状。
// ---------------------------------------------------------------------------

struct JZChatUser
{
    std::string id;
    std::string name;
    std::string role;        // admin / member
    std::string status;      // active / disabled
    long long createdAt = 0;
    long long lastLoginAt = 0;
    std::string createdBy;
    std::string settingsJson;   // 用户设置(JSON 对象文本, 如 recentDirs)
};

// 注册邀请: 管理员生成一条带 code 的链接, 谁拿着它就能自己注册一个普通用户。
// 一次性: usedBy 非空即作废; expiresAt = 0 表示不过期。
struct JZChatInvite
{
    std::string id;
    std::string code;
    std::string createdBy;
    long long createdAt = 0;
    long long expiresAt = 0;
    std::string usedBy;
    long long usedAt = 0;
};

struct JZChatSpace
{
    std::string id;
    std::string name;
    std::string ownerId;
    long long createdAt = 0;
};

struct JZChatChannel
{
    std::string id;
    std::string spaceId;
    std::string name;
    // 群简介/群信息: 由建群人填写, 会作为背景知识注入该群 bot 的派活提示词
    std::string description;
    std::string kind;        // default / topic
    long long createdAt = 0;
};

struct JZChatMessage
{
    std::string id;
    std::string channelId;
    long long seq = 0;
    std::string senderKind;  // user / bot / system  (库里列名 user_kind)
    std::string senderId;    // users.id (bot 也是 users 一行)
    std::string senderName;
    std::string text;
    std::string taskId;
    std::string ctxId;          // 该任务对应的上下文(派活后回填)
    std::string mentionsJson;   // [{kind,id,name}]
    std::string linksJson;      // [{url,title}]  html 快照条目
    std::string imagesJson;     // [dataUrl,...]  图片附件(多模态)
    // 这条消息是不是"完整的一轮回复":
    //   ''            正常回复(跑到自然结束)
    //   interrupted   被用户「停止执行」打断, 内容是中断前已产出的残段
    //   timeout       单轮超时后 bot 被强制收尾, 内容是"总结当前进度"那一轮
    // 打断类的正文照样入库(不白跑), 但界面上要能看出来不是完整答复。
    std::string status;
    long long createdAt = 0;
    bool deleted = false;
};

// bot = users 里 role='bot' 的一行 + 这张表里的定义。主键就是 users.id,
// 换 cli 只改 agent_id, 其余(成员/消息/群状态)一处都不用动。
struct JZChatBot
{
    std::string userId;
    std::string agentId;         // 指派到哪个 cli
    std::string name;
    std::string description;     // 人格/提示词
    std::string dir;             // 产物目录, 相对 cli rootDir; 必填(空 = 数据错误)
    std::string model;           // 固定模型名; 必填(不继承 cli selectedModel)
    std::string toolsJson;       // 工具名白名单, '[]' = 一个工具都不给(不继承)
    int memoryOverride = 0;      // 0 关(默认) / 1 开; 不继承顶层 memory.enabled
    bool enabled = true;
    // edit = 只在 server 上(还没下发); deployed = 定义已下发到它那台 cli。
    // 只有 cli 在线才能部署 —— 离线时保存只会更新 server, 等它上线自动同步。
    std::string phase = "edit";
    long long createdAt = 0;
    long long updatedAt = 0;
    std::string createdBy;
};

// 一个群聊 id(channelId + userId) 的当前推进状态。换 cli/换代都不变。
struct JZChatChannelState
{
    std::string channelId;
    std::string userId;
    int currentEpoch = 1;
    std::string taskId;
    std::string ctxId;
    long long lastMsgSeq = 0;
    long long updatedAt = 0;
};

// 定时任务: 一个群里的一个 bot 按周期自动跑一轮。
//   触发在 server 侧(5s 巡检): 到点就向 bot 下发一条 origin='schedule' 的任务,
//   回复照常落到这个群。spec_json 是简化版 rrule(见 JZAgentHttpServer::nextScheduleRunMs)。
struct JZChatSchedule
{
    std::string id;
    std::string channelId;    // 落到哪个群
    std::string userId;       // bot 的 users.id
    std::string title;        // 显示名(空 = 用 prompt 前缀)
    std::string prompt;       // 触发时给 bot 的指令
    // {"kind":"once","atMs":N} / {"kind":"interval","minutes":N}
    // {"kind":"daily","hour":H,"minute":M} / {"kind":"weekly","weekday":W,"hour":H,"minute":M}
    std::string specJson;
    long long nextRunMs = 0;  // 下次触发(epoch ms); 0 = 不再触发
    bool enabled = true;
    std::string createdBy;
    long long createdAt = 0;
    long long updatedAt = 0;
    long long lastRunMs = 0;
    std::string lastTaskId;
    std::string lastError;    // 上次跳过的原因(离线/正忙/配置失效), 只给人看
    int runCount = 0;
};

// 一代上下文: epoch 从 1 递增, 一个 taskId 一个 ctx 文件。
struct JZChatEpoch
{
    std::string channelId;
    std::string userId;
    int epoch = 1;
    std::string taskId;
    std::string ctxId;
    std::string reason;          // init / compress / manual
    long long seqFrom = 0;
    long long seqTo = 0;
    long long createdAt = 0;
};

class JZAgentChatStore
{
public:
    explicit JZAgentChatStore(const std::string &dataDir);
    ~JZAgentChatStore();

    bool open(std::string &error);
    void close();
    bool isOpen() const;
    const std::string &dbFile() const { return m_dbFile; }

    // ---- 账号 ----
    // 密码是登录凭据(PBKDF2 的 salt/hash); token 只存 sessions 表当会话缓存。
    bool createUser(const JZChatUser &u, const std::string &passwordSalt,
                    const std::string &passwordHash, std::string &error);
    bool findUser(const std::string &id, JZChatUser &out) const;
    bool findUserByName(const std::string &name, JZChatUser &out) const;
    bool userPassword(const std::string &id, std::string &salt, std::string &hash) const;
    std::vector<JZChatUser> listUsers() const;
    // 只用于"注册时邀请被并发抢走"这种回滚, 正常删账号请走 status=disabled
    bool deleteUser(const std::string &id);
    bool setUserRole(const std::string &id, const std::string &role);
    bool setUserStatus(const std::string &id, const std::string &status);
    bool setUserPassword(const std::string &id, const std::string &salt,
                         const std::string &hash);
    // 用户设置: 存一个 JSON 对象文本; 空串 = 还没设置过
    bool getUserSettings(const std::string &id, std::string &out) const;
    bool setUserSettings(const std::string &id, const std::string &settings);
    bool touchUserLogin(const std::string &id);
    int countUsers() const;

    // ---- 会话缓存(随机 token 的 sha256) ----
    // 单会话: 同一账号只保留一条有效会话(新登录会把旧设备顶下线)。
    // expiresAt=0 = 永不过期; 失效只有四条路: 重新登录 / 退出 / 改密 / 删号。
    bool createSession(const std::string &tokenHash, const std::string &userId,
                       long long expiresAt);
    // 查 token 对应的有效用户; 过期/禁用都返回 false
    bool findSessionUser(const std::string &tokenHash, JZChatUser &out) const;
    bool deleteSession(const std::string &tokenHash);
    bool deleteSessionsOfUser(const std::string &userId);
    int pruneSessions();

    // ---- 注册邀请 ----
    std::string createInvite(const std::string &code, const std::string &createdBy,
                             long long expiresAt);
    bool findInvite(const std::string &code, JZChatInvite &out) const;
    bool consumeInvite(const std::string &code, const std::string &userId);
    std::vector<JZChatInvite> listInvites(int limit) const;

    // ---- 协作空间 ----
    std::string createSpace(const std::string &name, const std::string &ownerId);
    bool findSpace(const std::string &id, JZChatSpace &out) const;
    std::vector<JZChatSpace> listSpaces() const;
    std::vector<JZChatSpace> spacesOfUser(const std::string &userId) const;
    bool deleteSpace(const std::string &id);
    // 成员: kind = user / bot(只是标签, 权威是 users.role), userId = users.id
    bool addMember(const std::string &spaceId, const std::string &kind, const std::string &userId);
    bool removeMember(const std::string &spaceId, const std::string &kind, const std::string &userId);
    std::vector<std::pair<std::string, std::string> > spaceMembers(const std::string &spaceId) const;
    bool isSpaceMember(const std::string &spaceId, const std::string &userId) const;

    // ---- 群聊 ----
    std::string createChannel(const std::string &spaceId, const std::string &name,
                              const std::string &kind, const std::string &description = std::string());
    // 后台「群设置」: 改群名 / 群简介(都会覆盖)
    bool updateChannel(const std::string &id, const std::string &name, const std::string &description);
    bool findChannel(const std::string &id, JZChatChannel &out) const;
    std::vector<JZChatChannel> listChannels(const std::string &spaceId) const;
    bool deleteChannel(const std::string &id);

    // ---- bot 定义(bot 是 users 一行 + bots 一行) ----
    // createBot 同时建 users(role='bot', 无密码) 与 bots 行
    bool createBot(const JZChatBot &b, std::string &error);
    bool updateBot(const JZChatBot &b);
    bool findBot(const std::string &userId, JZChatBot &out) const;
    std::vector<JZChatBot> listBots() const;
    // 删 bot = 删 users 行 + bots 行(历史消息保留)
    bool deleteBot(const std::string &userId);

    // ---- 群聊推进状态(一个 channelId + userId 一行) ----
    bool getChannelState(const std::string &channelId, const std::string &userId,
                         JZChatChannelState &out) const;
    bool upsertChannelState(const JZChatChannelState &st);
    std::vector<JZChatChannelState> listChannelStates() const;
    bool appendEpoch(const JZChatEpoch &e);
    std::vector<JZChatEpoch> listEpochs(const std::string &channelId,
                                        const std::string &userId) const;
    // 只更新派活游标(热路径, 不碰其它列)
    bool setChannelLastSeq(const std::string &channelId, const std::string &userId,
                           long long lastMsgSeq);
    bool deleteChannelStates(const std::string &channelId);

    // ---- 定时任务(channelId × bot) ----
    // 只存定义与"下次触发时刻", 不存执行状态(任务本身仍进 tasks.db)。
    std::string createSchedule(const JZChatSchedule &s);       // 返回新 id; 失败空串
    bool updateSchedule(const JZChatSchedule &s);              // 按 id 覆盖可控字段
    bool deleteSchedule(const std::string &id);
    bool findSchedule(const std::string &id, JZChatSchedule &out) const;
    // channelId 空 = 全部(管理台列表)
    std::vector<JZChatSchedule> listSchedules(const std::string &channelId = std::string()) const;
    // 到点且启用的前 limit 条(按 next_run_ms 升序)
    std::vector<JZChatSchedule> listDueSchedules(long long nowMs, int limit) const;
    // 触发后回写: 上次触发 / 下次触发 / 上次任务 / 跳过原因(run_count 自增)
    bool markScheduleRun(const std::string &id, long long lastRunMs, long long nextRunMs,
                         const std::string &lastTaskId, const std::string &error);
    bool setScheduleEnabled(const std::string &id, bool enabled);

    // 追加一条消息: 内部按 channel 取 max(seq)+1, 返回带 id/seq/createdAt 的完整记录
    bool addMessage(JZChatMessage &msg, std::string &error);
    // afterSeq >= 0: 增量; beforeSeq > 0: 往前翻; 都是升序返回
    std::vector<JZChatMessage> listMessages(const std::string &channelId, long long afterSeq,
                                            long long beforeSeq, int limit) const;
    bool findMessage(const std::string &channelId, const std::string &id,
                     JZChatMessage &out) const;
    bool deleteMessage(const std::string &channelId, const std::string &id);
    int messageCount(const std::string &channelId) const;
    // ---- 未读(一个 (channelId, userId) 一条读游标) ----
    // 单独一张 channel_reads, 不塞进 channel_meta: 后者的行是"群 × bot 的任务链状态",
    // 混进人的读游标会让 chatTaskIdFor / listChannelStates 多出一批无主行。
    long long channelReadSeq(const std::string &channelId, const std::string &userId) const;
    bool setChannelReadSeq(const std::string &channelId, const std::string &userId, long long seq);
    // 最后一条(未删)消息的 seq / 时间; 没有消息返回 false(seq/at 保持 0)
    bool lastMessageOf(const std::string &channelId, long long &seq, long long &createdAt) const;
    // sinceSeq 之后的未读数 + 其中 "@我" 的条数(自己发的不算)
    bool unreadOf(const std::string &channelId, long long sinceSeq, const std::string &meId,
                  int &unread, int &mentions) const;
    // 回填这条消息触发的任务(派活成功后调)
    bool setMessageTask(const std::string &channelId, const std::string &id,
                        const std::string &taskId, const std::string &ctxId);

private:
    std::string nextId(const char *prefix);
    // 一群一表: 表名 = msg_<channelId>。channelId 只允许 [A-Za-z0-9_-]。
    bool ensureMessageTable(const std::string &channelId);
    std::string msgTable(const std::string &channelId) const;
    void dropMessageTable(const std::string &channelId);

    JZSqlDatabase *m_db = nullptr;
    std::string m_dataDir;
    std::string m_dbFile;
    int m_seq = 0;
};

// 生成 "u<毫秒>-<序号>" 形状的 id(与任务号同一风格, 便于日志里肉眼对齐)
std::string jzChatNewId(const char *prefix);

#endif // !JZ_AGENT_CHAT_STORE_H_
