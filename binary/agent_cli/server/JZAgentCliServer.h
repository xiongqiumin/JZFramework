#ifndef JZ_AGENT_CLI_SERVER_H_
#define JZ_AGENT_CLI_SERVER_H_

#include <map>
#include <set>
#include <string>
#include <vector>

#include "JZAgentChatStore.h"    // 账号/协作空间/群聊: SQLite(chat.db)
#include "JZAgentCliTask.h"      // JZCliConfig: 内置 agent 与 cli 共用配置
#include "JZAgentTaskStore.h"    // 任务历史: SQLite 摘要库
#include "JZJson.h"
#include "JZNet/JZNetPacket.h"   // JZNetPackPtr(onHubPacket 的入参)
#include "JZObject.h"

class JZHttpServer;

class JZTimer;
class JZNetServer;
class JZHttpServerClient;
class JZHttpRequest;

// ---------------------------------------------------------------------------
// JZAgentCliServer —— agent_cli 管理服务器
//   1) 控制面(hub): 等 cli 主动连进来, 点名下发 A2A Task;
//   2) 管理一系列 JZAgentCli 实例: **源码引用**, 每台跑在本进程的一个独立线程上
//      (见 JZInprocCli), 可 启停/重启/看状态; `agents` 为空 = 只当纯 hub(不起任何 cli);
//   3) cli 的日志走本进程的 JZLog(Agent 模块, 落到 <logFile 目录>/Agent.log),
//      提供后台网页 + 管理 API 查询。
//   网页/API 都在本类的 JZHttpServer 上; 端口由 config.http.* 控制。
//   内网穿透不在本进程里做: 需要时用独立的 jzfrps / jzfrpc 进程。
// ---------------------------------------------------------------------------

// 后台网页 / 管理 API 配置
//   HTTPS 只做加密(单向 TLS: 客户端不认证)。
//   鉴权只有一种: 账号密码(**users 表**的 PBKDF2), 随机会话 token 只存 sessions 表做缓存。
//   默认只绑 127.0.0.1, 对外开放必须靠网络隔离。
//   只有显式 ssl.enabled=false 才会退回明文(启动时打警告)。
struct JZCliServerHttpConfig
{
    std::string bind = "127.0.0.1";
    int port = 8088;

    bool sslEnabled = true;     // 是否用 TLS 提供网页 / API(默认开, 仅加密)

    // 是否信任反向代理写的 X-Forwarded-For。**默认 false**: 客户端 IP 一律取 TCP 对端。
    // 只有前面确实挂了 nginx 之类、且 http.bind 只对反代可达(通常 127.0.0.1)时才设 true;
    // 否则任何人都能自带 X-Forwarded-For 伪装来源, 按 IP 的失败封禁(见 authMaxFails)直接失效。
    // 注意"信不信这个头"是**本进程**的决定(见 clientIpOf): 框架的 req.remoteAddr() 永远
    // 只报 TCP 对端, 不替应用改来源地址。
    bool trustProxy = false;

    // 登录失败封禁: 同一 IP 在 5 分钟窗口内**密码错** authMaxFails 次 → 封 authBanSeconds 秒。
    // 只作用于登录接口; 其它接口会话失效直接 401, 不计数(否则刷新页面就把自己封了)。
    int authMaxFails = 5;
    int authBanSeconds = 300;

    // 群聊计费配额: 普通用户(客户)每天可主动 @bot 派活的次数; <=0 = 不限。
    // 管理员不限额; 所有人的派活都会记入 chat_billing(统计照做)。
    int chatMemberDailyQuota = 20;

    // 群聊单轮时长限制(毫秒): chat 任务从开始跑超过该时长仍在进行 → 发一次"超时提示"给 cli,
    // cli 收到后禁工具并注入"总结当前状态/困难/下一步"提示词(不取消任务, 只让 bot 收尾总结)。
    // <=0 = 不限。
    int chatTurnTimeoutMs = 0;

    std::string certFile;       // 服务器证书链(PEM); 空 = <配置文件目录>/certs/server.crt
    std::string keyFile;        // 服务器私钥(PEM);   空 = <配置文件目录>/certs/server.key
};

