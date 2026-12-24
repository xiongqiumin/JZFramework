#ifndef JZ_AGENT_HTTP_SERVER_H_
#define JZ_AGENT_HTTP_SERVER_H_

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "JZAccountPool.h"       // 号池: 按模型借号(端点/token/能力随任务下发)
#include "JZAgentChatStore.h"    // 账号/协作空间/群聊: SQLite(chat.db)
#include "JZAgentCliTask.h"      // JZCliConfig: 内置 agent 与 cli 共用配置
#include "JZAgentTaskStore.h"    // 任务历史: SQLite 摘要库
#include "JZJson.h"
#include "JZNet/JZNetPacket.h"   // JZNetPackPtr
#include "JZObject.h"
#include "JZAgentCliServer.h"    // 在线表/传输层(快照等 inline 需要完整类型)
#include "JZSiteRuntime.h"       // 页面级 server-side JS 运行时

class JZHttpServer;

class JZTimer;
class JZNetServer;
class JZHttpServerClient;
class JZHttpRequest;

// 公共空间的保留 channelId("public" => <dataDir>/spaces/public): 不绑群, 任何登录用户
// 都能读写, 给 bot 的 file_sync 做文件中转。⚠ cli 侧同名字符串见 JZAgentCliTask.cpp
// 的 kCliPublicSpace, 改要一起改。
extern const char *kChatPublicSpaceId;

// 任务文件区的保留 channelId 前缀("task/<taskId>" => <dataDir>/spaces/task/<taskId>):
// 控制台/脚本任务的产物落这里, 归属发起者, 到期整目录删(见 reapTaskFiles)。
// ⚠ cli 侧同名字符串见 JZAgentCliTask.cpp 的 kCliTaskSpacePrefix, 改要一起改。
extern const char *kChatTaskSpacePrefix;

// API 耗时统计(按去掉 query 的路径聚合): 框架 hook 每次请求回调一次, 这里只存计数/总量/峰值。
struct JZApiTimingStat
{
    long long count = 0;
    long long totalMs = 0;
    long long maxMs = 0;
    long long lastMs = 0;
};

// ---------------------------------------------------------------------------
// JZAgentHttpServer —— agent_cli 管理服务器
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

    // 单聊文件留存天数: dm 空间目录最后一次改动超过这么多天就整目录删掉(见 reapDmFiles)。
    //   为什么单聊要过期、群聊不过期: 群空间是"群资产"(bot 产物要长期可下载), dm 里是
    //   两个人之间的临时文件, 而且 dm 会话只增不减(任意两人一聊就建一个), 不清会无限膨胀。
    //   <=0 = 永不清理。
    int chatDmFileTtlDays = 30;

    // 控制台任务文件留存天数: <dataDir>/spaces/task/<taskId>/ 最后一次改动超过这么多天
    //   就整目录删掉(见 reapTaskFiles)。控制台没有群, 上传的音频/视频与 bot 的产物都落这里;
    //   它是"这一轮的临时料"(语音 wav、截图、录屏), 比群空间短命, 且任务目录只增不减。
    //   默认比 dm 更短(7 天): 任务比单聊更碎, 一周内没人再点开就等于用完。
    //   <=0 = 永不清理。
    int chatTaskFileTtlDays = 7;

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

// 在线连接表(JZCliServerOnlineAgent / m_onlineByConn / m_connByAgent)已归
// JZAgentCliServer(见 JZAgentCliServer.h): 连接是 cli 通信的状态, http server 只经接口访问。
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

    // 号池(config.json 的 pool 段): accounts 非空 = 启用。
    //   每条 = 一个 API 账号(端点/token) + 它支持的模型及能力(上下文/思考/图片) + 额度。
    //   bot 与 cli 都只写模型名, 端点/token/能力全从这里来。
    std::vector<JZPoolAccount> poolAccounts;
    std::string poolDefaultModel;    // 空 = 第一个号的第一个模型
    int poolMaxInflight = 4;         // 单号允许的并行任务数(超出算"并发溢出", 不改会话粘性)

    // 页面级 server-side JS
    JZCliServerSiteConfig site;
};

// 单个被管理 agent 的运行实例(实现细节, 见 cpp)
struct JZCliServerAgentInstance;

