// JZAgentCliServer —— 与远端 agent_cli 通信的控制面(cli 域业务)
//
// 职责(cli 域业务全部在这里, http 只是一个提交入口):
//   · 起 JZNetServer 等 cli 出站连进来、发包(带单包上限预检)、连接生命周期;
//   · 在线表 m_onlineByConn / m_connByAgent(hello 登记、心跳更新、断线清理、心跳回收);
//   · 收包统一分发(hello 顶旧/登记/回 ack、心跳、任务事件、taskInputMiss、任务终态、
//     远端文件回包), 事件/结果就地解压解析;
//   · 任务记录(server 是任务历史的主人): m_tasks/m_taskStore/record*/findTask/taskJson/
//     tasksJson/计费, cli 收的每个事件/终态都落记录;
//   · 会话上下文存档(data/ctx): context_history 增量、续聊快照。
// 与 http server 的交互**只走信号 + 公开方法**:
//   本类不持有、不依赖 http server; 需要 http 做的 HTTP 域收尾(SSE 推送/群聊/挂起请求
//   回包)只发信号; http 要下发/查任务只调公开方法(submitTask 入口在 http, 记录由本类做)。

#ifndef JZ_AGENT_CLI_SERVER_H_
#define JZ_AGENT_CLI_SERVER_H_

#include <map>
#include <set>
#include <string>
#include <vector>
#include <functional>

#include "JZObject.h"
#include "JZNet/JZNetFileTrans.h"   // 文件同步通道(与任务控制面共用同一条 TCP)
#include "JZNet/JZNetPacket.h"
#include "JZAgentHubPacket.h"   // 控制面包类型(信号参数需要完整类型)
#include "JZAgentTaskStore.h"   // 任务历史: SQLite 摘要库(JZAgentTaskRecord)
#include "JZServerContext.h"    // JZChildSubmitter(子任务创建回调, 定义在 server 侧)
#include "jz_hub_protocol_pb.h" // 控制面载荷 + ctx 结构(jz_proto.py 生成)
#include "json/json.h"

using jz_hub::ContextMessage;
using jz_hub::SystemPrompt;
using jz_hub::SystemPromptData;
using jz_hub::TaskContext;

class JZNetServer;

// 结构 -> Json::Value 只用于 API/SSE 出参与控制面提交(业务侧一律用结构)
Json::Value taskContextToJson(const TaskContext &ctx);
Json::Value systemPromptToJson(const SystemPrompt &s);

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
    std::map<std::string, int32_t> modelWindows;  // 各模型 contextWindow(cli 上报)
    std::vector<jz_hub::NodeInfo> nodes;          // 节点清单(cli 上报)
    bool busy = false;
    int round = 0;
    std::string taskId;
    int64_t lastSeen = 0;
    std::string lastEventType;
    std::string lastEventData;  // JSON(已按包上限裁过)
    bool acceptTasks = true;
};

