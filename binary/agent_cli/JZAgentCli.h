#ifndef JZ_AGENT_CLI_H_
#define JZ_AGENT_CLI_H_

#include <atomic>
#include <deque>
#include <functional>
#include <string>
#include <map>
#include <vector>

#include "JZAgentCliTask.h"

class JZHubLink;
class JZNodeLink;
class JZMcpClient;
class JZTimer;
class JZProcess;
class JZNetworkAccessManager;

// ---------------------------------------------------------------------------
// MCP 客户端配置: 连一个外部 MCP 服务器, 把它的远端工具挂进本 agent 的工具表。
//
//   "动态增加" = **只改配置(不重编译/不改代码)** —— 在 config.json 的 mcp.servers
//   里加减一条, 重启进程即可; 启动时逐个异步连接, 连上才登记工具, 连不上只记日志。
//
//   ⚠ 三条必须知道的约束:
//     ① 连接时机: JZAgent 只允许在 Inactive(**首个任务之前**)改工具表与系统提示词
//        (改工具表会破坏会话的 KV 前缀缓存, 见 JZAgent::rejectWhileActive), 所以
//        MCP 是"启动时挂一次"的: 任务已经开跑之后再连上也挂不进去(只记警告);
//     ② 执行位置: 远端工具在**对端**执行, 不经过本机 terminal 的区域/路径审核
//        (那套只约束本地工具), 等于把对端的能力引进来 —— 所以有总开关 mcp.enabled;
//     ③ 命名: 本地工具名默认 "<serverName>__<工具名>"(serverName 由对端 serverInfo
//        给), 与本地工具重名的会被跳过(JZAgent::addMcp 只打 warning)。
// ---------------------------------------------------------------------------
class JZAgentCli : public JZObject
{
    friend class JZAgentCliTask;   // 任务只借宿主的出口发事件/查配置, 自己不碰网络
public:
    explicit JZAgentCli(JZObject *parent = nullptr);
    ~JZAgentCli() override;

    // 建 JZAgent、注册工具、设 system prompt。必须在事件循环起来前调用。
    bool init(const JZCliConfig &config, std::string &error);

    // 按配置(nodes[])连接各 link 模式 agent_node(异步; 断线自动重连)。
    // 必须在事件循环起来前调用; 没配 node 时什么都不做(纯本地执行)。
    void startNodes();

    // 起控制面(managed 模式): JZNetClient 连 server, 上报 hello/心跳, 收 taskSubmit/taskCancel/reset。
    // 必须在事件循环起来前调用; 未配置 server.host 时什么都不做(standalone)。
    // ⚠ 独立 HTTP 入口已删除: 任务只从控制面来, 对外不开 HTTP。
    void startServerLink();
    bool hubOnline() const;
    JZHubLink *hub() const { return m_hub; }

    // remote_ssh 的 host(节点名) -> 连接(名字为空或找不到返回 nullptr); 供工具与自检使用
    JZNodeLink *nodeLink(const std::string &name) const;
    // 节点状态(JSON 数组): /info、控制面 hello/心跳、管理台共用同一份口径
    Json::Value nodesJson() const;

    // 起 MCP 客户端: 按配置(mcp.servers)逐个**异步**连接外部 MCP 服务器, 连上后把
    // 远端工具登记进 agent(见 JZMcpClient / JZAgent::addMcp)。
    // 要在事件循环起来前调用(越早发起越好), 连接结果异步到达: 失败只记日志, 不影响启动;
    // 连接晚于首个任务则挂不上(JZAgent 只在 Inactive 允许改工具表), 只记一条警告。
    void startMcp();

    // 事件出口(任务层与管理台共用): 工作实例经 eventSink 汇总到 master, master 再上报 hub。
    void pushEvent(const std::string &type, const Json::Value &data);

    // 每个模型的上下文窗口(name -> token 数), 控制面 hello/心跳用
    Json::Value modelWindowsJson() const;

    // 进程内提交任务(测试/宿主): 返回本次任务对象; onReady 在 runTask 之前回调,
    // 调用方可在此直接接 task->agent() 的信号做监控。排队时返回 nullptr 并写 error。
    JZAgentCliTask *submitTaskForHost(const Json::Value &req,
                                      std::function<void(const Json::Value &)> respond,
                                      std::function<void(JZAgentCliTask *)> onReady,
                                      std::string &error);