class JZAgentHttpServer : public JZObject
{
public:
    explicit JZAgentHttpServer(JZObject *parent = nullptr);
    ~JZAgentHttpServer() override;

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
    Json::Value snapshotAgents() const
    {
        return m_cliLink ? m_cliLink->onlineAgentsJson() : Json::Value(Json::arrayValue);
    }
    Json::Value snapshotTasks(const std::string &agentId, const std::string &state, int limit) const
    {
        return m_cliLink ? m_cliLink->tasksJson(agentId, state, limit) : Json::Value(Json::arrayValue);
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
    // 系统提示词弹窗点“忽略上下文指纹”: 直接清掉 ctx 存档里的 hash, 下次提交跳过校验
    void onApiTaskIgnoreContextHash(JZHttpServerClient *client, const JZHttpRequest &req);
    // 删除历史任务记录(只允许已结束的; 在跑的必须先取消)
    void onApiTaskDelete(JZHttpServerClient *client, const JZHttpRequest &req);
    // 任务记录(server 侧历史, 落盘 SQLite tasks.db)
    void onApiTaskList(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiTaskDetail(JZHttpServerClient *client, const JZHttpRequest &req);
    // 事件分页: ?id=&before=<offset> 往前翻(加载更多); ?id=&after=<seq> 往后增量。
    void onApiTaskEvents(JZHttpServerClient *client, const JZHttpRequest &req);
    // 工作区文件变更统一入口: op = rename/delete/copy/move, 走同一个 fsReq/fsRes 包
    void onApiFsOp(JZHttpServerClient *client, const JZHttpRequest &req);
    // A2A: 订阅一个 Task 的状态/产物事件(SSE, 终态自动关流)
    // ⚠ 网页已改用下面的常连, 这个接口只为兼容外部调用方保留
    void onApiTaskSubscribe(JZHttpServerClient *client, const JZHttpRequest &req);
    // 网页常连(下行): /api/events 一条推全部(任务事件 + agent 快照 + 删除通知)
    void onApiEvents(JZHttpServerClient *client, const JZHttpRequest &req);
    // A2A: AgentCard(能力自述), 供管理台回答"这台 agent 能干什么"
    void onApiAgentCard(JZHttpServerClient *client, const JZHttpRequest &req);
    // 单个 agent 的详情(在线 / 离线但有记录 / 内置 agent / 本地子进程)
    void onApiAgentDetail(JZHttpServerClient *client, const JZHttpRequest &req);
    // 当前会话(taskId)实际使用的系统提示词: 从 ctx 存档里的 system 消息读
    void onApiAgentSystemPrompt(JZHttpServerClient *client, const JZHttpRequest &req);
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
    // 未知路径: /api/* 回 JSON 404, 其它回 404 页面(404.html)。单页只接管**已知路由**,
    // 不能把一切未知 URL 都当 200 的壳 —— 那会让"地址写错/静态资源丢了"变成静默 200。
    void onNotFound(JZHttpServerClient *client, const JZHttpRequest &req);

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
        bool isSuperAdmin() const { return valid && role == "superadmin"; }
        bool isAdmin() const { return valid && (role == "admin" || role == "superadmin"); }
    };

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
    // 控制台切换工作区: 通知在线 cli 启停文件监视(与任务 rootDir 无关)
    void onApiWorkspace(JZHttpServerClient *client, const JZHttpRequest &req);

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
    void onApiAdminChatHealth(JZHttpServerClient *client, const JZHttpRequest &req);// 群聊 bot 健康状态(列表/恢复失败态)
    void onApiAdminDebugTask(JZHttpServerClient *client, const JZHttpRequest &req);   // 排障: 任务+ctx 全貌(admin)
    void onApiAdminStats(JZHttpServerClient *client, const JZHttpRequest &req);       // 各 API 耗时统计(admin)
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
    // 企业内部用户之间**没有"好友关系"**: 同 server 的账号天然互为联系人, 点一下就能开单聊,
    // 不需要对方同意。所以这里没有"加/删好友"的动作, 只有"列出能聊的人" + "开单聊"。
    // GET  /api/contacts                  → {contacts:[{id,name,role,online,channelId?}]}
    // GET  /api/contacts?q=xx             → 按名字过滤(侧栏搜索框/加人弹窗共用同一条)
    // POST /api/contacts {action:"dm",userId} → {ok, channelId, created}
    //   dm 打开(或新建)与这个人的单聊会话。幂等: 会话 id 由两端 id 派生, 点几次都是同一个。
    void onApiContacts(JZHttpServerClient *client, const JZHttpRequest &req);
    // GET /api/users/search?q=xxx  → {users:[{id,name,role,channelId?}]}
    // 普通登录用户可访问(找人用), 所以必须在 isMemberApi 白名单里。
    void onApiUsersSearch(JZHttpServerClient *client, const JZHttpRequest &req);
    // 群聊 bot 打断(POST /api/chat/bots/interrupt)  body { channelId, userId, mode?, text? }
    //   stop  = 停掉这个 bot 在本群这一轮(已产出的正文仍会落成消息), 右栏右键用;
    //   steer = 语义打断(cli 立刻 abortRun + 禁工具 + 跑一个收尾轮), 输入框 `@bot /stop` 用。
    void onApiChatBotInterrupt(JZHttpServerClient *client, const JZHttpRequest &req);

    // ---- 体验页(同源, 强制 CSP sandbox) ----
    void onSiteFile(JZHttpServerClient *client, const JZHttpRequest &req);

    // ---- 体验页动态后端: /site-app/<botUserId>/<页面目录>/, 执行页面目录里的 server.js ----
    void onSiteApp(JZHttpServerClient *client, const JZHttpRequest &req);
    // ---- 数据 API: /api/site/data/<token>(GET 读 / POST 写; 页面里的浏览器 JS 调) ----
    void onApiSiteData(JZHttpServerClient *client, const JZHttpRequest &req);

    // ---- 群文件空间下载: /space/<channelId>/<space>/<name> ----
    // 产物由 bot 经 FileTrans 推到 server 侧 spaces 目录, 仅群成员/admin 可下载。
    void onSpaceFile(JZHttpServerClient *client, const JZHttpRequest &req);

    // ---- 群文件空间的浏览器侧管理(群成员可用, 与下载同一套可见性判定) ----
    // 复用 JZFileOps 的同一份实现; root 固定在 <dataDir>/spaces/<channelId>,
    // 前端只传相对路径, 不能选 root —— 普通成员没有 /api/fs* 的管理台权限,
    // 也不能借这几条接口读写空间外的文件。
    void onApiSpaceFiles(JZHttpServerClient *client, const JZHttpRequest &req);       // GET 列目录
    void onApiSpaceFileUpload(JZHttpServerClient *client, const JZHttpRequest &req);  // POST 上传
    void onApiSpaceFileMkdir(JZHttpServerClient *client, const JZHttpRequest &req);   // POST 新建目录
    void onApiSpaceFileRename(JZHttpServerClient *client, const JZHttpRequest &req);  // POST 重命名
    void onApiSpaceFileDelete(JZHttpServerClient *client, const JZHttpRequest &req);  // POST 删除

private:
    // 从 cookie / X-JZ-Token / Authorization: Bearer 取会话 token(缓存, 不是密码)
    std::string sessionTokenOf(const JZHttpRequest &req) const;
    // 登录守卫: 取会话 / 校验; 返回 false 表示已经回过包。
    JZChatSession sessionOf(const JZHttpRequest &req) const;
    // /api/* 的鉴权总闸(挂在 setAuthFilter 上): 白名单放行, 其余按登录/角色判定
    bool httpAuthGuard(JZHttpServerClient *client, const JZHttpRequest &req);
    bool adminGuard(JZHttpServerClient *client, const JZHttpRequest &req);
    // JZHttpServer 的计时 hook: 只收 /api/*, 路径去掉 query 后按接口聚合
    void noteApiTiming(const std::string &uri, long long ms);
    // 登录失败计数(只给 /api/auth/login 用)
    bool loginBanned(JZHttpServerClient *client, const JZHttpRequest &req, int &retryAfterSec);
    void noteLoginFail(const std::string &ip);
    void noteLoginOk(const std::string &ip);

    std::string dataDir() const;
    std::string sitesDir() const;

    // ---- 群聊内部 ----
    void chatDispatchMentions(const JZChatMessage &msg, const Json::Value &mentions,
                              const JZChatSession &who, const std::string &channelId,
                              const std::string &spaceId, const std::string &publicBase);
    // 群聊开场白: 作为 body.groupContext 下发, 由 cli 拼进 system prompt
    // (每轮都在, 不占对话历史); @bot 派活 / bot 互派 / 定时任务 / 子任务唤醒共用。
    // **只放不变的东西**(bot 的 users.id、群 id、固定的文件空间约定): 这段参与 cli 的
    // 上下文指纹, 会变的内容(群名/简介/成员/文件/下载前缀)一律走 group_info 现查。
    // botUserId: 本轮干活的 bot(users.id) —— 动态页面链接前缀是
    // /site-app/<botUserId>/<页面目录>/，bot 不知道自己的 id 就拼不出可交付的链接。
    std::string chatGroupPreamble(const std::string &channelId,
                                  const std::string &botUserId = std::string()) const;
    // bot 任务的工作区(绝对路径) = <agent rootDir>/<bot.dir>。
    // 空 = 这台 agent 的目录还不知道(离线且没档案): 调用方就不写 project, 退回 cli 自己的。
    std::string botWorkspaceOf(const std::string &agentId, const std::string &botDir) const;

    // bot 派活(同群另一个 bot, 异步): 校验 + 建子任务 + 群里留痕, 受理即回子任务 id。
    // 子任务结束后由 chatWakeParent 唤醒父 bot 再走一轮, 不走等待式回包。
    void onCliBotCallReq(uint64_t conn, const JZHubPackBotCallReq &req);
    void chatWakeParent(const std::string &childTaskId);

    // ---- 定时任务(实现见 JZAgentChatService.cpp) ----
    // 5s 巡检: 到点且启用的定时任务逐条触发(一次最多 8 条, 防止停机后一次补跑一整批)。
    void runDueSchedules();
    // 触发一条: 校验 bot/群/在线 → 算出下次触发先落库(失败不会 5s 热循环) → 派活。
    // 任务以 origin='schedule' 走 submitTask, 回复经 ChatRun 落回该群。
    void fireSchedule(JZChatSchedule &sch, long long nowMs);
    // 简化版 rrule → 下次触发时刻(epoch ms); 非法/已过期返回 0 并填 error。
    static long long nextScheduleRunMs(const std::string &specJson, long long fromMs,
                                       std::string &error);
    Json::Value scheduleJson(const JZChatSchedule &s) const;
    void chatRetryBotWakes();
    std::string chatTaskReplyText(const std::string &taskId) const;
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
    // 一个 space 内某个 bot 的实时状态(在线/忙/失败)。成员列表接口(快照)与状态推送共用这一份算法。
    Json::Value chatBotStateOf(const std::string &spaceId, const std::string &botKey);
    // 整份推给该 space 的 SSE 订阅者(事件 chat_bot_state): 派活/收尾/上下线/恢复时调,
    // 前端整体替换成员列表里各 bot 的状态 —— 不靠前端猜、不靠 typing 心跳兜。
    void chatPushBotStates(const std::string &spaceId);
    // ---- 人的在线状态 ----
    // 在场信号只有一个, 但足够可靠: 页面开着 /api/events 常连(聊天页/控制台/手机页都会开)。
    // 只开管理台(/manage 不开常连)不算"在群聊里在线"; 会话 token 存在也不等于人还在。
    std::set<std::string> onlineUserIds() const;
    // 整份推该 space 的成员在线表(事件 chat_user_state): 有人的常连开/关时调。
    void chatPushUserStates(const std::string &spaceId);
    // 某个人变了 -> 推他所在的每个空间(一个用户可能在多个群里, 离线也要把这几个群都刷一遍)。
    void chatPushUserStateToSpaces(const std::string &userId);
    // 关连不立即判离线: 同一标签页"群聊 → 控制台"是旧连先断、新连后建, 中间有几百毫秒空档。
    // 先记一笔(m_userGoneMs), 宽限期内重新连上就撤销; 由 5s 巡检调用确认并补推离线。
    void flushUserOfflineStates();
    std::map<std::string, int64_t> m_userGoneMs;   // userId -> 失去最后一条常连的 tick(ms)
    std::string chatSpaceOfChannel(const std::string &channelId) const;
    bool chatCanSeeChannel(const JZChatSession &s, const std::string &channelId,
                           std::string &spaceId) const;
    // 可发言 = 可见 + 必须是 space_members 里的 user 成员。admin 全局可见, 但没入群不能往群里发消息。
    bool chatCanSpeakChannel(const JZChatSession &s, const std::string &channelId,
                             std::string &spaceId) const;
    // 单聊会话里"我是谁的对端"(另一端的 users.id); 不是单聊/不是成员返回空。
    // dm 的 channels.name 是空的(同一行对两端看到的是不同的人), 标题必须按"我是谁"现算。
    std::string chatDmPeerId(const std::string &channelId, const std::string &meId) const;
    // 一个会话的侧栏条目(群聊/单聊同一形状): 未读数、最后一条摘要、dm 的对端信息。
    Json::Value chatConversationJson(const JZChatChannel &c, const std::string &meId) const;
    // 按**会话**广播(群聊/单聊都走这条): dm 只发两端的人, 且 admin 不越权(私聊不可旁观)。
    void chatBroadcastChannel(const std::string &channelId, const std::string &event,
                              const Json::Value &v);
    // 空间可见性(群文件接口用): channelId = "public" 是公共空间(登录即可, 不绑群),
    // "task/<taskId>" 是控制台任务文件区(见 kChatTaskSpacePrefix), 其余等价于
    // chatCanSeeChannel。见 JZAgentHttpServer.cpp 的 kChatPublicSpaceId。
    bool chatCanSeeSpace(const JZChatSession &s, const std::string &channelId,
                         std::string &spaceId) const;
    // bot 查询当前群信息(cli 发 groupInfoReq 到 cli 域, 转发到 http 域查聊天库后回 ack)
    void onCliGroupInfoReq(uint64_t conn, const std::string &reqId, const std::string &channelId);
    bool chatAgentInChannel(const std::string &channelId, const std::string &agentId) const;
    bool buildGroupInfo(const std::string &channelId, Json::Value &info, std::string &error) const;
    // 群文件空间: file_sync 的 remote 前缀("default/")
    std::string chatSpaceRemoteBase() const;
    // 群成员下载前缀: <publicBase>/space/<channelId>/(publicBase 空 = 退回站内相对路径)
    std::string chatSpaceDownloadBase(const std::string &channelId,
                                      const std::string &publicBase) const;

    // 群空间根/相对路径→绝对路径(越界返回空)。只给下面几条 /api/space/files* 用。
    std::string chatSpaceRoot(const std::string &channelId) const;
    std::string chatSpaceAbs(const std::string &channelId, const std::string &rel) const;
    // 本站对外基址 "scheme://host": 按本次请求的 Host 现拼(反代一般保留 Host, 成员用什么域名
    // 访问它就是什么)。只有显式 trustProxy 才采信 X-Forwarded-Proto, 否则按本进程是否 TLS 定。
    std::string chatPublicBase(const JZHttpRequest &req) const;
    // 群聊上下文代(epoch): ctxId = chat-<channel>-<botUserId>-e<N>。
    // 同一代内所有 @bot 复用同一 ctxId(连续会话); 重置=递增新代, 旧代文件不动、可回溯。
    // 权威在 chat.db.channel_meta / channel_epochs, 这里的 map 只是进程内缓存。
    std::string chatContextIdFor(const std::string &channelId, const std::string &userId);
    std::string chatResetContextEpoch(const std::string &channelId, const std::string &userId);
    void chatInvalidateMembers(const std::string &spaceId);
    // 群被解散后清掉"按 channelId 分键"的进程内缓存(上下文代/派活游标/任务链/bot 健康态)
    void chatForgetChannel(const std::string &channelId, const std::string &spaceId);
    // 单聊文件过期清理(5s 巡检里每小时跑一次, 见 reapDmFiles)
    void reapDmFiles();
    // 控制台任务文件过期清理(同一条巡检, 见 reapTaskFiles)
    void reapTaskFiles();
    void chatLoadMembers(const std::string &spaceId);
    bool findBot(const std::string &botKey, Json::Value &bot, std::string &agentId,
                 std::string &botId) const;
    // /site-app/<botUserId>/<页面目录>/ 的目录解析: 结果必须在 bot 目录内, 且已存在。
    // 失败时 error 是给用户看的一句话(404/403 由调用方定状态码)。
    bool siteDirOf(const std::string &botUserId, const std::string &pageRel,
                   std::string &dir, std::string &error);
    Json::Value allBotsJson() const;
    // 某台 cli 该有的 bot 包(定义 + bot.json 文本): 定义真源在 chat.db, hello/改动时下发。
    std::vector<jz_hub::BotPackage> botPackagesFor(const std::string &agentId) const;


    bool startHttp(std::string &error);
    // 这个 agentId 是否还值得打开(在线/内置/离线档案/本地子进程) —— 首页按 cookie 跳转前校验
    bool agentKnown(const std::string &id) const;
    // ---- cli 通信类信号收尾(任务记录/在线状态已由 JZAgentCliServer 维护好, 这里只做 HTTP 域收尾) ----
    void onCliHello(uint64_t conn, const JZHubPackHello &hello);      // 已登记: bot 缓存/档案/SSE
    void onCliTaskEvent(const std::string &taskId, const std::string &type,
                        const std::string &data, const Json::Value &evData);  // SSE 推送 + 群聊
    void onCliTaskEnd(const std::string &taskId, const Json::Value &result);  // SSE 终态 + 群聊回帖 + waiter
    void onCliTaskFailed(const std::string &taskId, const std::string &state,
                         const std::string &error);                            // SSE 终态 + 插队补录
    // 任务"无响应"巡检(同一个 5s 定时器驱动): 判超时/取消在 cli 类, 这里只做群聊单轮超时提示。
    void reapStuckTasks();
    JZTimer *m_reapTimer = nullptr;
    void failPendingTasksOf(const std::string &agentId, const std::string &error);
    // agent 掉线收尾(连接表已由 cli 通信类清理, 这里只做业务): sigAgentGone 监听共用
    void handleAgentGone(const std::string &agentId, const std::string &reason);
    std::string resolveProgram(const JZCliServerAgentConfig &cfg) const;
    // ---- 号池 ----
    // 任务下发前借号: 按任务要跑的模型挑一个可用号, 把端点/token/能力写进 cliBody["llm"]。
    // 返回 false = 池里没有可用号(带 error), 调用方直接拒这条任务(503)。
    bool injectTaskLlm(const std::string &taskId, Json::Value &cliBody, std::string &error);
    // 任务收尾结算: 用任务记录里的 state / billing 回填号池(成本、成功与否、换号信号)。
    void settleTaskAccount(const std::string &taskId);
    // 任务没真正发出去(413/下发失败): 只退还租约, 不动号的状态。
    void releaseTaskAccount(const std::string &taskId);
    void appendLog(JZCliServerAgentInstance *inst, const std::string &chunk);
    // 管理台网页的落盘目录(<exeDir>/server_web); 页面 CSS/JS 也从这里读
    std::string dashboardDir() const;

    JZCliServerConfig m_config;
    // 号池(纯内存); poolAccounts 为空时保持空池 = 不启用, 任务走 llm 清单的老路径。
    JZAccountPool m_pool;
    std::map<std::string, std::string> m_taskAccount;   // taskId -> 借到的账号代号(结算用)
    JZHttpServer *m_http = nullptr;
    // API 耗时统计: key = 去掉 query 的路径, 只聚合数字, 不影响任何业务状态
    std::map<std::string, JZApiTimingStat> m_apiTiming;
    std::mutex m_apiTimingMutex;
    // 页面级 server-side JS: 懒创建(见 JZSiteRuntime), 仅 site.enabled 时存在
    JZSiteRuntime *m_siteRuntime = nullptr;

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

    // ---- 任务挂起回包表(http 域): 同步提交方的 waiter, 终态/超时/掉线时回包。
    // 执行状态(无响应超时判定)由 cli 通信类维护(m_runningTasks), 这里只记"谁来收这个回包"。
    struct TaskWaiter
    {
        std::string taskId;
        std::string agentId;
        JZHttpServerClient *client = nullptr;   // 提交方的连接(断开后不再回包)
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
        std::string tokenHash;      // 建立这条流用的会话(sha256); 单会话下用于把被顶掉的页面踢掉
    };
    std::vector<PageStream> m_pageStreams;    // GET /api/events
    void openPageStream(JZHttpServerClient *client, const JZHttpRequest &req);
    void removePageStream(JZHttpServerClient *client);
    // 复核网页长连: 会话失效推 session_revoked 并关流; reason 可指定 password_changed。
    // onlyUserId 非空时只踢这个人(改密用, 避免把别人的过期连接也标成"密码已修改")。
    void kickStalePageStreams(const std::string &reason = std::string(),
                              const std::string &onlyUserId = std::string());
    // 管理面事件(task/deleted/agents): 只推 admin; 群聊事件走 chatBroadcast 按成员过滤。
    void broadcastPageEvent(const std::string &name, const Json::Value &v);
    // 只推给指定用户的页面(不受 admin 限制): 工作区文件变动属于本人, 不能串给别人。
    void broadcastPageEventToUser(const std::string &userId,
                                  const std::string &name, const Json::Value &v);
    void broadcastAgentEvent();
    Json::Value projectsJson() const;          // /api/projects 与 SSE 共用同一份数据
    void broadcastProjectsEvent();             // 主机在线/工作目录变了: 推给页面, 不再轮询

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
        // 已被"停止执行"(右键成员列表): 已给 cli 发过 TaskCancel, 等终态收尾。
        // 终态迟迟不来(取消被卡住)时由 reapStuckTasks 兜底强制收尾, 见 chatInterruptBot。
        bool stopping = false;
        long long stopAt = 0;
    };
    std::map<std::string, ChatRun> m_chatRuns;
    // 这一轮是不是"被打断的": taskId -> interrupted(用户停止执行) / timeout(单轮超时总结)。
    // 收尾时写进消息的 status 列。不能只放在 ChatRun 里 —— 停止执行的 15s 兜底会先把 run
    // erase 掉, 之后的真终态还得靠这里认出"这条不是完整回复"。
    std::map<std::string, std::string> m_chatInterruptStatus;
    // 兜底已经收过尾、但任务本身还没终态的 taskId -> 收尾时间。真终态回来时 chatFinishRun
    // 会再被调一次, 靠它跳过, 避免同一轮落出两条消息。
    std::map<std::string, long long> m_chatClosedTasks;
    // 群聊 bot 健康状态: key = channelId+\x1f+botKey; 压缩失败后 bot 无法服务, 需管理员干预。
    struct ChatBotHealth
    {
        bool failed = false;
        std::string reason;
        std::string taskId;   // 失败那轮的任务(干预后重发/追溯)
    };
    std::map<std::string, ChatBotHealth> m_chatBotHealth;
    // 群聊 bot 打断的统一入口(右栏右键 / 输入框 /stop 共用, 不要各写一份):
    //   mode=stop  停掉本群这一轮(TaskCancel, 已产出的正文仍落库);
    //   mode=steer 语义打断(cli abortRun 立刻停 + 禁工具 + 跑一个收尾轮, 不取消任务)。
    // text 只有 steer 用, 空则用默认的"停止并收尾"指令。返回 0 成功, 否则 HTTP 码。
    int chatInterruptBot(const std::string &channelId, const std::string &botKey,
                         const std::string &mode, const std::string &byUserId,
                         const std::string &text, std::string &error);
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
    long long chatLastDispatchSeq(const std::string &channelId, const std::string &userId) const;
    // 群聊同 bot 复用 taskId: key = channelId+\x1f+botKey, value = 该链当前任务 taskId。
    // 在跑→插队(addPendingRequest), 空闲→接着说(recordContinue), 无→新建。不同 bot 不同 key。
    std::map<std::string, std::string> m_chatTaskIdCurrent;
    std::string chatTaskIdFor(const std::string &channelId, const std::string &botKey);
    // bot 互派: 已经唤醒过父 bot 的子任务(幂等, 子任务可能先后收到 end/fail)。
    std::set<std::string> m_botCallWoken;
    // 子任务结束时父 bot 还在收尾/正忙: 记下来 5s 巡检重试(到点重建 body 再提交)。
    struct BotWakeup
    {
        int tries = 0;
        long long nextMs = 0;
    };
    std::map<std::string, BotWakeup> m_botCallWakes;   // childTaskId -> 待重试
    // 空间 -> 用户 id 列表(广播时按它过滤; 成员变更时失效)
    std::map<std::string, std::vector<std::string> > m_spaceUsers;
    // 上次跑单聊文件过期清理的 tick(ms); 5s 巡检里按小时节流
    int64_t m_lastDmReapTick = 0;