// ---------------------------------------------------------------------------
// JZCliEvent —— cli 域通知 http 域的**唯一**载体
//
// 为什么合并: 原先一个事件一个 JZSignal(10 条), 参数表各不相同 —— hello 是
// (conn, pack&), 群信息请求是(conn, reqId, channelId), 任务事件是 4 个参数。
// 于是门面里要写 10 段 lambda 去拆参数、再转给对应子模块, 而其中一半只是原样转发。
// 合成"一个 kind + 一个载荷"之后:
//   · 门面只 connect 一次, 按 kind 分发(那才是它该干的事: 接线);
//   · 加事件只加一个 kind + 一个字段, 不用动接线;
//   · 参数表不一致的尴尬(有的拆成基本类型、有的传引用)由载荷结构统一。
//
// ⚠ 载荷是**值**(JZHubPack 的引用/指针只在 emit 那一刻有效): KindHello / KindFsResult
//   持的是 JZNetPackPtr(共享指针), 订阅方捕获它也安全 —— 包的生命周期由它管着。
// ---------------------------------------------------------------------------
struct JZCliEvent
{
    enum Kind
    {
        KindNone = 0,
        // ---- 连接生命周期 ----
        KindHello,            // cli 已登记(含顶掉旧连接): 载荷 = JZHubPackHello
        KindAgentGone,        // 连接已清理(断开/心跳超时/被顶替): agentId + reason
        // ---- 任务 ----
        KindTaskEvent,        // 事件已记录: taskId/type/data/evData(SSE 推送 + 群聊)
        KindTaskEnd,          // 正常收尾(已 recordEnd): SSE 终态 + 群聊回帖 + 挂起请求回包
        KindTaskFailed,       // 判失败(已 recordFail): SSE 终态(不群聊回帖)
        KindTaskInputMiss,    // cli 插队未命中: 终态后要补 recordContinue
        KindContextMiss,      // cli 增量上下文未命中: 要补一次全量下发
        // ---- 其它 ----
        KindWorkspaceFiles,   // 工作区文件变动(cli 的尽力而为提示)
        KindFsResult,         // 远端文件操作回包: 载荷 = JZHubPackFsRes
        KindGroupInfoReq,     // cli 要当前群信息: 查聊天库后回 ack
        KindBotCallReq,       // cli 要派活给同群另一个 bot: 校验 + 建子任务 + 回 ack
        KindTaskStatusReq,    // cli 要查当前任务的状态/进度(task_status): http 域组回包
        KindTaskCancelReq,    // cli 要中止当前这一轮(task_cancel): 同上
        KindKnowledgeReq,     // cli 要查知识库(search/fetch): 查 knowledge.db 后回 ack
        KindChatHistoryReq,   // cli 要翻这个会话的聊天记录(chat_history): 查 chat.db 后回 ack
    };

    Kind kind = KindNone;

    // 连接相关的三种(Hello / GroupInfoReq / BotCallReq)要用 conn 回 ack。
    uint64_t conn = 0;

    // ---- 通用字段 ----
    std::string agentId;      // KindAgentGone: 掉线的那台
    std::string reason;       // KindAgentGone: 为什么(断连/心跳超时/被顶替)
    std::string taskId;       // 任务类事件
    std::string text;         // KindTaskInputMiss: 要补的文本; KindBotCallReq: 派活正文

    // ---- 任务事件专用 ----
    std::string type;                 // 事件类型(reply/thinking/tool_call/...)
    std::string data;                 // 已序列化的 JSON 行(SSE 直接推)
    Json::Value evData;               // 解好的结构(群聊按字段取值用)
    Json::Value result;               // KindTaskEnd 的任务结果(A2A Task)
    std::string state;                // KindTaskFailed 的终态词

    // ---- 工作区文件变动 ----
    std::string userId;
    std::string rootDir;
    Json::Value changes;              // [{path, kind}]

    // ---- cli 请求类(载荷是控制面结构, 直接持共享指针) ----
    JZNetPackPtr pack;                 // Hello / FsRes: 整个包交出去(订阅方按 kind 向下转型)
    std::string reqId;                // GroupInfoReq / BotCallReq 的回包关联 id
    std::string channelId;            // GroupInfoReq / ChatHistoryReq
    std::string parentTaskId;         // BotCallReq
    std::string target;               // BotCallReq: 目标 bot
    // ChatHistoryReq 的查询条件(与 group_info 不同, 它只要 channelId)
    long long beforeMs = 0;
    int limit = 0;
    std::string keyword;
    std::string excludeBotId;
};

class JZAgentCliServer : public JZObject
{
public:
    using TaskRecord = JZAgentTaskRecord;

    JZAgentCliServer(JZObject *parent = nullptr);
    ~JZAgentCliServer() override;

    // 起控制面(JZNetServer), 等 agent_cli 出站连进来; 失败返回 false 并填 error。
    // token = 控制面的**单一**握手口令(hub.token, 只派生加密密钥); 空 = 明文。
    bool startHub(const std::string &bind, int port, const std::string &token, std::string &error);
    void stopHub();
    bool isListening() const;

