// JZChatModule —— 账号 / 协作空间 / 群聊 / 单聊 / 定时任务
//
// 从 JZAgentChatService.cpp 搬过来的业务域。鉴权模型见 JZAuthModule:
//   用户名 + 密码是登录凭据(PBKDF2+salt 入库); 登录成功随机生成 session token,
//   只把 sha256(token) 存 sessions 表并设过期时间, 原文给 cookie / Bearer 当缓存。
//
// 权限模型:
//   普通用户(member)只进群聊; 管理员(admin/superadmin)额外能进管理台(/manage 与 agent/task API)。
//   群可见性: chatCanSeeChannel(在 space_members 里) / chatCanSpeakChannel(可见 + 是 user 成员);
//   admin 全局可见, 但**没入群不能往群里发消息**, 私聊也不可旁观(chatBroadcastChannel)。
//
// ⚠ 单聊(dm): channels.kind=dm, name 为空(同一行对两端看到的是不同的人),
//   标题必须按"我是谁"现算(见 chatDmPeerId / chatConversationJson)。
//   企业内部用户之间**没有好友关系**: 同 server 的账号天然互为联系人。
#ifndef JZ_CHAT_MODULE_H_
#define JZ_CHAT_MODULE_H_

#include <map>
#include <set>
#include <string>
#include <vector>

#include "JZAgentChatStore.h"   // JZChatMessage / JZChatSchedule(⚠ 必须完整类型,
                                 //   同 JZFsModule.h 里 JZHubPackFsRes 的教训)
#include "JZAgentHubPacket.h"   // JZHubPackBotCallReq(信号参数的完整类型)
#include "JZServerModule.h"

class JZHttpRequest;
class JZHttpServerClient;

class JZChatModule : public JZServerModule
{
public:
    explicit JZChatModule(JZServerContext *ctx, JZAgentHttpServer *srv,
                          JZObject *parent = nullptr);
    ~JZChatModule() override;