// 被管理的一个 agent_cli 实例的配置
//
// 只有一种跑法: **源码引用** —— cli 跑在 server 进程内的独立线程上(见 JZInprocCli)。
// 不再 exec 子进程, 所以这里没有 cmd / mode; 配置里若还留着它们, 会被忽略。
struct JZCliServerAgentConfig
{
    std::string name;           // 唯一名(用于 API / 网页标识, 也是 cli 的 agentId 兜底)
    bool enabled = true;        // 是否随 server 启动; 全部 disabled / agents 为空 = 不起任何 cli
    std::vector<std::string> args;   // 启动参数, 如 ["-c","agent1.json"](只用其中的配置文件路径)
    std::string dir;            // 基准目录(空 = server 同目录); args 里的相对路径按它展开
    std::vector<std::string> tools; // 额外工具名(如 server_agents / server_task_query), 由注册表创建
};

// 一台被管理 cli 的运行状态(线程视角; 在线与否看控制面 hub 的在线列表)
enum JZCliAgentState
{
    JZCliAgent_Stopped = 0,
    JZCliAgent_Starting = 1,
    JZCliAgent_Running = 2,
};

// 控制面(hub): cli 出站连进来的 JZNetServer
//   ⚠ 与 http.port(8088, 管理网页/API)是两个端口: 这是二进制协议, 只给 cli 用。
struct JZCliServerHubConfig
{
    std::string bind = "0.0.0.0";
    int port = 8090;
    std::string token;        // JZNet 握手口令; 空 = 不校验(仅限完全可信的网络)
};

// 已上线的一台 agent_cli(控制面连接)的视图
struct JZCliServerOnlineAgent
{
    uint64_t conn = 0;
    std::string agentId;
    std::string name;
    std::string version;
    std::string rootDir;
    std::string project;       // 项目名(cli 上报): 一个 cli 一个 project
    std::string modelName;
    int contextWindow = 0;        // 当前模型上下文窗口(cli 上报)
    std::string modelWindows;     // 各模型窗口 JSON 对象字符串(cli 上报)
    std::string nodes;         // 节点清单 JSON 数组字符串(cli 上报)
    std::string bots;          // bot 清单 JSON 数组字符串(cli 配置里的 bots[])
    bool busy = false;
    int round = 0;
    std::string taskId;
    int64_t lastSeen = 0;
    std::string lastEventType;
    std::string lastEventData;  // JSON(已按包上限裁过)
    bool acceptTasks = true;
};

// JZAgentCliServer 配置: 后台网页 + 被管理的一系列 agent_cli + 控制面
struct JZCliServerConfig
{
    // 日志**目录**(可执行文件相对或绝对); 空 = <exeDir>/data/logs, 文件名固定 Server.log。
    // logRotateDaily=true 时按天切成 Server-yyyyMMdd.log。
    std::string logFile;
    bool logRotateDaily = false;

    // 数据目录(任务库 / 群聊库 / ctx / agents.json 都在它下面); 空 = <exeDir>/data
    // 2026-12-06 之前这些路径是硬编码 applicationDirPath()+"/data", 多实例部署会互相踩。
    std::string dataDir;

    // 体验页根目录(agent 产出的静态 html, 群聊里内嵌快照也读它); 空 = <dataDir>/sites
    std::string sitesDir;

    // 后台网页 / 管理 API
    JZCliServerHttpConfig http;

    // 控制面: 等 agent_cli 出站连进来(替代 v1 的"拉本机子进程")
    JZCliServerHubConfig hub;

    // 管理的一系列 agent_cli(各作为一个子进程拉起并监管)
    std::vector<JZCliServerAgentConfig> agents;

};

// 单个被管理 agent 的运行实例(实现细节, 见 cpp)
struct JZCliServerAgentInstance;

class JZAgentCliServer : public JZObject
{
public:
    explicit JZAgentCliServer(JZObject *parent = nullptr);
    ~JZAgentCliServer() override;

    bool init(const JZCliServerConfig &config, std::string &error);

    // 启动全部: 控制面 + 后台网页/管理 API + 拉起所有 enabled 的 agent。事件循环前调用。
    // 返回 false = 关键端口(控制面 / 管理台)没监听成功, **不要**进事件循环, 直接退出。
    //   只打一条 warning 继续跑的话, 现场看到的是"进程活着但连不上": HTTPS 下浏览器握手失败
    //   与端口没起来的现象完全一样, 只能去翻日志。所以监听失败一律当启动失败。
    bool start(std::string &error);

    // ---- 对外的 agent 管理(网页/API 调用) ----
    bool spawnAgent(const std::string &name);   // 启动(已在跑则忽略)
    bool stopAgent(const std::string &name);    // 优雅停止
    bool restartAgent(const std::string &name); // 重启