    // ---- cli 接入凭据(注册表在 http 域的 data/agents.json) ----
    // 每台 cli 自己的 token 在**应用层 hello** 里上报, 这里按 hello.agentId 问 provider 核对;
    // 返回空 = 未注册/已停用 → 拒绝上线。本类不认识注册表: 注册/停用/重置都在管理台(http 域)做。
    typedef std::function<std::string(const std::string &cliId)> CliTokenProvider;
    void setCliTokenProvider(CliTokenProvider p) { m_cliTokenProvider = std::move(p); }
    bool hasHub() const { return m_hub != nullptr; }

    // 群文件空间的根目录(<dataDir>/spaces): cli 推送的产物落在这里, 下载路由从这里读。
    void setSpaceRootDir(const std::string &dir) { m_fileTrans.setRootDir(dir); }
    std::string spaceRootDir() const { return m_fileTrans.rootDir(); }
    JZNetFileTrans *fileTrans() { return &m_fileTrans; }

    // 发包: 预检单包上限, 超限断开该连接
    bool sendPack(uint64_t conn, const JZNetPack *pack);
    // 主动断开一条 cli 连接(心跳回收 / 顶掉同 agentId 旧连接)
    void closeConnection(uint64_t conn);

    // endpoints 表分配的全局路由 id: 给 server 自己(群空间)以及每台注册 cli 查 id。
    typedef std::function<int64_t(const std::string &agentId)> EndpointIdProvider;
    void setEndpointIdProvider(EndpointIdProvider p) { m_endpointIdProvider = std::move(p); }

    // ---- 远端节点清单(定义真源在 server, 见「CLI」后台页/agents.json) ----
    // 本类不认识节点配置存储: 只问 provider 要"这个 agent 该连哪些 node"(措辞与取数在 http 域)。
    typedef std::function<std::vector<jz_hub::CliNode>(const std::string &agentId)> NodeConfigProvider;
    void setNodeConfigProvider(NodeConfigProvider p) { m_nodeConfigProvider = std::move(p); }
    // 后台改了某台 cli 的节点配置: 在线就立刻推一份(离线则等它下次 hello)。
    void pushNodeConfig(const std::string &agentId);

    // ---- 模型清单(真源在 server 的 config.json llm 段, cli 配置文件里没有 llm) ----
    typedef std::function<jz_hub::LlmConfig()> LlmConfigProvider;
    void setLlmConfigProvider(LlmConfigProvider p) { m_llmConfigProvider = std::move(p); }
    // hello 之后立刻推一份(此时还没任何任务); 后台改模型配置可再推(下一条任务生效)。
    void pushLlmConfig(const std::string &agentId);

    // ---- 搜索源配置(真源在 server 的 config.json search 段, cli 配置文件里没有 searchUrl) ----
    typedef std::function<jz_hub::SearchConfig()> SearchConfigProvider;
    void setSearchConfigProvider(SearchConfigProvider p) { m_searchConfigProvider = std::move(p); }
    // hello 之后立刻推一份; 后台改搜索配置可再推(下一条任务生效)。
    void pushSearchConfig(const std::string &agentId);

    // ---- bot 定义(同样: 真源在 server 的 chat.db bots 表, cli 只是镜像) ----
    // 取数/打包(含 bot.json 文本)在 http 域, 本类只负责"什么时候发"。
    typedef std::function<std::vector<jz_hub::BotPackage>(const std::string &agentId)> BotConfigProvider;
    void setBotConfigProvider(BotConfigProvider p) { m_botConfigProvider = std::move(p); }
    // 后台新建/改动/部署 bot 后: 在线就立刻推一份(离线则等它下次 hello)。
    void pushBotConfig(const std::string &agentId);