    // ---- 登录 ----
    void onApiAuthLogin(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAuthLogout(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAuthMe(JZHttpServerClient *client, const JZHttpRequest &req);
    // 自助改密: 验旧密码 -> 换新 -> 旧会话全失效, 当前设备换发新 token(不把自己踢掉)
    void onApiAuthPassword(JZHttpServerClient *client, const JZHttpRequest &req);
    // 用邀请码注册: 管理员生成链接, 用户自己填名字 + 密码建号并直接登录
    void onApiAuthRegister(JZHttpServerClient *client, const JZHttpRequest &req);
    // 当前登录用户的通用设置: GET 读(可按 key 细粒度), POST 写(key/value 或整份 settings)
    void onApiUserSettings(JZHttpServerClient *client, const JZHttpRequest &req);

    // ---- 后台(仅 admin) ----
    void onApiAdminUsers(JZHttpServerClient *client, const JZHttpRequest &req);      // GET 列表
    // 注册邀请: GET 列表 / POST 生成一条新链接
    void onApiAdminInvites(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAdminUserUpdate(JZHttpServerClient *client, const JZHttpRequest &req); // 改角色/禁用/重置密码
    void onApiAdminSpaces(JZHttpServerClient *client, const JZHttpRequest &req);     // GET 列表 / POST 新建
    void onApiAdminSpaceDetail(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAdminSpaceMembers(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAdminBots(JZHttpServerClient *client, const JZHttpRequest &req);       // 在线 cli 上报的 bot 清单
    // CLI 管理: 一台 cli 的远端节点清单(link 模式 agent_node, 定义真源在 server)。
    //   GET  /api/admin/clis                 → {clis:[{agentId,online,modelName,nodes,runtime}]}
    //   POST /api/admin/clis {agentId,nodes} → 覆盖保存(落 agents.json) + 在线即刻 nodeConfig 下发
    //   POST /api/admin/clis {action:register|reset, agentId, name?, token} ← token 必传(页面随机生成)
    void onApiAdminClis(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAdminBilling(JZHttpServerClient *client, const JZHttpRequest &req);    // 群聊计费统计
    void onApiAdminChatContext(JZHttpServerClient *client, const JZHttpRequest &req);// 群聊上下文(查看/重置/压缩)
    void onApiAdminChatHealth(JZHttpServerClient *client, const JZHttpRequest &req);// 群聊 bot 健康状态
    // 定时任务(群聊 × bot): 到点由 server 自动向 bot 派一轮活, 回复落回该群。
    //   GET  /api/admin/schedules              → {schedules:[...]}
    //   POST /api/admin/schedules {action...}  → create / update / delete / toggle / run
    void onApiAdminSchedules(JZHttpServerClient *client, const JZHttpRequest &req);

    // ---- 群聊(登录用户) ----
    void onApiChannels(JZHttpServerClient *client, const JZHttpRequest &req);        // GET 列表 / POST 新建
    void onApiChannelUpdate(JZHttpServerClient *client, const JZHttpRequest &req);   // POST 后台群设置(改名/群简介)
    // POST 后台「解散群聊」: 删群 + 消息表 + 未读/上下文代/派活状态 + 该群定时任务(admin)。
    // 群里还有 bot 在跑时返回 409。任务历史与计费明细保留。
    void onApiChannelDelete(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiChannelsRead(JZHttpServerClient *client, const JZHttpRequest &req);    // POST 我的未读游标
    void onApiMessages(JZHttpServerClient *client, const JZHttpRequest &req);        // GET 拉取 / POST 发送
    void onApiMessageDelete(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiSpaceMembersView(JZHttpServerClient *client, const JZHttpRequest &req); // 右侧成员列表

    // ---- 联系人与单聊(登录用户) ----
    // GET  /api/contacts                  → {contacts:[{id,name,role,online,channelId?}]}
    // GET  /api/contacts?q=xx             → 按名字过滤(侧栏搜索框/加人弹窗共用同一条)
    // POST /api/contacts {action:"dm",userId} → {ok, channelId, created}
    void onApiContacts(JZHttpServerClient *client, const JZHttpRequest &req);
    // GET /api/users/search?q=xxx  → {users:[{id,name,role,channelId?}]}
    void onApiUsersSearch(JZHttpServerClient *client, const JZHttpRequest &req);
    // 群聊 bot 打断(POST /api/chat/bots/interrupt)  body { channelId, userId, mode?, text? }
    //   stop  = 停掉这个 bot 在本群这一轮(已产出的正文仍会落成消息), 右栏右键用;
    //   steer = 语义打断(cli 立刻 abortRun + 禁工具 + 跑一个收尾轮), 输入框 `@bot /stop` 用。
    void onApiChatBotInterrupt(JZHttpServerClient *client, const JZHttpRequest &req);

    // ---- cli 域信号接进来 ----
    // bot 派活(同群另一个 bot, 异步): 校验 + 建子任务 + 群里留痕, 受理即回子任务 id。
    // 子任务结束后由 TaskService::wakeParentOf 唤醒父 bot 再走一轮, 不走等待式回包。
    void onCliBotCallReq(uint64_t conn, const JZHubPackBotCallReq &req);
    // cli 查**当前任务**的状态/进度(task_status): 任务记录 + 子任务都在 server 侧,
    // cli 看不到 —— 拼成"状态 + 在做什么 + 已产出正文 + 子任务进度"回包给模型。
    void onCliTaskStatusReq(uint64_t conn, const std::string &reqId,
                            const std::string &taskId);
    // cli 中止当前这一轮(task_cancel): mode = stop(硬停) / steer(语义打断, text 是要插的话)。
    // 与网页右栏「停止执行」/ 输入框 `/stop` 是同一条路(共用 chatInterruptBot)。
    void onCliTaskCancelReq(uint64_t conn, const std::string &reqId,
                            const std::string &taskId, const std::string &mode,
                            const std::string &text);
    // cli 翻这个会话的聊天记录(chat_history): bot 的上下文只装最近这一代(隔太久起新一代),
    // 更早的对话由它按需回查 —— 数据在 chat.db, 所以由聊天模块组回包。
    // beforeMs<=0 = 从现在往前; keyword 空 = 不过滤; excludeBotId 非空 = 排除 bot 自己的回复。
    void onCliChatHistoryReq(uint64_t conn, const std::string &reqId,
                             const std::string &channelId, long long beforeMs, int limit,
                             const std::string &keyword, const std::string &excludeBotId);
    // cli 回传的插队未命中: taskId -> 待补的文本(任务终态后 recordContinue 补上, 不丢弃)
    void onHubTaskInputMiss(const std::string &taskId, const std::string &text);

    // ---- 任务事件回流(只收 reply / 终态; 工具与思考只更新 typing) ----
    void chatOnTaskEvent(const std::string &taskId, const std::string &type,
                         const Json::Value &data);
    // 任务收尾: 把累积的 reply 落成一条 bot 消息并清掉 typing
    void chatFinishRun(const std::string &taskId);

    // ---- 巡检(5s 定时器) ----
    // 群聊单轮超时提示 + 「停止执行」兜底 + 过期记录清扫
    // (bot 唤醒重试已搬到 JZTaskService::retryChildWakes —— 回收属于任务链路)
    void reapChatTurns();
    // 定时任务到点触发(一次最多 8 条, 防止停机后一次补跑一整批)
    void runDueSchedules();
    // 单聊文件过期清理(5s 巡检里按小时节流)
    void reapDmFiles();
    // 控制台任务文件过期清理(同一条巡检, 同一套 TTL 判定)

    // 常连断开宽限期到点: 确认离线并推送
    void flushUserOfflineStates();

    // ---- 供别的模块调用 ----
    // 开一个"在跑的 bot 回帖"记录(任务终态时 chatFinishRun 把回复落成消息)。
    // 子任务回收(TaskService::wakeParentOf)也要开 —— 父 bot 那一轮同样要回显到群聊。
    // ⚠ ChatRun 是 private 结构(见下面), 所以这里用 taskId + 字段传, 不用 ChatRun&。
    void chatOpenRun(const std::string &taskId, const std::string &channelId,
                     const std::string &spaceId, const std::string &botKey,
                     const std::string &agentId, const std::string &botName);
    // 子任务回收(TaskService::wakeParentOf)还要: 取已产出的正文 / 开 typing / 推 bot 状态
    std::string chatTaskReplyText(const std::string &taskId) const;
    void chatTyping(const std::string &spaceId, const std::string &channelId,
                    const std::string &botKey, const std::string &botName, bool on);
    void chatPushBotStates(const std::string &spaceId);
    void flushTaskMissInputs(const std::string &taskId,
                             const std::string &onlyText = std::string());
    // 控制台对群聊任务接着说: 把管理员这轮输入同步成一条群消息
    void chatMirrorConsoleTurn(const std::string &channelId, const std::string &senderId,
                               const std::string &text, const Json::Value &images);
    // 群聊来源任务的「接着说」提示词: 补"群聊背景 + 说话人身份"; 非群聊任务返回空
    std::string chatContextualPrompt(const std::string &taskId, const Json::Value &body);
    std::string chatSpaceOfChannel(const std::string &channelId) const;
    bool chatCanSeeChannel(const JZChatSession &s, const std::string &channelId,
                           std::string &spaceId) const;
    bool chatCanSpeakChannel(const JZChatSession &s, const std::string &channelId,
                             std::string &spaceId) const;
    bool findBot(const std::string &botKey, Json::Value &bot, std::string &agentId,
                 std::string &botId) const;
    // bot 任务的工作区(绝对路径) = <agent rootDir>/<bot.dir>
    std::string botWorkspaceOf(const std::string &agentId, const std::string &botDir) const;
    // 某台 cli 该有的 bot 包(定义 + bot.json 文本): 定义真源在 chat.db, hello/改动时下发
    std::vector<jz_hub::BotPackage> botPackagesFor(const std::string &agentId) const;
    Json::Value allBotsJson() const;
    // ---- bot 路由: 群里 @ 到这个 bot 时, 这一轮由**谁**承接 ----
    //   "" / "bot:<id>"  = 它自己接待(前台: cli 不给它挂终端/文件/联网工具, 能一句话答完
    //                      就答, 要动手的活由它用 call_bot 交给后台的 bot);
    //   "user:<userId>"  = 委托后台 —— 群里显示的仍是 bot 的名字, 实际由那台 cli 上以这个
    //                      人身份开的任务来做(带全套工具)。
    // 真源 = bots 表的 route 列(管理台可改); JZAgentCliServer 经 setBotRouteProvider 拿同一份。
    std::string botRouteOf(const std::string &botKey) const;
    // 群聊开场白: 作为 body.groupContext 下发, 由 cli 拼进 system prompt
    std::string chatGroupPreamble(const std::string &channelId,
                                  const std::string &botUserId = std::string()) const;
    // 一个 space 内某个 bot 的实时状态(在线/忙/失败)
    Json::Value chatBotStateOf(const std::string &spaceId, const std::string &botKey);
    // 人的在线状态(整份推该 space 的成员在线表)
    void chatPushUserStates(const std::string &spaceId);
    void chatPushUserStateToSpaces(const std::string &userId);
    // 按**会话**广播(群聊/单聊都走这条): dm 只发两端的人, 且 admin 不越权(私聊不可旁观)
    void chatBroadcastChannel(const std::string &channelId, const std::string &event,
                              const Json::Value &v);

private:
    // ---- 群聊内部 ----
    void chatDispatchMentions(const JZChatMessage &msg, const Json::Value &mentions,
                              const JZChatSession &who, const std::string &channelId,
                              const std::string &spaceId, const std::string &publicBase);
    void chatBroadcast(const std::string &spaceId, const std::string &event,
                       const Json::Value &v);
    std::string chatDmPeerId(const std::string &channelId, const std::string &meId) const;
    // 一个会话的侧栏条目(群聊/单聊同一形状): 未读数、最后一条摘要、dm 的对端信息
    Json::Value chatConversationJson(const JZChatChannel &c, const std::string &meId) const;
    bool chatAgentInChannel(const std::string &channelId, const std::string &agentId) const;
    // 归属判定的两半(见 onCliChatHistoryReq): 群聊按 space_members / 单聊按 channel_members。
    bool chatAgentInSpace(const std::string &channelId, const std::string &agentId) const;
    bool chatAgentInDm(const std::string &channelId, const std::string &agentId) const;
    // 群聊上下文代(epoch): ctxId = chat-<channel>-<botUserId>-e<N>
    std::string chatContextIdFor(const std::string &channelId, const std::string &userId);
    // 换代: reason = "manual"(管理员点的) / "stale"(上一条群消息离太久, 自动换)。
    std::string chatResetContextEpoch(const std::string &channelId, const std::string &userId,
                                      const std::string &reason = std::string("manual"));
    // chatContextIdFor 的"只读当前代"版本: 不做过期判定、也不落库。
    // chatResetContextEpoch 用它 —— 否则两者会互相递归(过期 -> 换代 -> 又判过期)。
    std::string chatCurrentCtxId(const std::string &channelId, const std::string &userId) const;
    // 派活成功后把"这一代上下文对应的最后一条群消息时刻"写进 channel_meta(ctx_at)。
    // 新鲜度窗口就是拿它算的: 之后隔超过 chat.contextFreshHours 才有人说话, 这一代就算过期。
    // atMs<=0 = 用当前时刻。只在派活**成功**后调(没派出去就不该刷新这一代的新鲜度)。
    void chatMarkContextUsed(const std::string &channelId, const std::string &userId,
                             long long atMs = 0) const;
    // 这一代上下文是否已经"过期": 距它对应的最后一条群消息超过 chat.contextFreshHours
    // 就过期 → 下一次派活起一代**全新**上下文(旧代文件保留, 不做压缩)。
    //   过期判定与换代的唯一出口, chatDispatchMentions / fireSchedule 都走 chatContextIdFor,
    //   不要各自再写一份时间比较。lastAtMs<=0(老库没记过时刻)按"没过期"处理。
    bool chatContextStale(const std::string &channelId, const std::string &userId) const;
    void chatInvalidateMembers(const std::string &spaceId);
    void chatLoadMembers(const std::string &spaceId);
    // 群被解散后清掉"按 channelId 分键"的进程内缓存
    void chatForgetChannel(const std::string &channelId, const std::string &spaceId);
    long long chatLastDispatchSeq(const std::string &channelId, const std::string &userId) const;
    // 群聊同 bot 复用 taskId: 在跑→插队, 空闲→接着说, 无→新建
    std::string chatTaskIdFor(const std::string &channelId, const std::string &userId);
    // 群聊 bot 打断的统一入口(右栏右键 / 输入框 /stop 共用, 不要各写一份)
    int chatInterruptBot(const std::string &channelId, const std::string &botKey,
                         const std::string &mode, const std::string &byUserId,
                         const std::string &text, std::string &error);
    // 简化版 rrule → 下次触发时刻(epoch ms); 非法/已过期返回 0 并填 error
    static long long nextScheduleRunMs(const std::string &specJson, long long fromMs,
                                       std::string &error);
    void fireSchedule(JZChatSchedule &sch, long long nowMs);
    Json::Value scheduleJson(const JZChatSchedule &s) const;

    // ---- 进程内状态(按 channelId / taskId 分键, 群被解散或任务收尾时清) ----
    // 在跑的 bot 回帖: taskId -> 上下文(只用于把 reply 落到哪条消息/哪个频道)
    struct ChatRun
    {
        std::string taskId, channelId, spaceId, botKey, agentId, botName, text;
        long long startedAt = 0;
        long long lastTypingMs = 0;
        bool failed = false;
        std::string contextFailed;   // 上下文压缩失败原因(非空 = 需要管理员干预)
        // 已被"停止执行"(右键成员列表): 已给 cli 发过 TaskCancel, 等终态收尾。
        bool stopping = false;
        long long stopAt = 0;
    };
    std::map<std::string, ChatRun> m_chatRuns;
    // 这一轮是不是"被打断的": taskId -> interrupted / timeout。收尾时写进消息的 status 列。
    // 不能只放在 ChatRun 里 —— 停止执行的 15s 兜底会先把 run erase 掉。
    std::map<std::string, std::string> m_chatInterruptStatus;
    // 已发过单轮超时提示的任务(同一任务只提示一次)
    std::set<std::string> m_turnTimeoutNotified;
    // 兜底已经收过尾、但任务本身还没终态的 taskId -> 收尾时间(避免同一轮落出两条消息)
    std::map<std::string, long long> m_chatClosedTasks;
    // 群聊 bot 健康状态: key = channelId+\x1f+botKey; 压缩失败后 bot 无法服务, 需管理员干预
    struct ChatBotHealth
    {
        bool failed = false;
        std::string reason;
        std::string taskId;   // 失败那轮的任务(干预后重发/追溯)
    };
    std::map<std::string, ChatBotHealth> m_chatBotHealth;
    // cli 回传的插队未命中: taskId -> 待补的文本
    std::map<std::string, std::vector<std::string> > m_missInputs;
    // 群聊上下文当前代: key = channelId+\x1f+agentId+\x1f+botId, value = 当前 ctxId(带 -e<N>)
    std::map<std::string, std::string> m_chatCtxCurrent;
    // 群聊派活游标: 同上键, value = 上次 @ 时已随提交带给 cli 的群消息 seq
    std::map<std::string, long long> m_chatLastDispatchSeq;
    // 群聊同 bot 复用 taskId: key = channelId+\x1f+botKey, value = 该链当前任务 taskId
    std::map<std::string, std::string> m_chatTaskIdCurrent;
    // bot 互派: 唤醒父 bot 的状态(幂等 + 重试队列)已搬到 JZTaskService
    //   (m_childWoken / m_childWakes, 见 wakeParentOf / retryChildWakes)——
    //   回收属于任务链路, 不该只认群聊; 这里只剩群专属的 ChatRun/typing。
    // 空间 -> 用户 id 列表(广播时按它过滤; 成员变更时失效)
    std::map<std::string, std::vector<std::string> > m_spaceUsers;
};

#endif // JZ_CHAT_MODULE_H_