    // ---- 远端文件操作(文件树 / 目录选择器) ----
    // 目标 agent 跑在本进程时直接读盘; 跑在别的机器上时经控制面把 op 转给 cli,
    // 等它回包再回 HTTP(所以是异步的: 挂起 client, 回包时再写响应)。
    struct PendingFs
    {
        std::string agentId;
        std::string op;                // list / read / create / rename / delete(回包按它解结构)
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

    JZAgentCliServer *m_cliLink = nullptr;   // 与远端 cli 通信(cli 域业务, 见 JZAgentCliServer)
    jz_hub::LlmConfig m_llm;                 // init 时从 config.llm 取; 下发给 cli(唯一模型真源)
    std::map<std::string, TaskWaiter> m_taskWaiters;     // taskId -> 同步提交方(终态/超时/掉线回包)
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

    // ---- 任务记录(cli 域, 见 JZAgentCliServer) ----
    // 归属(见 docs/agent-hub-design.md §10): **server 是任务历史的主人**。记录结构、
    // 持久化与查询(findTask/taskJson/tasksJson/record*/ctx)都在 JZAgentCliServer,
    // 这里只经 m_cliLink 接口访问, 不再直接碰 m_tasks/m_taskStore。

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

    void finishTaskStreams(const std::string &taskId);   // 终态: 补完整 Task 快照后关流(经 cli 取记录)