    // ---- bot 路由: 群里 @ 到这个 bot 时, 这一轮由**谁**承接 ----
    //   空 / "bot:<id>" = bot 自己接待(前台: 不挂终端/文件/联网工具, 能答就答,
    //                     要动手的活由它 call_bot 交给后台);
    //   "user:<userId>" = 委托后台 —— 群里显示的仍是 bot 的名字, 实际由那台 cli 上
    //                     以这个人的身份开的任务来做(带全套工具)。
    // 真源在 http 域(bots 表的 route 列, 管理台可改), 这里只存回调: cli 域不查库。
    typedef std::function<std::string(const std::string &botKey)> BotRouteProvider;
    void setBotRouteProvider(BotRouteProvider p) { m_botRouteProvider = std::move(p); }
    // 取某个 bot 的路由; 没接线 / 没配 = 空串(按"bot 自己接待"处理)。
    std::string botRouteOf(const std::string &botKey) const;

    // ---- 子任务创建(verify 子任务): 组 body / 借号 / 落记录都在 http 域的 TaskService ----
    // cli 域只负责"cli 要一条子任务"这件事, 怎么建交给回调(与其它 provider 同一做法)。
    // 接线在 JZAgentHttpServer::wireModules(m_task 已建好之后)。
    void setChildSubmitter(JZChildSubmitter s) { m_childSubmitter = std::move(s); }
    bool hasChildSubmitter() const { return static_cast<bool>(m_childSubmitter); }
    // 建一条子任务; 返回 http 状态码(>=400 = 失败, error 有原因)。没接线 = 400。
    int submitChild(const JZChildSpec &spec, const Json::Value &extraBody,
                    Json::Value &ack, std::string &error) const;

    // ---- 控制台当前工作区(某用户此刻在看哪个目录, 与任务 rootDir 无关) ----
    // ⚠ 一台 cli 上可能有多个用户各看各的目录, 真源按 (agentId, userId) 两份存;
    // 网页切换只改调用者自己的那一份。在线立刻推给 cli, 离线记下等 hello 再推。
    void pushWorkspace(const std::string &userId, const std::string &agentId,
                       const std::string &rootDir);
    // 用户真正离线(常连断开超过宽限期): 清掉他在所有 agent 上的工作区并让 cli 停监视。
    void clearWorkspacesOfUser(const std::string &userId);

    // ---- 在线表(连接是 cli 通信的状态, 归本类所有) ----
    void registerHello(uint64_t conn, const JZHubPackHello &hello, int64_t lastSeen);
    void updateHeartbeat(uint64_t conn, bool busy, int round, const std::string &taskId,
                         const std::vector<jz_hub::NodeInfo> &nodes, int64_t lastSeen);
    JZCliServerOnlineAgent *agentOf(uint64_t conn);
    const JZCliServerOnlineAgent *agentOf(uint64_t conn) const;
    uint64_t connOf(const std::string &agentId) const;
    std::string eraseConnection(uint64_t conn);
    void reapDeadConnections();     // 心跳回收(20s): 清表并 emit sigAgentGone
    Json::Value onlineAgentsJson() const;
    size_t onlineCount() const { return m_onlineByConn.size(); }
    const std::map<uint64_t, JZCliServerOnlineAgent> &onlineByConn() const { return m_onlineByConn; }
    const std::map<std::string, uint64_t> &connByAgent() const { return m_connByAgent; }

