// JZServerContext —— server 各子模块共享的**状态与上下文**
//
// 为什么要有它:
//   JZAgentHttpServer 原先把 90 多个方法、20 多个成员容器全装在一个 class 里,
//   于是"群聊要读 SSE 连接表""任务收尾要读号池""文件操作要读注册表"全变成同一个对象的
//   成员访问 —— 拆文件时谁碰谁的状态说不清。现在把这些**共享状态**集中到本结构,
//   子模块(init/start 时)拿到它的指针, 各自只读自己那几项:
//     · 谁依赖什么一眼可见(构造时显式赋值, 没有隐藏依赖);
//     · 子模块之间不互相持有, 也就不需要 friend / 转发回调;
//     · 门面(JZAgentHttpServer)只剩路由 + 转发, 不再拥有业务状态。
//
// ⚠ 这里放的是"跨模块共享"的东西; 只被一个模块用到的状态留在那个模块里
//   (如 ChatService 的 m_chatRuns、FsService 的 m_pendingFs、AgentService 的 m_agents)。
// ⚠ 线程: 全部子模块都跑在 server 主线程上(事件循环所在), 所以这里的容器不需要加锁;
//   唯一的例外是 inproc cli 的日志缓冲(JZCliServerAgentInstance::mutex), 那是读线程写。
#ifndef JZ_SERVER_CONTEXT_H_
#define JZ_SERVER_CONTEXT_H_

#include <deque>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "JZAccountPool.h"       // 号池: 按模型借号(端点/token/能力随任务下发)
#include "JZAgentChatStore.h"    // 账号/协作空间/群聊: SQLite(chat.db)
#include "JZAgentCliTask.h"      // JZCliConfig: 内置 agent 与 cli 共用配置
#include "JZJson.h"
#include "JZObject.h"            // JZObject / JZSignal(子模块是 JZObject 子类)

class JZAgentCliServer;
class JZHttpServer;
class JZHttpServerClient;
class JZHttpRequest;
class JZThreadPool;
class JZSiteRuntime;
class JZTimer;
struct JZChildSpec;      // 子任务规格(定义在 JZTaskService.h); 见 ChildSubmitter

// ---------------------------------------------------------------------------
// 配置结构(与拆分前完全一致, 只是搬到这里): main.cpp / desktop 按这些结构填 server.json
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

    // 对外基址 "scheme://host[:port]"(如 https://agent.example.com), 空 = 按每次请求的 Host 现拼。
    // 用途: 没有 HTTP 请求上下文的地方(群信息 group_info 由 hub 触发)也要给出**绝对**下载链接,
    // 反代改写了 Host / 端口映射不一致时也需要一个可信的固定值。
    std::string publicBase;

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

    // bot 上下文的"新鲜度"窗口(小时): 距该群 × 该 bot 的**上一条群消息**超过这么久了,
    // 下一次 @bot 就起一代**全新**上下文(旧代文件保留, 不折叠成摘要), 更早的对话由 bot
    // 用 chat_history 工具按需去查。
    //   为什么按"群消息时间"而不是"上一轮回复时间": 群里隔了一段时间才有人再说话, 那段对话
    //   多半已经换了话题; 而同一轮里的连续对话本来就该连着(不受这个窗口影响)。
    //   1 小时 = 只把"刚聊完的这一阵"当短期记忆; 再往前的一律交给 chat_history 现查。
    //   <=0 = 不按时间换上下文(旧行为: 一直累到压缩/管理员手动重置)。
    int chatContextFreshHours = 1;

    // 单聊文件留存天数: dm 空间目录最后一次改动超过这么多天就整目录删掉(见 reapDmFiles)。
    //   为什么单聊要过期、群聊不过期: 群空间是"群资产"(bot 产物要长期可下载), dm 里是
    //   两个人之间的临时文件, 而且 dm 会话只增不减(任意两人一聊就建一个), 不清会无限膨胀。
    //   <=0 = 永不清理。
    int chatDmFileTtlDays = 30;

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
//   token 是**单一**的握手口令(所有 cli 的 server.hubToken 与它一致): 只派生 ChaCha20 密钥,
//   空 = 明文传输。它是谁上线由应用层 hello 定: 每台 cli 自己的 token 在 data/agents.json
//   的注册表里(管理台「CLI」页注册/重置/停用), hello 时按 agentId 核对。
struct JZCliServerHubConfig
{
    std::string bind = "0.0.0.0";
    int port = 8090;
    std::string token;
};

// 页面级 server-side JS(体验页的动态后端; 实现见 JZSiteRuntime.h)
//   页面目录里有 dist/server.js 或 server.js 时, /site-app/<botUserId>/<页面>/ 会执行它。
struct JZCliServerSiteConfig
{
    bool enabled = true;         // 关了就只走 /site/ 静态
    int maxApps = 8;             // 同时存活的引擎数(一个 app 一条线程)
    int requestTimeoutMs = 2000; // 单请求执行上限; 到点抢占式中断
    int idleSeconds = 120;       // 无人访问多少秒后释放
    std::string tscPath;         // 首次访问时编译 server.ts 用的 tsc; 空 = <exeDir>/ts_compiler/tsc/(windows tsc.exe / linux tsc)
};