    // ---- 给 server_* 工具用 ----
    Json::Value snapshotAgents() const { return onlineAgentsJson(); }
    Json::Value snapshotTasks(const std::string &agentId, const std::string &state, int limit) const
    {
        return tasksJson(agentId, state, limit);
    }
    Json::Value snapshotTask(const std::string &taskId) const;   // 不存在返回 null
    // 供工具调用: 与 POST /api/tasks 同一套逻辑, 但不等回包(waiter=nullptr)
    int submitTaskForTool(const Json::Value &body, Json::Value &ack, std::string &error);

    // 路由处理器(供本类内 handler 子类调用, 需 public)
    void onApiStatus(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAgents(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAgentLogs(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAgentAction(JZHttpServerClient *client, const JZHttpRequest &req,
                          const std::string &action);  // start / stop / restart
    // 控制面: 提交/取消任务(body = POST /task 的字段 + agentId)
    void onApiTasks(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiTaskCancel(JZHttpServerClient *client, const JZHttpRequest &req);
    // 删除历史任务记录(只允许已结束的; 在跑的必须先取消)
    void onApiTaskDelete(JZHttpServerClient *client, const JZHttpRequest &req);
    // 任务记录(server 侧历史, 落盘 SQLite tasks.db)
    void onApiTaskList(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiTaskDetail(JZHttpServerClient *client, const JZHttpRequest &req);
    // 事件分页: ?id=&before=<offset> 往前翻(加载更多); ?id=&after=<seq> 往后增量。
    void onApiTaskEvents(JZHttpServerClient *client, const JZHttpRequest &req);
    // A2A: 订阅一个 Task 的状态/产物事件(SSE, 终态自动关流)
    // ⚠ 网页已改用下面的常连, 这个接口只为兼容外部调用方保留
    void onApiTaskSubscribe(JZHttpServerClient *client, const JZHttpRequest &req);
    // 网页常连(下行): /api/events 一条推全部(任务事件 + agent 快照 + 删除通知)
    void onApiEvents(JZHttpServerClient *client, const JZHttpRequest &req);
    // A2A: AgentCard(能力自述), 供管理台回答"这台 agent 能干什么"
    void onApiAgentCard(JZHttpServerClient *client, const JZHttpRequest &req);
    // 单个 agent 的详情(在线 / 离线但有记录 / 内置 agent / 本地子进程)
    void onApiAgentDetail(JZHttpServerClient *client, const JZHttpRequest &req);
    // 目录浏览(网页上切换工作目录): 列 server 本机目录
    void onApiFs(JZHttpServerClient *client, const JZHttpRequest &req);
    // 文件内容(原始字节, 不解码): 前端自己 TextDecoder 判 UTF-8 / GB18030
    void onApiFsRaw(JZHttpServerClient *client, const JZHttpRequest &req);
    // 在工作区内新建目录/空文件(文件树的写入口, 边界 = root 之内)
    void onApiFsCreate(JZHttpServerClient *client, const JZHttpRequest &req);
    // 重命名(只改名, 不移动目录)
    void onApiFsRename(JZHttpServerClient *client, const JZHttpRequest &req);
    // 删除(目录递归)
    void onApiFsDelete(JZHttpServerClient *client, const JZHttpRequest &req);
    // 主机视图: 每个 agent + 它用过的目录(从任务记录聚合, 很轻)
    void onApiProjects(JZHttpServerClient *client, const JZHttpRequest &req);
    // 从"曾经连过"的列表里删掉一台(默认保留它的任务记录, withTasks=1 连记录一起删)
    void onApiAgentForget(JZHttpServerClient *client, const JZHttpRequest &req);
    // 页面: server_web/<name>, 找不到回 404; 桌面/手机按 UA 由 servePage 选文件
    void servePage(JZHttpServerClient *client, const JZHttpRequest &req, const std::string &name);
    void onDashboard(JZHttpServerClient *client, const JZHttpRequest &req);

    // -----------------------------------------------------------------------
    // 账号 / 群聊 / 协作空间(2026-12-06)
    //   鉴权模型: 用户名 + 密码登录; 随机会话 token 只是缓存(cookie / Bearer)。
    //   普通用户只进群聊; 管理员额外能进管理台(/manage 与现有 agent/task API)。
    // -----------------------------------------------------------------------
    struct JZChatSession
    {
        std::string userId;
        std::string name;
        std::string role;        // admin / member
        bool valid = false;
        bool isAdmin() const { return valid && role == "admin"; }
    };

    // ---- 登录 ----
    void onApiAuthLogin(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAuthLogout(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAuthMe(JZHttpServerClient *client, const JZHttpRequest &req);
    // 用邀请码注册: 管理员生成链接, 用户自己填名字 + 密码建号并直接登录
    void onApiAuthRegister(JZHttpServerClient *client, const JZHttpRequest &req);

    // ---- 后台(仅 admin) ----
    void onApiAdminUsers(JZHttpServerClient *client, const JZHttpRequest &req);      // GET 列表
    // 注册邀请: GET 列表 / POST 生成一条新链接
    void onApiAdminInvites(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAdminUserUpdate(JZHttpServerClient *client, const JZHttpRequest &req); // 改角色/禁用/重置密码
    void onApiAdminSpaces(JZHttpServerClient *client, const JZHttpRequest &req);     // GET 列表 / POST 新建
    void onApiAdminSpaceDetail(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAdminSpaceMembers(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAdminBots(JZHttpServerClient *client, const JZHttpRequest &req);       // 在线 cli 上报的 bot 清单
    void onApiAdminBilling(JZHttpServerClient *client, const JZHttpRequest &req);    // 群聊计费统计
    void onApiAdminChatContext(JZHttpServerClient *client, const JZHttpRequest &req);// 群聊上下文(查看/重置/压缩)

    // ---- 群聊(登录用户) ----
    void onApiChannels(JZHttpServerClient *client, const JZHttpRequest &req);        // GET 列表 / POST 新建
    void onApiMessages(JZHttpServerClient *client, const JZHttpRequest &req);        // GET 拉取 / POST 发送
    void onApiMessageDelete(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiSpaceMembersView(JZHttpServerClient *client, const JZHttpRequest &req); // 右侧成员列表

    // ---- 体验页(同源, 强制 CSP sandbox) ----
    void onSiteFile(JZHttpServerClient *client, const JZHttpRequest &req);

private:
    // 从 cookie / X-JZ-Token / Authorization: Bearer 取会话 token(缓存, 不是密码)
    std::string sessionTokenOf(const JZHttpRequest &req) const;
    // 登录守卫: 取会话 / 校验; 返回 false 表示已经回过包。
    JZChatSession sessionOf(const JZHttpRequest &req) const;
    // /api/* 的鉴权总闸(挂在 setAuthFilter 上): 白名单放行, 其余按登录/角色判定
    bool httpAuthGuard(JZHttpServerClient *client, const JZHttpRequest &req);
    bool adminGuard(JZHttpServerClient *client, const JZHttpRequest &req);
    // 登录失败计数(只给 /api/auth/login 用)
    bool loginBanned(JZHttpServerClient *client, const JZHttpRequest &req, int &retryAfterSec);
    void noteLoginFail(const std::string &ip);
    void noteLoginOk(const std::string &ip);

    std::string dataDir() const;
    std::string sitesDir() const;

    // ---- 群聊内部 ----
    void chatDispatchMentions(const JZChatMessage &msg, const Json::Value &mentions,
                              const JZChatSession &who, const std::string &channelId,
                              const std::string &spaceId);
    // task 事件回流(只收 reply / 终态; 工具与思考只更新 typing)
    void chatOnTaskEvent(const std::string &taskId, const std::string &type,
                         const Json::Value &data);
    // 任务收尾: 把累积的 reply 落成一条 bot 消息并清掉 typing
    void chatFinishRun(const std::string &taskId);
    // 控制台对群聊任务接着说: 把管理员这轮输入同步成一条群消息(回复由 chatFinishRun 回发)
    void chatMirrorConsoleTurn(const std::string &channelId, const std::string &senderId,
                               const std::string &text, const Json::Value &images);
    // 群聊来源任务的「接着说」提示词: 补"群聊背景 + 说话人身份"(与群里 @bot 一致); 非群聊任务返回空
    std::string chatContextualPrompt(const std::string &taskId, const Json::Value &body);
    void chatBroadcast(const std::string &spaceId, const std::string &event, const Json::Value &v);
    void chatTyping(const std::string &spaceId, const std::string &channelId,
                    const std::string &botKey, const std::string &botName, bool on);
    std::string chatSpaceOfChannel(const std::string &channelId) const;
    bool chatCanSeeChannel(const JZChatSession &s, const std::string &channelId,
                           std::string &spaceId) const;
    // 群聊上下文代(epoch): ctxId = chat-<channel>-<agent>-<bot>-e<N>。
    // 同一代内所有 @bot 复用同一 ctxId(连续会话); 重置=递增新代, 旧代文件不动、可回溯。
    std::string chatContextIdFor(const std::string &channelId, const std::string &agentId,
                                 const std::string &botId);
    std::string chatResetContextEpoch(const std::string &channelId, const std::string &botKey);
    void chatInvalidateMembers(const std::string &spaceId);
    void chatLoadMembers(const std::string &spaceId);
    // bot 清单: agentId -> JSON 数组字符串(hello 上报, 离线保留最后一份)
    std::string botsOfAgent(const std::string &agentId) const;
    bool findBot(const std::string &botKey, Json::Value &bot, std::string &agentId,
                 std::string &botId) const;
    Json::Value allBotsJson() const;
    void saveBotCache();
    void loadBotCache();


    bool startHttp(std::string &error);
    bool startHub(std::string &error);   // 起控制面(JZNetServer)
    // 这个 agentId 是否还值得打开(在线/内置/离线档案/本地子进程) —— 首页按 cookie 跳转前校验
    bool agentKnown(const std::string &id) const;
    void onHubPacket(uint64_t conn, JZNetPackPtr pack);
    void onHubDisconnected(uint64_t conn);
    void dropAgent(uint64_t conn, const std::string &reason);   // 断开/心跳超时共用
    void reapDeadAgents();                                      // 心跳回收(20s)
    // 任务"无响应"巡检(同一个 5s 定时器驱动): 距最后一条事件超过 timeoutMs 就判失败并取消。
    void reapStuckTasks();
    JZTimer *m_reapTimer = nullptr;
    void failPendingTasksOf(const std::string &agentId, const std::string &error);
    Json::Value onlineAgentsJson() const;
    std::string resolveProgram(const JZCliServerAgentConfig &cfg) const;
    void appendLog(JZCliServerAgentInstance *inst, const std::string &chunk);
    // 管理台网页的落盘目录(<exeDir>/server_web); 页面 CSS/JS 也从这里读
    std::string dashboardDir() const;

    JZCliServerConfig m_config;
    JZHttpServer *m_http = nullptr;

    // init() 时读入的 PEM 内容(证书文件读不到就直接启动失败, 不静默降级成明文 HTTP)
    std::string m_httpCertPem;
    std::string m_httpKeyPem;
    std::map<std::string, JZCliServerAgentInstance*> m_agents;  // name -> 实例
    int64_t m_startTime = 0;

    // ---- /api/* 鉴权: 失败计数与临时封禁(按客户端 IP) ----
    // 计数窗口 5 分钟; 命中阈值后封 authBanSeconds 秒。只影响 /api/*, 静态页照常能打开
    // (否则被封的人连"我在被哪台服务拒绝"都看不到)。
    struct AuthFailRecord
    {
        int fails = 0;
        int64_t windowStart = 0;   // JZPlatform::getTickCountMs()
        int64_t banUntil = 0;      // > now 表示封禁中
    };
    std::map<std::string, AuthFailRecord> m_authFails;
    JZMutex m_authMutex;
    void pruneAuthFails();         // 由 5s 巡检调用, 防 map 无限长

    // ---- 控制面 ----
    struct PendingTask
    {
        std::string taskId;
        std::string agentId;
        JZHttpServerClient *client = nullptr;   // 提交方的连接(断开后不再回包)
        // 无响应判定: **距最后一条事件**超过 timeoutMs 才算超时(每来一条事件就刷新时间),
        // 不是从提交起的墙钟 —— 慢但一直在干事(推 reply / tool_result)的任务不该被杀。
        // 时间用 JZPlatform::getTickCountMs() 算, 由 5s 巡检(reapStuckTasks)判, 不给每个任务
        // 单独开 JZTimer(流式事件每秒几十条, stop/start 太浪费, 还撞"已启动不能重入")。
        int64_t startMs = 0;       // 墙上钟(展示用)
        int64_t lastEventMs = 0;   // tick 计数(比较用)
        int timeoutMs = 0;
        std::string acceptEncoding;   // 异步回包按提交方的 Accept-Encoding 压缩
    };

    // ---- 网页长连接(下行): 每个页面**一条**, 从打开到关闭都不主动断 ----
    //   以前是"每条任务开一条 SSE, 终态由服务端关流" —— 每跑完一个任务浏览器就要
    //   重连一次, 看着就是"连接中断"。现在一条常连推所有东西: 任务事件(帧里带 taskId)、
    //   agent 快照(event: agents)、删除通知(event: deleted)。事件名已经能区分类型,
    //   拆成两条连接只是多占一个同域连接 + 多一份保活/回收逻辑, 没有收益。
    //   上行(提交/取消/删除)仍是普通 POST —— SSE 单向。
    struct PageStream
    {
        JZHttpServerClient *client = nullptr;
        std::string userId;
        std::string role;
    };
    std::vector<PageStream> m_pageStreams;    // GET /api/events
    void openPageStream(JZHttpServerClient *client, const JZHttpRequest &req);
    void removePageStream(JZHttpServerClient *client);
    void broadcastPageEvent(const std::string &name, const Json::Value &v);
    void broadcastAgentEvent();

    // ---- 账号 / 群聊(chat.db) ----
    JZAgentChatStore *m_chat = nullptr;
    // 在跑的 bot 回帖: taskId -> 上下文(只用于把 reply 落到哪条消息/哪个频道)
    struct ChatRun
    {
        std::string taskId, channelId, spaceId, botKey, agentId, botName, text;
        long long startedAt = 0;
        long long lastTypingMs = 0;
        bool failed = false;
        std::string contextFailed;   // 上下文压缩失败原因(非空 = 需要管理员干预)
    };
    std::map<std::string, ChatRun> m_chatRuns;
    // 群聊 bot 健康状态: key = channelId+\x1f+botKey; 压缩失败后 bot 无法服务, 需管理员干预。
    struct ChatBotHealth
    {
        bool failed = false;
        std::string reason;
        std::string taskId;   // 失败那轮的任务(干预后重发/追溯)
    };
    std::map<std::string, ChatBotHealth> m_chatBotHealth;
    // cli 回传的插队未命中: taskId -> 待补的文本(任务终态后 recordContinue 补上, 不丢弃)
    std::map<std::string, std::vector<std::string> > m_missInputs;
    void onHubTaskInputMiss(const std::string &taskId, const std::string &text);
    void flushTaskMissInputs(const std::string &taskId, const std::string &onlyText = std::string());
    // 已发过单轮超时提示的任务(同一任务只提示一次)
    std::set<std::string> m_turnTimeoutNotified;
    // 群聊上下文当前代: key = channelId+\x1f+agentId+\x1f+botId, value = 当前 ctxId(带 -e<N>)
    std::map<std::string, std::string> m_chatCtxCurrent;
    // 群聊派活游标: key 同 m_chatCtxCurrent, value = 上次 @ 时已随提交带给 cli 的群消息 seq。
    // 派活只补该 seq 之后的群聊消息(之前的都在 bot 自己的 ctx 链里, 含压缩摘要); server 不改 ctx。
    std::map<std::string, long long> m_chatLastDispatchSeq;
    long long chatLastDispatchSeq(const std::string &seqKey) const;
    // 群聊同 bot 复用 taskId: key = channelId+\x1f+botKey, value = 该链当前任务 taskId。
    // 在跑→插队(addPendingRequest), 空闲→接着说(recordContinue), 无→新建。不同 bot 不同 key。
    std::map<std::string, std::string> m_chatTaskIdCurrent;
    std::string chatTaskIdFor(const std::string &channelId, const std::string &botKey);
    // cli 上报的 bot 清单: agentId -> bots JSON 数组字符串
    std::map<std::string, std::string> m_botCache;
    std::string m_botCacheFile;
    // 空间 -> 用户 id 列表(广播时按它过滤; 成员变更时失效)
    std::map<std::string, std::vector<std::string> > m_spaceUsers;

    // ---- 远端文件操作(文件树 / 目录选择器) ----
    // 目标 agent 跑在本进程时直接读盘; 跑在别的机器上时经控制面把 op 转给 cli,
    // 等它回包再回 HTTP(所以是异步的: 挂起 client, 回包时再写响应)。
    struct PendingFs
    {
        std::string agentId;
        JZHttpServerClient *client = nullptr;
        std::string kind;              // "json" = 结构化结果; "raw" = 文件原始字节
        int64_t deadline = 0;          // tick 计数, 超时回 504
        std::string acceptEncoding;    // 异步回包按提交方的 Accept-Encoding 压缩
    };
    std::map<std::string, PendingFs> m_pendingFs;   // reqId -> 等待中的 HTTP 请求
    int m_fsSeq = 0;
    bool fsForward(const std::string &agentId, const std::string &op, const Json::Value &body,
                   JZHttpServerClient *client, const std::string &kind, std::string &error,
                   const std::string &acceptEncoding = std::string());
    // 决定这次文件操作在哪台机器上执行:
    //   0 = 本机(内置 agent / 没指定 agentId) —— 调用方继续本地执行
    //   1 = 已转给远端 cli, 等 fsRes 回包(调用方直接 return)
    //   2 = 已经回过错误(agent 不在线 / cli 太旧), 调用方直接 return
    int fsRoute(JZHttpServerClient *client, const JZHttpRequest &req, const std::string &agentId,
                const std::string &op, const Json::Value &body, const std::string &kind);
    void onHubFsRes(const class JZHubPackFsRes &res);
    void reapStuckFs();

    JZNetServer *m_hub = nullptr;
    // 控制面发包统一入口: 预检单包上限, 超限按现有机制断开该连接。
    bool sendPack(uint64_t conn, const class JZNetPack *pack);
    std::map<uint64_t, JZCliServerOnlineAgent> m_onlineByConn;
    std::map<std::string, uint64_t> m_connByAgent;        // agentId -> conn
    std::map<std::string, PendingTask> m_pendingTasks;    // taskId -> 在跑任务(client 可空, 均有超时)
    int m_taskSeq = 0;

    // 任务下发核心: HTTP 与 server_* 工具共用。
    //   waiter 非空 = 同步模式(调用方不要自己回包, 回包在 taskEnd/done 时发出)
    //   返回 http 状态码; 202 = 已接受(异步), >=400 = 失败(ack 里有 error)
    //   origin: "user" = 人主动下发(HTTP/管理台), "agent" = 内置 agent 的工具内部派活。
    //          管理台的任务日志只列 user, 内部调用只作为父任务的一步出现。
    int submitTask(const Json::Value &body, JZHttpServerClient *waiter,
                   Json::Value &ack, std::string &error,
                   const std::string &origin = std::string("user"),
                   const std::string &parentTaskId = std::string(),
                   const std::string &acceptEncoding = std::string());

    // ---- 任务记录 ----
    // 归属(见 docs/agent-hub-design.md §10): **server 是任务历史的主人**, cli 只知道
    // "当前这一条"加上它自己内存里的 recent(重启即丢)。历史不在 server 落盘的话,
    // cli 一重启, 提交方就再也查不到自己交过什么。
    // 记录结构和持久化都放在 JZAgentTaskStore 里, 这里只保留类型别名。
    using TaskRecord = JZAgentTaskRecord;
    std::map<std::string, TaskRecord> m_tasks;      // taskId -> 记录
    std::vector<std::string> m_taskOrder;           // 插入顺序(裁剪最老的)
    JZAgentTaskStore m_taskStore;                   // 摘要常驻, 详情按需解析

    // GET /api/tasks/subscribe?id= 的订阅者: taskId -> 若干 SSE 连接
    std::map<std::string, std::vector<JZHttpServerClient*> > m_taskStreams;
    // ?slim=1 的网页订阅者: 首帧/终态帧发瘦信号, 不发完整 Task 快照
    std::set<JZHttpServerClient*> m_slimStreams;
    JZTimer *m_streamTimer = nullptr;
    void removeTaskStream(JZHttpServerClient *client);
    void dropTaskStreams(const std::string &taskId);   // 记录已删: 推 deleted 后关流
    void broadcastTaskEvent(const std::string &taskId, const std::string &event,
                            const std::string &payload, int seq = 0);
    Json::Value agentCardJson(const std::string &agentId) const;

    void loadTaskStore();                           // 打开 SQLite 任务库, 只载入摘要
    bool openTaskStoreDb();
    void ensureTaskDetail(TaskRecord &r) const;     // 从 payloadJson 解析全量 events/artifacts/history
    // 从会话上下文(ctx 存档)重建这条任务的聊天记录:
    //   聊天记录 = 上下文历史(user/assistant/tool) + 任务生命周期(submitted/task_start/task_end)。
    // 运行中的事件只在内存里(SSE/网页实时), 不再落盘; 重启后靠这里恢复。
    Json::Value eventsFromContext(const TaskRecord &r) const;
    // 这条任务的会话历史最后一条消息(role + error 分类)。
    // 终态按它定: role=error && error=="cancel" 是取消, 其余 error 是失败。
    struct LastMessage
    {
        std::string role;
        std::string error;
    };
    LastMessage lastHistory(const TaskRecord &r) const;
    void upsertTaskRecord(TaskRecord &r);
    void pruneTaskStore();                          // 删除已被裁掉/删掉的任务行
    void saveTaskRecord(TaskRecord &r);             // upsert 一行到 SQLite
    void rewriteTaskStore();                        // 删除记录后同步 SQLite
    void recordCreate(const std::string &taskId, const std::string &agentId, const Json::Value &body,
                      const std::string &origin = std::string("user"),
                      const std::string &parentTaskId = std::string());
    // 「接着说」: 请求带 taskId 时复用同一条记录, 追加一轮(user 消息 + user_msg 事件)
    void recordContinue(const std::string &taskId, const Json::Value &body);
    void recordEnd(const std::string &taskId, const Json::Value &result);
    void recordFail(const std::string &taskId, const std::string &state, const std::string &error);
    void recordEvent(const std::string &taskId, const std::string &type, const std::string &data);
    // 事件身份在 data 里: 消息类(id 由 ctx 归档时才有) / tool 类(data["id"] 就是 ToolCall.id)。
    void appendTaskEvent(TaskRecord *r, const std::string &type, const Json::Value &data);
    // 把正在累积的 reply/thinking 段落写成一条事件(类型切换/超长/收尾时调用)
    void flushOpenSegment(TaskRecord *r);
    void finishTaskStreams(const std::string &taskId);
    TaskRecord *findTask(const std::string &taskId);
    // evLimit > 0: 只给最后一页(起点对齐 user_msg); <= 0: 全量(落盘/内部用)
    // 1000 而不是 200: 200 条事件在长任务里三四十个块就到了, "加载更多"动不动就冒出来,
    // 用户以为是没显示全。绝大多数任务 1000 条一次到底; 真超了还有 /api/tasks/events 往前翻。
    Json::Value taskJson(const TaskRecord &r, int evLimit = 1000) const;
    // 本次提交的 token: task_end.usage + 最后一条 user_msg 之后的 context_compress。
    // 事件可能被分页截断，所以由 server 在收尾/载入时算好，不依赖网页是否拿到了那条 user_msg。
    Json::Value taskUsageTurn(const TaskRecord &r) const;
    // ---- 会话上下文存档: 一个 contextId 一个文件, 只留最新一份 ----
    // 为什么不塞进任务记录: 同一会话链第 N 条再把前 N 轮存一遍 → 任务库 payload 涨成 O(n²);
    // 而且续聊只需要"这条会话当前的状态", 不需要任意回溯某条历史任务。
    std::string m_ctxDir;                    // <exeDir>/data/ctx
    std::map<std::string, Json::Value> m_contextCache;
    std::string contextFile(const std::string &contextId) const;
    void saveContextFile(const std::string &contextId, const Json::Value &ctx);
    Json::Value loadContextFile(const std::string &contextId) const;   // 没有 → null
    // cli/内置 agent 推来的单条 LLMHistory: 按任务所属会话 append, Summary=reset+append。
    void applyContextMessage(const std::string &taskId, const Json::Value &msg);
    void dropContextIfUnused(const std::string &contextId);            // 这条会话的任务全删了才清文件
    // origin 留空 = 不过滤; "user" = 只要人下发的
    Json::Value tasksJson(const std::string &agentId, const std::string &state, int limit,
                          const std::string &contextId = std::string(),
                          const std::string &origin = std::string()) const;

    // ---- 曾经连过的 agent(离线也留着, 列表要能回答"这台以前是什么") ----
    // 只有 server 记得住: cli 离线后没有任何地方能报出自己的信息, 而管理台恰恰在
    // "它已经掉线了"的时候最需要知道它原本是哪台、最后一次什么时候在。
    struct KnownAgent
    {
        std::string agentId, name, version, rootDir, project, modelName;
        long long firstSeen = 0, lastSeen = 0;
        int connects = 0;
    };
    std::map<std::string, KnownAgent> m_known;
    std::string m_agentFile;                 // <exeDir>/data/agents.json
    void loadAgentStore();
    void saveAgentStore();
    void upsertKnown(const KnownAgent &info);
    Json::Value knownAgentsJson() const;     // 含离线 + 内置 agent
};

#endif // !JZ_AGENT_CLI_SERVER_H_