    // ---- 任务记录(cli 域: server 是任务历史的主人) ----
    // 数据目录下的 ctx / 任务库由此初始化(数据目录由 http 的 config 提供)
    void loadTaskStore(const std::string &dataDir);
    std::map<std::string, TaskRecord> &tasks() { return m_tasks; }
    const std::map<std::string, TaskRecord> &tasks() const { return m_tasks; }
    TaskRecord *findTask(const std::string &taskId);
    const TaskRecord *findTask(const std::string &taskId) const;
    void recordCreate(const std::string &taskId, const std::string &agentId, const Json::Value &body,
                      const std::string &origin = std::string("user"),
                      const std::string &parentTaskId = std::string());
    // 「接着说」: 请求带 taskId 时复用同一条记录, 追加一轮(user 消息 + user_msg 事件)
    void recordContinue(const std::string &taskId, const Json::Value &body);
    void recordEnd(const std::string &taskId, const Json::Value &result);
    void recordFail(const std::string &taskId, const std::string &state, const std::string &error);
    // 主任务终态时收尾它的独立验证子任务(否则子任务卡在「验证中」)
    void finishVerifyChild(const std::string &parentTaskId, const std::string &parentState);
    void recordEvent(const std::string &taskId, const std::string &type, const Json::Value &data);
    // summaryOnly=true: 只回摘要, 不重建 ctx 事件(列表接口用)。history/artifacts 仍从
    // payload_json 解析, 事件留空由详情/events 接口按需加载。
    Json::Value taskJson(const TaskRecord &r, int evLimit = 200, bool summaryOnly = false) const;
    Json::Value taskUsageTurn(const TaskRecord &r) const;
    // origin 留空 = 不过滤; "user" = 只要人下发的
    Json::Value tasksJson(const std::string &agentId, const std::string &state, int limit,
                          const std::string &contextId = std::string(),
                          const std::string &origin = std::string(),
                          const std::string &project = std::string()) const;

    // ---- 会话上下文存档: 一个 contextId 一个文件(data/ctx/<id>.json, 内容是 JSONL) ----
    std::string contextFile(const std::string &contextId) const;
    // 读整档合成结构: history 为空 = 没有可继续的上下文。业务侧只见结构, 不见 Json::Value。
    TaskContext loadContextFile(const std::string &contextId) const;
    // 只读会话最后一条上下文指纹(增量提交优化): 不反序列化历史, 文件大时也只扫记录头。
    // 返回空 = 没有可校验的指纹(新会话 / 已忽略指纹 / 存档损坏), 调用方应退回全量。
    std::string loadContextHash(const std::string &contextId) const;
    // ctxHash 是"这条之后模型会看到的上下文指纹"(只落 CtxHash 记录, 不进历史)
    void applyContextMessage(const std::string &taskId, const ContextMessage &msg,
                             const std::string &ctxHash);
    // 清掉该会话存档里的指纹: 追加一条空 CtxHash 记录(不改历史), 下次下发 hash 为空 -> cli 跳过校验
    bool clearContextHash(const std::string &taskId);
    // 系统提示词(含 skills/tools)也落 ctx: 任务记录会被裁, ctx 是唯一真源,
    // 事后拿 taskId 还能回查"这一轮到底给模型发了什么"。⚠ 纯存档: 只写不读回,
    // 不进 ctx 主体(loadContextFile 跳过该记录), 只有网页/排查经 systemPromptRecord 取。
    void applyContextSystemPrompt(const std::string &taskId, const SystemPromptData &data);
    // 按 taskId 取 ctx 里那条系统提示词存档(现读文件; taskId 为空 = 没有)。仅用于显示。
    SystemPrompt systemPromptRecord(const std::string &contextId, const std::string &taskId) const;
    // admin 排障: 把 ctx 二进制存档解成可读 JSON(brief=true 时正文截断到 200 字)
    Json::Value debugContextJson(const std::string &contextId, bool brief) const;
    void dropContextIfUnused(const std::string &contextId);