    // 任务提交核心: hub / 宿主 API 共用; respond 在循环结束(成功/失败/取消)时回调一次,
    // 带回 {status, verify_rounds, agent_reply, last_verify_output, error?}。
    void submitTask(const Json::Value &req, std::function<void(const Json::Value &)> respond,
                    std::function<void(JZAgentCliTask *)> onReady = nullptr);

    // ---- 任务池(动态创建 + 空闲回收) ----
    //   HTTP / hub 提交时才创建 task; 任务结束标记空闲; 超过 keepAlive 且空闲超过
    //   idleRecycleSec 的 task 由定时扫描回收。queues 是同时活动任务数的上限。
    // 新建一个任务对象(不复用); wantRoot 是这条任务的工作目录(空 = m_config.rootDir),
    // wantModel 是这条任务选的模型(空 = m_config.model.name)。
    // 到 task.queues 上限时先丢掉已结束的对象; 还满就返回 nullptr 让调用方排队。
    // bot: 非空时按它的 dir/tools/model/persona 覆盖这条任务的配置(群聊派活用)
    JZAgentCliTask *acquireTask(const std::string &wantRoot, const std::string &wantModel,
                                const JZCliBotConfig *bot, std::string &error);
    // 任务请求里的 bot id(群里 @ 到的那个); 空/查不到 = 不覆盖
    const JZCliBotConfig *resolveBot(const Json::Value &req) const;
    // 任务结束: 从池里摘掉并 deleteLater(一次性对象)
    void releaseTask(JZAgentCliTask *task);
    // 任务请求里的 rootDir(网页上切换目录): 空 = 用配置; 不是目录则返回空并给 error
    std::string resolveRootDir(const Json::Value &req, std::string &error) const;
    // 任务请求里的 modelName(网页「模型」下拉): 空 = 用配置; 配了 llm.models 时只认名单内的名字
    std::string resolveModelName(const Json::Value &req, std::string &error) const;
    void recycleIdleTasks();

    // ---- 任务队列(task.queues) ----
    // 每个队列一个独立 JZAgent(独立会话/上下文), 队列内串行、队列间并发。
    Json::Value queuesJson() const;          // /info 用: [{queue, busy, round, taskId}]
    bool anyBusy() const;                    // 是否还有队列在跑(管理台/测试用)
    int pendingCount() const;                // 排队中的任务数
    int queueCount() const { return (int)m_tasks.size(); }

    // 生效的程序映射(即配置里传进来的那份), 供宿主打印/自检
    const std::map<std::string, std::string> &programPaths() const { return m_config.programPaths; }

protected:
    void onTaskReply(JZAgentCliTask* task, const std::string& text);
    void onTaskThinking(JZAgentCliTask* task, const std::string& text);
    void onTaskToolCall(JZAgentCliTask* task, const ToolCall& call);
    void onTaskToolResult(JZAgentCliTask* task, const ToolCallResult& result);
    void onTaskError(JZAgentCliTask* task,const std::string& err);
    void onTaskFinished(JZAgentCliTask *task);

    void setupAgent();
    std::string buildSystemPrompt() const;

    // ---- 任务队列 ----
    bool initWorkers(std::string &error);     // queues>1: 建"工作实例"(每个一套 JZAgent + 工具)
    void runTask(const Json::Value &req, std::function<void(const Json::Value &)> respond);  // 引擎本体
    void dispatchTo(JZAgentCliTask *task, const Json::Value &req, const std::string &taskId,
                    std::function<void(const Json::Value &)> respond);
    void pumpQueue();                         // 有队列空出来时派发排队任务
    int idleWorker() const;                   // 找一个空闲队列, 没有返回 -1
    void onWorkerEvent(int queue, const std::string &type, const Json::Value &data);
    void syncHubState();                            // 汇总所有队列的忙闲/当前任务并立即上报
    void cancelNodeExec(const void *owner);          // 只取消指定队列发起的远端命令

    // 一次 MCP 连接结束(成功/失败都到这儿): 就绪则把它挂进 agent(登记远端工具),
    // 失败/挂不上则记日志并销毁这个 client。index = 它在 m_config.mcpServers 里的位置
    // (用来回填 m_mcpStates)。末尾会调 finishMcpPending() 记账。
    void onMcpFinished(JZMcpClient *client, int index);
    // 一个 MCP 连接流程结束了: 未结束数 -1, 减到 0 表示"MCP 初始化完毕"(放行新任务)。
    void finishMcpPending();

