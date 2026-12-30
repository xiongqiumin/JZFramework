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
    std::string spaceId;     // 群聊 = 所属空间; 单聊(dm) = "" (单聊不属于任何协作空间)
    std::string name;        // 群名; dm 的 name 存的是"显示用标题"(对端用户名), 由 server 填
    // 群简介/群信息: 由建群人填写, 会作为背景知识注入该群 bot 的派活提示词
    std::string description;
    std::string kind;        // group / dm (老库里的 default/topic 一律按 group 看待)
    long long createdAt = 0;

    // 是不是单聊(两人会话)。单聊没有 space, 成员在 channel_members 里。
    bool isDm() const { return kind == "dm"; }
};

// 联系人(**不再有"好友关系"**) —— 企业内部用户之间不存在好友/审批这件事:
// 同一台 server 上的账号天然互为联系人, 点一下就能开单聊(见 getOrCreateDmChannel)。
// 所以这里没有任何关系表, "联系人列表"就是对 users 表的一次查询。
//
// 历史上(本文件上一版)有过 friendships 表 + addFriend/areFriends, 用来模拟"加好友 ->
// 对方同意 -> 才能聊"。已删除: 那套审批语义与企业内部 IM 的实际需求不符(用户明确说
// "都是企业内部用户, 不需要对方同意")。老库里若留着这张表, 在 open() 里一次性 DROP。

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
    // 音视频等"大件"附件: [{kind:'audio'|'video', path, name, size, mime, dur}]
    // ⚠ 与 images 是**两条不同的路**:
    //   images  = data URL 直接喂给多模态模型(vision), 存库是因为要原样重算 contextHash;
    //   attachments = 落在群空间的文件, 库里只存相对路径 —— 音视频动辄几十 MB,
    //     base64 进 chat.db 会撑爆库、也会撞控制面 10MB 单包上限, 所以只存路径,
    //     播放走 /space/<channelId>/<path>。
    std::string attachmentsJson;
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
    // bot 路由(前台/后台的分界): 空 = 这个 bot 自己干活(默认);
    //   "bot"        = 前台接待 bot —— cli 不给它挂终端/文件/联网工具, 能一句话答完就答,
    //                  要动手的活由它用 call_bot 交给后台的 bot;
    //   "user:<id>"  = 委托后台 —— 群里显示的仍是 bot 的名字, 实际由那台 cli 上以这个
    //                  人身份开的任务来做(带全套工具)。
    std::string route;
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
    // 当前这一代上下文对应的**最后一条群消息时刻**(epoch ms)。
    // 新鲜度窗口(chatContextFreshHours)就是拿"现在 - 它"算的: 超过窗口, 下一次 @bot
    // 起一代全新上下文(见 JZChatModule::chatContextIdFor)。0 = 还没有这一代。
    long long ctxAt = 0;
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

// 端点注册表的一行(cli 或 node, 同表)。id 由 server 分配(AUTOINCREMENT),
// 全局唯一整数, 直接作为 JZNetFileTrans 的路由 id。
struct JZEndpoint
{
    int64_t id = 0;              // 0 = 尚未插入, 由 insertEndpoint 分配回填
    std::string kind;            // 'cli' | 'node'
    std::string agentId;         // cli = 自身 agentId; node = 归属 cli 的 agentId
    std::string name;            // cli 展示名(可空) / node 名(全局唯一)
    std::string host;            // node 用
    int port = 0;                // node 用
    std::string token;           // 接入凭据(明文可逆, 与 agents.json 同口径)
    bool enabled = true;
    // cli 档案(hello 抄回, node 行留空)
    std::string version, rootDir, project, modelName, modelWindowsJson;
    long long firstSeen = 0, lastSeen = 0;
    int connects = 0;
    long long createdAt = 0, updatedAt = 0;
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