    // 记录详情按需解析(读 API 用); 终态纠正后落盘
    void ensureTaskDetail(TaskRecord &r) const;
    void saveTaskRecord(TaskRecord &r);
    void pruneTaskStore();                 // 删除记录后同步 SQLite(追加式文件不重写会"复活")
    // 这条任务的会话历史最后一条消息(role + error 分类)。
    struct LastMessage
    {
        std::string role;
        std::string error;
    };
    LastMessage lastHistory(const TaskRecord &r) const;
    // 删除任务记录(同步 m_taskOrder/SQLite); 返回实际删掉的条数
    int deleteTask(const std::string &taskId);
    int deleteTasksOfAgent(const std::string &agentId);
    // 计费统计(群聊配额/管理后台): 轻量查任务库, 不读 payload_json
    int countSubmits(const std::string &userId, const std::string &origin, long long sinceMs) const;
    bool loadBillingRows(std::vector<TaskRecord> &out) const;

jz_signals:
    // cli 域业务已完成(记录/在线状态/计费都由本类维护好), 通知 http 域做它的收尾:
    // SSE 推送 / 群聊回帖 / 挂起请求回包 / bot 缓存与档案 / 回 ack。
    // ⚠ 只有这一条: 载荷 JZCliEvent 带 kind, 订阅方按 kind 分发(见上面为什么合并)。
    JZSignal<const JZCliEvent &> sigEvent;

private:
    void handlePacket(uint64_t conn, JZNetPackPtr pack);   // 收包统一分发(cli 域业务)
    void handleDisconnected(uint64_t conn);

    // ---- 任务记录内部(见 http 域 SSE/群聊通过信号联动) ----
    Json::Value eventsFromContext(const TaskRecord &r) const;
    void appendTaskEvent(TaskRecord *r, const std::string &type, const Json::Value &data);
    void flushOpenSegment(TaskRecord *r);
    void upsertTaskRecord(TaskRecord &r);

    JZNetServer *m_hub = nullptr;
    // 接入 token 取自 http 域(agents.json 注册表): 收到 hello 就要核对, 所以是同步回调。
    CliTokenProvider m_cliTokenProvider;
    // 节点清单取自 http 域(agents.json): 本类只在 hello/后台改动时问它要一份。
    NodeConfigProvider m_nodeConfigProvider;
    EndpointIdProvider m_endpointIdProvider;
    // bot 包取自 http 域(chat.db bots 表): 本类只在 hello/后台改动时问它要一份。
    BotConfigProvider m_botConfigProvider;
    // bot 路由(见 JZChatModule::botRouteOf): "群里 @ 到这个 bot 时, 这一轮由哪条任务链承接"。
    // 与上面几个 provider 同一用法: http 域接线时赋值, cli 域只调不查库。
    BotRouteProvider m_botRouteProvider;
    // 子任务创建(verify): 真源在 http 域的 JZTaskService, cli 域只调不组 body。
    JZChildSubmitter m_childSubmitter;
    // 模型清单取自 server 配置(config.json llm 段): 同上, 只在 hello 时问一次。
    LlmConfigProvider m_llmConfigProvider;
    // 搜索源配置取自 server 配置(config.json search 段): 同上, 只在 hello 时问一次。
    SearchConfigProvider m_searchConfigProvider;
    // 文件同步复用同一条 TCP: setServer 在 startHub 里(m_hub 创建后)。
    JZNetFileTrans m_fileTrans;
    std::map<uint64_t, JZCliServerOnlineAgent> m_onlineByConn;
    std::map<std::string, uint64_t> m_connByAgent;   // agentId -> conn
    // agentId -> (userId -> 该用户当前工作区): 进程内状态, 重启后网页再切一次会重新推。
    // 必须按用户分开: 两个用户看同一台 cli 的不同目录时不能互相覆盖。
    std::map<std::string, std::map<std::string, std::string>> m_workspaces;

    // ---- 任务记录(server 是任务历史的主人) ----
    std::map<std::string, TaskRecord> m_tasks;      // taskId -> 记录
    std::vector<std::string> m_taskOrder;           // 插入顺序(裁剪最老的)
    JZAgentTaskStore m_taskStore;                   // 摘要常驻, 详情按需解析
    std::string m_ctxDir;                    // <dataDir>/ctx
    std::map<std::string, TaskContext> m_contextCache;
};

#endif // !JZ_AGENT_CLI_SERVER_H_
