#ifndef JZ_AGENT_CLI_H_
#define JZ_AGENT_CLI_H_

#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <map>
#include <vector>

#include "JZAgentCliTask.h"
#include "JZContextCache.h"               // cli 侧会话上下文缓存(增量提交优化)
#include "JZCore/JZFileSystemWatcher.h"  // 控制台当前工作区的尽力而为变动提示
#include "JZHubLink.h"            // 控制面连接 + 文件操作结果结构
#include "jz_hub_protocol_pb.h"   // 节点清单结构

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
    bool init(const JZCliTaskConfig &config, std::string &error);

    // 远端节点清单(server 下发; 定义真源在 server, cli 配置文件里没有 nodes[])。
    // 整体替换语义: 参数全同的连接复用, 变了/没了的断开, 新的异步连上(断线自动重连)。
    // managed 模式由 JZHubLink 在 helloAck 之后/后台改动时回调; 空清单 = 纯本地执行。
    void applyNodeConfig(const std::vector<jz_hub::CliNode> &nodes);

    // 模型清单(server 下发; 定义真源在 server 的 config.json, cli 配置文件里没有 llm 段)。
    // 整体替换语义: 对之后拿到的任务生效, 正在跑的不动。
    void applyLlmConfig(const jz_hub::LlmConfig &llm);

    // 搜索源配置(server 下发; 定义真源在 server 的 config.json search 段)。
    // 整体替换语义: 对之后拿到的任务生效, 正在跑的不动。
    void applySearchConfig(const jz_hub::SearchConfig &search);

    // bot 包(定义 + 落盘文件): 定义真源在 server(chat.db bots 表), cli 只是镜像。
    // 收到就写 <rootDir>/<bot.dir>/{bot.json, .jzagent/skills/**}, 目录不存在就建;
    // **不删**清单外的旧目录(那是 bot 的工作区, 删不删是人的决定)。
    void applyBotConfig(const std::vector<jz_hub::BotPackage> &bots);

    // 某个用户控制台当前打开的工作区(server 下发): 启停 JZFileSystemWatcher, 变动合并上报。
    // ⚠ 同一台 cli 可同时有多个用户各看各的目录 —— 按 userId 区分, 一个用户切换不影响别人;
    //   只影响"看目录/推提示", 不改本进程配置/任务 rootDir。
    void applyWorkspace(const std::string &userId, const std::string &rootDir);

    // 起控制面: JZNetClient 连 server, 上报 hello/心跳, 收 taskSubmit/taskCancel/reset。
    // 必须在事件循环起来前调用; 未配置 server.host 时什么都不做。
    // 任务只从控制面来, 对外不开 HTTP。
    void startServerLink();
    bool hubOnline() const;
    JZHubLink *hub() const { return m_hub; }

    // remote_ssh 的 host(节点名) -> 连接(名字为空或找不到返回 nullptr); 供工具与自检使用
    JZNodeLink *nodeLink(const std::string &name) const;

    // 节点名 -> 它**实际上报的**工作目录(helloAck.rootDir)。节点没连上/还没回 ack 时返回空串。
    // env 工具的"可用节点"用它: 相对路径以节点的工作目录为基准, 只有实际上报的值才靠得住
    // (节点侧配置留空会回落到进程当前目录, 配置里那份可能与之不符)。
    std::string nodeRootDir(const std::string &name) const;

    // 起 MCP 客户端: 按配置(mcp.servers)逐个**异步**连接外部 MCP 服务器, 连上后把
    // 远端工具登记进 agent(见 JZMcpClient / JZAgent::addMcp)。
    // 要在事件循环起来前调用(越早发起越好), 连接结果异步到达: 失败只记日志, 不影响启动;
    // 连接晚于首个任务则挂不上(JZAgent 只在 Inactive 允许改工具表), 只记一条警告。
    void startMcp();

    // 进程内提交任务(测试/宿主): 返回本次任务对象; onReady 在 runTask 之前回调,
    // 调用方可在此直接接 task->agent() 的信号做监控。排队时返回 nullptr 并写 error。
    JZAgentCliTask *submitTaskForHost(const jz_hub::TaskSubmitBody &req,
                                      std::function<void(const jz_hub::TaskEndResult &)> respond,
                                      std::function<void(JZAgentCliTask *)> onReady,
                                      std::string &error);

    // 任务提交核心: hub / 宿主 API 共用; respond 在循环结束(成功/失败/取消)时回调一次,
    // 带回 TaskEndResult(status/verify_rounds/agent_reply/last_verify_output/error/...)。
    void submitTask(const jz_hub::TaskSubmitBody &req,
                    std::function<void(const jz_hub::TaskEndResult &)> respond,
                    std::function<void(JZAgentCliTask *)> onReady = nullptr);

    // ---- 任务池(动态创建 + 空闲回收) ----
    //   HTTP / hub 提交时才创建 task; 任务结束标记空闲; 超过 keepAlive 且空闲超过
    //   idleRecycleSec 的 task 由定时扫描回收。queues 是同时活动任务数的上限。
    // 新建一个任务对象(不复用); wantRoot 是这条任务的工作目录(空 = m_config.rootDir),
    // wantModel 是这条任务选的模型(空 = m_config.model.name)。
    // 到 task.queues 上限时先丢掉已结束的对象; 还满就返回 nullptr 让调用方排队。
    // bot: 非空时按它的 dir/tools/model/persona 覆盖这条任务的配置(群聊派活用)
    // llm: 本次任务的模型端点(server 从号池借号后随任务下发, 可空)。
    //      有它 = 端点/token/上下文/思考/图片能力都以它为准, cli 自己不用配任何凭据。
    JZAgentCliTask *acquireTask(const std::string &wantRoot, const std::string &wantModel,
                                const JZCliBotConfig *bot, const jz_hub::LlmModel *llm,
                                std::string &error);
    // 任务请求里的 bot: 先按 id 找本地配置; 本地没有则用 server 随任务下发的
    // req.botConfig(定义权威在 server 的 bots 表)。都没有 = 不覆盖, 按普通任务跑。
    bool resolveBot(const jz_hub::TaskSubmitBody &req, JZCliBotConfig &out) const;
    // 任务结束: 从池里摘掉并 deleteLater(一次性对象)
    void releaseTask(JZAgentCliTask *task);
    // 任务请求里的 rootDir(网页上切换目录): 空 = 用配置; 不是目录则返回空并给 error
    std::string resolveRootDir(const jz_hub::TaskSubmitBody &req, std::string &error) const;
    // 任务请求里的 modelName(网页「模型」下拉): 空 = 用配置; 配了 llm.models 时只认名单内的名字
    std::string resolveModelName(const jz_hub::TaskSubmitBody &req, std::string &error) const;
    void recycleIdleTasks();

    // ---- 任务队列(task.queues) ----
    // 每个队列一个独立 JZAgent(独立会话/上下文), 队列内串行、队列间并发。
    bool anyBusy() const;                    // 是否还有队列在跑(管理台/测试用)
    int pendingCount() const;                // 排队中的任务数
    int queueCount() const { return (int)m_tasks.size(); }

    // 生效的程序映射(即配置里传进来的那份), 供宿主打印/自检
    const std::map<std::string, std::string> &programPaths() const { return m_config.programPaths; }