// JZAgentHttpServer 配置: 后台网页 + 被管理的一系列 agent_cli + 控制面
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

    // 模型清单: **唯一真源**(cli 配置文件里不再有 llm), hello 之后经 llmConfig 包下发。
    //   models[] = 端点 + token + 上下文窗口; selected = 默认模型名(空 = 第一项);
    //   thinking / body 是请求参数(auto / JSON 对象文本)。
    //   ⚠ 配了 poolAccounts 时, 这份清单只用于"告诉 cli 有哪些模型名",
    //     真正每次任务用的端点/token 由号池借号后随任务下发。
    jz_hub::LlmConfig llm;

    // 搜索源配置: **唯一真源**(cli 配置文件里不再有 searchUrl), hello 之后经
    //   searchConfig 包下发。sources[] 按源组织(端点 + Basic Auth 鉴权), selected = 当前源名。
    jz_hub::SearchConfig search;

    // 号池(config.json 的 pool 段): accounts 非空 = 启用。
    //   每条 = 一个 API 账号(端点/token) + 它支持的模型及能力(上下文/思考/图片) + 额度。
    //   bot 与 cli 都只写模型名, 端点/token/能力全从这里来。
    std::vector<JZPoolAccount> poolAccounts;
    std::string poolDefaultModel;    // 空 = 第一个号的第一个模型
    int poolMaxInflight = 4;         // 单号允许的并行任务数(超出算"并发溢出", 不改会话粘性)

    // 页面级 server-side JS
    JZCliServerSiteConfig site;
};

// ---------------------------------------------------------------------------
// 跨模块共享的小结构
// ---------------------------------------------------------------------------

// 公共空间的保留 channelId("public" => <dataDir>/spaces/public): 不绑群, 任何登录用户
// 都能读写, 给 bot 的 file_sync 做文件中转。⚠ cli 侧同名字符串见 JZAgentCliTask.cpp
// 的 kCliPublicSpace, 改要一起改。
extern const char *kChatPublicSpaceId;

// API 耗时统计(按去掉 query 的路径聚合): 框架 hook 每次请求回到一次, 只存计数/总量/峰值。
// steps 记录各分步(如 handler / serialize / wait_cli)的累计与峰值, 用来定位耗时到底花在哪一步。
struct JZApiStepStat
{
    long long count = 0;
    long long totalMs = 0;
    long long maxMs = 0;
};
struct JZApiTimingStat
{
    long long count = 0;
    long long totalMs = 0;
    long long maxMs = 0;
    long long lastMs = 0;
    std::string lastSteps;                     // 最近一次请求的分步摘要
    std::map<std::string, JZApiStepStat> steps; // step 名 -> 累计/次数/峰值
};

// 单次请求明细(保留最近 N 条, 供排障/耗时分析)
struct JZApiRequestDetail
{
    int64_t at = 0;                            // 请求结束时刻(ms epoch)
    std::string api;                           // 去掉 query 的路径
    long long totalMs = 0;
    std::vector<std::pair<std::string, long long>> steps;  // 分步名 -> 耗时 ms
};

// 一个登录会话的视图(鉴权结果): userId/name/role 来自 users 表, token 只是缓存。
struct JZChatSession
{
    std::string userId;
    std::string name;
    std::string role;        // admin / member
    bool valid = false;
    bool isSuperAdmin() const { return valid && role == "superadmin"; }
    bool isAdmin() const { return valid && (role == "admin" || role == "superadmin"); }
};

// 单个被管理 agent 的运行实例(AgentService 拥有, 这里只为让别处能读日志/状态)
struct JZCliServerAgentInstance
{
    JZCliServerAgentConfig cfg;
    class JZInprocCli *inproc = nullptr;                 // 源码引用: 一台 cli = 一个线程
    JZCliAgentState state = JZCliAgent_Stopped;
    int64_t startTime = 0;
    int64_t stopTime = 0;

    mutable JZMutex mutex;          // 保护 logs / state(线程写, HTTP 线程读)
    std::deque<std::string> logs;   // 启停阶段的少量记录(运行日志走 JZLog 的 Agent.log)
    size_t logMax = 200;
};

// 任务挂起回包表(http 域): 同步提交方的 waiter, 终态/掉线时回包。
struct JZTaskWaiter
{
    std::string taskId;
    std::string agentId;
    JZHttpServerClient *client = nullptr;   // 提交方的连接(断开后不再回包)
    std::string acceptEncoding;   // 异步回包按提交方的 Accept-Encoding 压缩
};