    // ---- 曾经连过的 agent(离线也留着, 列表要能回答"这台以前是什么") ----
    // 只有 server 记得住: cli 离线后没有任何地方能报出自己的信息, 而管理台恰恰在
    // "它已经掉线了"的时候最需要知道它原本是哪台、最后一次什么时候在。
    struct KnownAgent
    {
        std::string agentId, name, version, rootDir, project, modelName;
        // 这台 cli 配的模型集合(名字 -> 上下文窗口), hello 时抄一份: 离线时控制台的
        // "切换模型"下拉也要能看到全部模型, 否则只剩默认那一个。
        std::map<std::string, int32_t> modelWindows;
        long long firstSeen = 0, lastSeen = 0;
        int connects = 0;
        // 远端节点清单(link 模式 agent_node): 定义真源就在这里(后台「CLI」页维护),
        // cli 配置文件里没有 nodes[] —— hello 之后/改动时经 nodeConfig 包下发。
        std::vector<jz_hub::CliNode> nodes;

        // ---- 接入注册(后台「CLI」页) ----
        // 这台 cli 自己的 token: 控制面在应用层 hello 里与它核对, 所以必须**可逆**存(明文落盘,
        // 文件权限 600); API 从不回 token, 明文只在注册/重置那一次的响应里出现。
        // 只在注册表里的 cli 才有记录(= 已注册)，没有"未注册档案"这种状态。
        std::string token;
        bool enabled = true;         // 停用 = 保留注册但拒绝接入
    };
    std::map<std::string, KnownAgent> m_known;
    std::string m_agentFile;                 // <exeDir>/data/agents.json
    void loadAgentStore();
    void saveAgentStore();
    void touchKnown(const KnownAgent &info); // hello: 只更新已注册的那一条(不新建)
    Json::Value knownAgentsJson() const;     // 含离线 + 内置 agent

    // ---- cli 接入注册表(只有登记过的 cli 才被 hello 接受) ----
    std::string cliTokenFor(const std::string &agentId) const;   // 未注册/已停用 → 空
    // token 一律由调用方给(管理台页面随机生成 / 手工填), server 不自己摇
    std::string registerCli(const std::string &agentId, const std::string &name,
                            const std::string &token, std::string &error);
    std::string resetCliToken(const std::string &agentId, const std::string &token,
                              std::string &error);
    bool setCliEnabled(const std::string &agentId, bool enabled, std::string &error);
    bool removeCli(const std::string &agentId, std::string &error);
    static std::string newCliToken();        // 只给 inproc 自动注册用(页面注册由页面给 token)
};

#endif // !JZ_AGENT_CLI_SERVER_H_