    // ---- 长期记忆(跨任务) ----
    // 记忆文件全路径: 统一放在 <rootDir>/.jzagent/memory/ 下面;
    //   memory.file 只取末段文件名(空 = .agent_memory.md), 绝对路径也不再写到工作区外。
    std::string memoryFilePath() const;
    // 开工时注入任务消息的记忆头部(未启用/还没有记忆时返回空串)。注入与 memory read 同一份逻辑。
    std::string buildMemoryBlock() const;

    // 在线 hub 或 worker 的 eventSink 才需要生成详细过程事件。
    bool hasEventConsumer() const
    {
        return hubOnline() || (bool)m_eventSink;
    }

    // master: 取消全部排队与在跑任务; worker: 只取消自己。单任务取消走 cancelLocalTask,
    // 避免 q0 的 taskCancel 误停其他队列。
    bool cancelTask(const std::string &reason);
    bool cancelLocalTask(const std::string &reason);
    void resetHistory();

    // 控制面下发(由 JZHubLink 回调)
    void onHubTaskSubmit(const std::string &taskId, const Json::Value &body);
    void onHubTaskCancel(const std::string &taskId);
    void onHubReset(const std::string &scope);
    // 远端文件操作(管理台文件树): server 只给 op + JSON 参数, 在**本机**执行
    bool onHubFs(const std::string &op, const std::string &body, std::string &resBody,
                 int64_t &size, int64_t &mtime, bool &truncated, std::string &error);
    std::string nodesJsonString() const;

    JZCliConfig m_config;
    
    std::vector<JZNodeLink *> m_nodeLinks;    // 按 nodes[] 顺序(启动时建; 本对象所有)
    std::vector<JZCliMcpState> m_mcpStates;   // 每个 MCP server 的连接/挂载状态(见 startMcp)
    std::vector<JZMcpClient *> m_mcpClients;  // 已连上的 MCP: 任务对象动态创建时挂进它的 agent
    // MCP 初始化闸门: 配置里的 server **全部有结果**(连上 / 连不上)之前拒绝新任务 ——
    // 否则任务先跑起来, 稍后连上的远端工具就挂不进 agent 了(只能重启进程, 见 onMcpFinished)。
    bool m_mcpInitDone = true;   // 没配 MCP(或没启用)时恒为 true
    int m_mcpPending = 0;        // 还在连接中的 server 数(发起就失败的算已结束, 不计数)
    JZVirtualTerminal *m_terminal = nullptr;
    // 联网工具(web_search / web_fetch)共享的访问管理器 —— 代理只在它上面设一次。
    // 是本对象的子对象; 没挂网络工具时为空。
    JZNetworkAccessManager *m_netMan = nullptr;

    JZTimer *m_recycleTimer = nullptr;   // 空闲任务对象周期回收

    // 控制面(managed 模式): 到 server 的连接。standalone 下为空。
    JZHubLink *m_hub = nullptr;

    // ---- 任务队列(task.queues) ----
    std::vector<JZAgentCliTask *> m_tasks;       // [0] = this; 其余由 initWorkers() 建
    struct QueuedTask
    {
        Json::Value req;
        std::string taskId;
        std::string rootDir;      // 这条任务的工作目录(入队时已解析校验)
        std::string modelName;    // 这条任务选的模型(入队时已解析校验)
        std::string botId;        // 群聊 bot(空 = 普通任务); 出队时按它重新查配置

        std::function<void(const Json::Value &)> respond;
        std::function<void(JZAgentCliTask *)> onReady;   // 派发前回调, 供宿主接 agent 信号
    };
    // 任务对象是**一次性**的: 派发时新建, 回完包就销毁。m_tasks 里只有"正在跑"的。
    std::deque<QueuedTask> m_pending;          // 全忙时排队(FIFO 派发)
    std::string m_queueName = "q0";
    // worker -> master 的事件出口(带队列下标); master 自己为 null
    std::function<void(int, const std::string &, const Json::Value &)> m_eventSink;
    // 节点路由: worker 自己不连 node, 用 master 的那批连接(见 nodeLink())
    std::function<void(const void *)> m_nodeCancel;
    bool m_cancelling = false;                      // master 持有: 全局/单任务取消收尾期间禁止重入派发
    bool m_pumping = false;                         // master 持有: pumpQueue 重入闸(同步拒绝回调会再次调用)
    // 控制面任务 id(server 生成)。非空 = 当前任务是 server 派下来的,
    // 事件流与回包都按它带回 server; HTTP 任务为空。
    std::string m_currentTaskId;

};

#endif // !JZ_AGENT_CLI_H_