protected:
    void onTaskFinished(JZAgentCliTask *task);

    void setupAgent();
    std::string buildSystemPrompt() const;

    // ---- 任务队列 ----
    void dispatchTo(JZAgentCliTask *task, const jz_hub::TaskSubmitBody &req,
                    const std::string &taskId,
                    std::function<void(const jz_hub::TaskEndResult &)> respond);
    void pumpQueue();                         // 有队列空出来时派发排队任务
    int idleWorker() const;                   // 找一个空闲队列, 没有返回 -1
    void syncHubState();                            // 汇总所有队列的忙闲/当前任务并立即上报
    void cancelNodeExec(const void *owner);          // 只取消指定队列发起的远端命令

    // 一次 MCP 连接结束(成功/失败都到这儿): 就绪则把它挂进 agent(登记远端工具),
    // 失败/挂不上则记日志并销毁这个 client。index = 它在 m_config.mcpServers 里的位置
    // (用来回填 m_mcpStates)。末尾会调 finishMcpPending() 记账。
    void onMcpFinished(JZMcpClient *client, int index);
    // 一个 MCP 连接流程结束了: 未结束数 -1, 减到 0 表示"MCP 初始化完毕"(放行新任务)。
    void finishMcpPending();

    // 记忆(全局 + 每日)在任务层: 见 JZAgentCliTask::memoryDir / buildMemoryBlock。

    // 只有挂了控制面(server)才需要生成详细过程事件: 事件唯一出口就是 hub。
    bool hasEventConsumer() const
    {
        return hubOnline();
    }

    // master: 取消全部排队与在跑任务; worker: 只取消自己。单任务取消走 cancelLocalTask,
    // 避免 q0 的 taskCancel 误停其他队列。
    bool cancelTask(const std::string &reason);
    bool cancelLocalTask(const std::string &reason);
    void resetHistory();

    // 控制面下发(由 JZHubLink 回调)
    void onHubTaskSubmit(const std::string &taskId, const jz_hub::TaskSubmitBody &body);
    void onHubTaskCancel(const std::string &taskId);
    void onHubReset(const std::string &scope);
    // 工作区文件变动: 监视线程经信号转主线程, 只入待发集合; 1s 合并 flush 一次。
    void onWorkspaceFileChanged(const std::string &path, const std::string &kind);
    void flushWorkspaceFiles();
    // 清空全部用户的工作区监视(控制面掉线时调: 没人收就别继续扫盘)
    void clearWorkspaceWatches();
    // 远端文件操作(管理台文件树): server 只给 op + 强类型参数, 在**本机**执行
    bool onHubFs(const std::string &op, const jz_hub::FsReqBody &body,
                 const JZByteArray &data, JZHubLink::FsResult &out);
    std::vector<jz_hub::NodeInfo> nodesStruct() const;

    JZCliTaskConfig m_config;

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

    // ---- 控制台工作区文件监视(尽力而为, 只做刷新提示) ----
    // server 下发的是"某用户当前工作区", 不是任务 rootDir; 多用户可同时监视不同目录。
    JZFileSystemWatcher m_fileWatcher;
    std::map<std::string, std::string> m_watchRoots;    // userId -> 归一后的绝对路径(空 none)
    std::set<std::string> m_activeWatches;              // 实际挂在 watcher 上的目录(多人共用同目录只挂一份)
    JZTimer *m_watchTimer = nullptr;                    // 1s 单次合并, 避免一次落盘刷一串包
    std::mutex m_watchMutex;                            // 信号可能来自监视线程
    // userId -> 相对路径 -> kind; 按用户分开, 上报时才能定向推给本人
    std::map<std::string, std::map<std::string, std::string>> m_pendingFiles;

    // 控制面: 到 server 的连接。未配置 server.host 时为空。
    JZHubLink *m_hub = nullptr;

    // cli 侧会话上下文缓存: 落 <exeDir>/data/context_cache, 与 server ctx bin 同格式。
    // 增量提交时先查它, 命中就省掉 server 全量读盘 + 大包下发; mtime 超 7 天清理。
    JZContextCache m_contextCache;
    JZTimer *m_ctxCacheTimer = nullptr;

    // ---- 任务队列(task.queues) ----
    std::vector<JZAgentCliTask *> m_tasks;       // [0] = this; 其余由 initWorkers() 建
    struct QueuedTask
    {
        jz_hub::TaskSubmitBody req;
        std::string taskId;
        std::string rootDir;      // 这条任务的工作目录(入队时已解析校验)
        std::string modelName;    // 这条任务选的模型(入队时已解析校验)
        // 群聊 bot 定义(入队时就按请求的 botConfig 解析好, 出队直接用)
        bool hasBot = false;
        JZCliBotConfig bot;

        std::function<void(const jz_hub::TaskEndResult &)> respond;
        std::function<void(JZAgentCliTask *)> onReady;   // 派发前回调, 供宿主接 agent 信号
    };
    // 任务对象是**一次性**的: 派发时新建, 回完包就销毁。m_tasks 里只有"正在跑"的。
    std::deque<QueuedTask> m_pending;          // 全忙时排队(FIFO 派发)
    std::string m_queueName = "q0";
    // 节点路由: worker 自己不连 node, 用 master 的那批连接(见 nodeLink())
    std::function<void(const void *)> m_nodeCancel;
    bool m_cancelling = false;                      // master 持有: 全局/单任务取消收尾期间禁止重入派发
    bool m_pumping = false;                         // master 持有: pumpQueue 重入闸(同步拒绝回调会再次调用)
    // 控制面任务 id(server 生成)。非空 = 当前任务是 server 派下来的,
    // 事件流与回包都按它带回 server; HTTP 任务为空。
    std::string m_currentTaskId;

};

#endif // !JZ_AGENT_CLI_H_