// 网页长连接(下行): 每个页面**一条**, 从打开到关闭都不主动断。
//   以前是"每条任务开一条 SSE, 终态由服务端关流" —— 每跑完一个任务浏览器就要重连一次。
//   现在一条常连推所有东西: 任务事件(帧里带 taskId)、agent 快照(event: agents)、删除通知。
struct JZPageStream
{
    JZHttpServerClient *client = nullptr;
    std::string userId;
    std::string role;
    std::string tokenHash;      // 建立这条流用的会话(sha256); 单会话下用于把被顶掉的页面踢掉
};

// 曾经连过的 agent(离线也留着, 列表要能回答"这台以前是什么")。注册表 agents.json 的一条。
struct JZKnownAgent
{
    int64_t id = 0;              // endpoints 表分配的全局路由 id
    std::string agentId, name, version, rootDir, project, modelName;
    // 这台 cli 配的模型集合(名字 -> 上下文窗口), hello 时抄一份: 离线时控制台的
    // "切换模型"下拉也要能看到全部模型, 否则只剩默认那一个。
    std::map<std::string, int32_t> modelWindows;
    long long firstSeen = 0, lastSeen = 0;
    int connects = 0;
    // 远端节点清单(link 模式 agent_node): 定义真源就在这里(后台「CLI」页维护),
    // cli 配置文件里没有 nodes[] —— hello 之后/改动时经 nodeConfig 包下发。
    std::vector<jz_hub::CliNode> nodes;

    // 这台 cli 自己的 token: 控制面在应用层 hello 里与它核对, 所以必须**可逆**存(明文落盘,
    // 文件权限 600); API 从不回 token, 明文只在注册/重置那一次的响应里出现。
    std::string token;
    bool enabled = true;         // 停用 = 保留注册但拒绝接入
};

// 子任务的创建回调(见 JZAgentCliServer::setChildSubmitter): cli 域收到
// HubPack_verifyTaskReq 时要建一条子任务, 但"怎么建"(组 body / 借号 / 落记录)
// 在 http 域的 TaskService 里 —— 与其它 provider 同一做法: cli 域只存回调。
typedef std::function<int(const JZChildSpec &, const Json::Value &, Json::Value &, std::string &)>
        JZChildSubmitter;

// ---------------------------------------------------------------------------
// JZServerContext —— 子模块共享的状态包
//   由 JZAgentHttpServer::init/start 填好并交给各子模块; 子模块之间不互相持有。
// ---------------------------------------------------------------------------
struct JZServerContext
{
    // ---- 配置与目录 ----
    JZCliServerConfig config;
    std::string dataDir() const;         // <exeDir>/data(或配置指定的绝对路径)
    std::string sitesDir() const;        // 体验页根目录
    std::string dashboardDir() const;    // 管理台网页落盘目录(<exeDir>/server_web)
    int64_t startTime = 0;               // server 起来的时间(/api/status 的 uptimeMs)

    // ---- 核心对象(所有权在门面 JZAgentHttpServer) ----
    JZAgentCliServer *cliLink = nullptr;     // 与远端 cli 通信(cli 域业务)
    JZAgentChatStore *chat = nullptr;        // 账号 / 协作空间 / 群聊(chat.db)
    JZHttpServer *http = nullptr;            // 后台网页 / 管理 API
    JZSiteRuntime *siteRuntime = nullptr;    // 页面级 server-side JS(懒创建, 仅 site.enabled)
    JZThreadPool *threadPool = nullptr;      // 工作线程池(纯 CPU 序列化/压缩)

    // ---- 号池 ----
    // poolAccounts 为空时保持空池 = 不启用, 任务走 llm 清单的老路径。
    JZAccountPool pool;
    jz_hub::LlmConfig llm;                  // init 时从 config.llm 取; 下发给 cli(唯一模型真源)
    jz_hub::SearchConfig search;            // init 时从 config.search 取; 下发给 cli(唯一搜索源真源)

    // ---- 网页常连(下行) ----
    std::vector<JZPageStream> pageStreams;  // GET /api/events

    // ---- 任务同步回包表 ----
    std::map<std::string, JZTaskWaiter> taskWaiters;   // taskId -> 同步提交方

    // ---- API 耗时统计 ----
    // key = 去掉 query 的路径, 只聚合数字, 不影响任何业务状态
    std::map<std::string, JZApiTimingStat> apiTiming;

    // ---- cli 注册表 ----
    std::map<std::string, JZKnownAgent> known;   // agentId -> 档案
    std::string agentFile;                       // <exeDir>/data/agents.json

    // ---- 单聊过期清理节流 ----
    // 上次跑单聊文件过期清理的 tick(ms); 5s 巡检里按小时节流
    int64_t lastDmReapTick = 0;
};

#endif // JZ_SERVER_CONTEXT_H_