    // ---- 会话成员(dm 用; 群聊的成员权威在 space_members) ----
    // 单聊会话 id 由两端 users.id 确定性派生("dm-<较小id>-<较大id>"), 所以同一个两人对
    // 无论谁发起、发起几次, 都落到同一个会话上, 不会出现重复单聊。
    std::string dmChannelId(const std::string &uidA, const std::string &uidB) const;
    // 幂等: 已有就返回它, 没有就建一个 dm 会话 + 两个成员。
    // 返回 id(空 = 失败), created 标出这次是否新建。
    std::string getOrCreateDmChannel(const std::string &uidA, const std::string &uidB,
                                     bool &created);
    bool addChannelMember(const std::string &channelId, const std::string &kind,
                          const std::string &userId);
    bool removeChannelMember(const std::string &channelId, const std::string &userId);
    std::vector<std::pair<std::string, std::string> > channelMembers(const std::string &channelId) const;
    bool isChannelMember(const std::string &channelId, const std::string &userId) const;
    // 我参与的全部会话(群 + 单聊)的 channel id 列表
    std::vector<std::string> channelIdsOfUser(const std::string &userId) const;
    // 所有单聊会话(文件过期清理用: dm 的空间目录有 TTL, 群聊没有)
    std::vector<JZChatChannel> listDmChannels() const;
    // 所有群聊会话(清理孤儿空间目录用: 目录还在但会话已删)
    std::vector<std::string> allChannelIds() const;
    // 确定性 id 的单聊会话(已存在就返回 true, 没有返回 false)
    bool findDmChannel(const std::string &uidA, const std::string &uidB,
                       JZChatChannel &out) const;

    // ---- 联系人(企内用户 + bot, 无"好友"审批) ----
    // 点一下就能开单聊, 不需要对方同意 —— 所以没有 add/remove 关系, 只有"能聊的人"查询。
    // 账号和 bot 都在里面(bot 也是 users 一行; 点它开单聊 = 直接跟它说话, 不用 @)。
    // 排除自己、排除已禁用; 按名字 LIKE 模糊过滤(空 = 全部)后排序(人在前、bot 在后)。
    std::vector<JZChatUser> listContacts(const std::string &meId,
                                         const std::string &keyword, int limit) const;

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
    // 只更新"这一代上下文对应的最后一条群消息时刻"(新鲜度窗口用它)。行不存在则不插。
    bool setChannelCtxAt(const std::string &channelId, const std::string &userId, long long atMs);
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
    // 最后一条(未删)消息的发送者与摘要(会话列表里那行 "张三: 你好"): 没有消息返回 false
    bool lastMessagePreview(const std::string &channelId, std::string &senderName,
                            std::string &text) const;
    // sinceSeq 之后的未读数 + 其中 "@我" 的条数(自己发的不算)
    bool unreadOf(const std::string &channelId, long long sinceSeq, const std::string &meId,
                  int &unread, int &mentions) const;
    // ---- 聊天记录查询(bot 的 chat_history 工具) ----
    // 按**时刻**取某个会话的记录: beforeMs 之前的最后 limit 条, 升序返回。
    //   keyword 非空 = 按正文模糊过滤(SQLite LIKE, 大小写不敏感);
    //   excludeBotId 非空 = 排除这个 bot 自己的回复(它已经在本轮上下文里, 再给一遍就是重复)。
    // 与 listMessages 的区别: listMessages 按 seq 游标翻页(给前端增量拉用), 这里按时间
    // 倒着找 —— "把上周那段对话调出来"是模型的需求, 它只知道时间不知道 seq。
    std::vector<JZChatMessage> messagesBefore(const std::string &channelId, long long beforeMs,
                                              int limit, const std::string &keyword,
                                              const std::string &excludeBotId) const;
    // 回填这条消息触发的任务(派活成功后调)
    bool setMessageTask(const std::string &channelId, const std::string &id,
                        const std::string &taskId, const std::string &ctxId);

    // ---- 端点注册表(cli + node, 取代 agents.json) ----
    // insert 分配全局唯一整数 id 并回填 ep.id; 重名(非空 name)或重复 cli agent_id 返回 false
    bool insertEndpoint(JZEndpoint &ep, std::string &error);
    bool updateEndpoint(const JZEndpoint &ep, std::string &error);
    bool deleteEndpoint(int64_t id);
    bool findEndpoint(int64_t id, JZEndpoint &out) const;
    bool findEndpointByName(const std::string &name, JZEndpoint &out) const;
    std::vector<JZEndpoint> listEndpoints(const std::string &kind = std::string()) const;
    // 清空整张表(agents.json -> endpoints 一次性迁移用)
    bool clearEndpoints();

private:
    std::string nextId(const char *prefix);
    // 单表 messages: 建表 + 把老库的 msg_<channelId> 表搬进来并删掉(一次性迁移)
    bool ensureMessagesTable();
    void migrateLegacyMessageTables();
    // 旧版"一会话一表"的辅助(只用于迁移/删除)
    std::string msgTable(const std::string &channelId) const;

    JZSqlDatabase *m_db = nullptr;
    std::string m_dataDir;
    std::string m_dbFile;
    int m_seq = 0;
};

// 生成 "u<毫秒>-<序号>" 形状的 id(与任务号同一风格, 便于日志里肉眼对齐)
std::string jzChatNewId(const char *prefix);

#endif // !JZ_AGENT_CHAT_STORE_H_
