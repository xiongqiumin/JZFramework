#ifndef JZ_AGENT_HUB_LINK_H_
#define JZ_AGENT_HUB_LINK_H_

#include <functional>
#include <map>
#include <string>

#include "JZJson.h"
#include "jz_hub_protocol_pb.h"     // 控制面载荷结构
#include "JZAgentHubPacket.h"       // JZHubPackTaskStatusAck(TaskStatusHandler 的参数需要完整类型)
#include "JZNet/JZNetFileTrans.h"   // 文件同步通道(与任务控制面共用同一条 TCP)
#include "JZNet/JZNetPacket.h"      // JZNetPackPtr(onPacket 的入参)
#include "JZObject.h"

class JZNetClient;
class JZTimer;

// ---------------------------------------------------------------------------
// JZHubLink —— cli 侧到 agent_cli_server 的控制面连接(managed 模式)
//
// 角色: server 是 server(JZNetServer), cli 是 client(JZNetClient)。
//   - 出站连接 ⇒ 内网机器不用 frp、不用端口映射, server 也不要知道 cli 的地址;
//   - 握手口令(hubToken)只派生加密密钥(JZNet 不比对内容): 两端不一致的表现是"包解不开、
//     永远不上线", 写错时只能靠这里的状态/日志判断;
//   - 能不能上线由应用层 hello 定: hello 带上这台 cli 自己的 token, server 查注册表核对,
//     不通过就回 helloAck(ok=false, error 说明原因)并断开;
//   - 断线按 1/2/4/…/30s 退避重连, 重连后重新 hello(server 侧重建视图)。
//
// 任务上行/下行:
//   server -> cli: taskSubmit / taskCancel / reset
//   cli -> server: taskEvent / taskEnd / heartbeat
// 事件与回包的 JSON 与 SSE / POST /task 的取值完全一致(见 JZAgentHubPacket.h)。
// ---------------------------------------------------------------------------
class JZHubLink : public JZObject
{
public:
    struct Config
    {
        std::string agentId;      // server 侧登记的身份(空则用 agentName)
        std::string name;         // 展示名
        std::string version;
        std::string rootDir;
        std::string project;      // 项目名(一个 cli 一个 project)
        std::string modelName;
        int contextWindow = 0;        // 当前模型的上下文窗口(cli 从模型配置上报)
        std::map<std::string, int32_t> modelWindows;  // 各模型窗口
        std::string host;         // server 地址
        int port = 8090;
        // 控制面传输口令(与 server config 的 hub.token 一致): 只派生 ChaCha20 密钥, 空 = 明文。
        // 它是**所有 cli 共用的一份**, 不认身份。
        std::string hubToken;
        // 这台 cli 自己的接入 token(管理台「CLI」页注册时发的): 随 hello 上报, server 按
        // agentId 查注册表核对 —— 身份与凭据都在应用层。
        std::string token;
    };

    // server 下发任务的入口(taskId 由 server 生成, 回包时要带回)
    typedef std::function<void(const std::string &taskId, const jz_hub::TaskSubmitBody &body)> SubmitHandler;
    typedef std::function<void(const std::string &taskId)> TaskIdHandler;
    // 普通插队: 等当前这步(工具/回复)结束再作为 user 消息提交(Codex Queue 语义)。
    typedef std::function<void(const std::string &taskId, const std::string &text)> TaskInputHandler;
    // 打断: 立刻 abortRun + 禁工具 + 用 text 起收尾轮。语义打断与单轮超时共用, 只是提示词不同。
    typedef std::function<void(const std::string &taskId, const std::string &text)> TaskInterruptHandler;

    // 远端文件操作(管理台的文件树/目录选择器): server 只给 op + 强类型参数,
    // 由 cli 在**自己这台机器**上执行 —— 所以文件树看到的是目标 agent 的文件系统。
    // 结果按 op 二选一填 list / change; read 走 data(原始字节)。
    struct FsResult
    {
        bool ok = false;
        std::string error;
        jz_hub::FsListResult list;     // op=list
        jz_hub::FsChangeResult change; // op=create/rename/delete
        std::string data;              // op=read: 原始字节
        int64_t size = 0;              // read: 文件总大小
        int64_t mtime = 0;
        bool truncated = false;        // read: 只给了前一段(包上限)
    };
    typedef std::function<FsResult(const std::string &op, const jz_hub::FsReqBody &body,
                                   const JZByteArray &data)> FsHandler;
    void setFsHandler(FsHandler h) { m_onFs = std::move(h); }

    explicit JZHubLink(const Config &config, JZObject *parent = nullptr);
    ~JZHubLink() override;

    const Config &config() const { return m_config; }
    bool online() const { return m_online; }
    const std::string &lastError() const { return m_lastError; }
    int64_t lastAckServerTimeMs() const { return m_serverTimeMs; }

    // 节点清单。server 靠它显示"这台 cli 挂了哪些 node";
    // 每次 hello/心跳都重新取一次, 所以节点上下线不用额外包。
    void setNodesProvider(std::function<std::vector<jz_hub::NodeInfo>()> provider) { m_nodesProvider = std::move(provider); }

    // 远端节点清单(server 下发, 含 host/port/token): 定义真源在 server, cli 配置文件里没有 nodes[]。
    // 首次在 helloAck 之后, 之后后台改动会再推一次(整体替换语义)。
    typedef std::function<void(const std::vector<jz_hub::CliNode> &)> NodeConfigHandler;
    void setNodeConfigHandler(NodeConfigHandler h) { m_onNodes = std::move(h); }

    // 模型清单(端点 / token / 窗口): 定义真源在 server 的 config.json, cli 配置文件里没有 llm 段。
    // 首次在 helloAck 之后, 后台改模型配置会再推一次(整体替换语义)。
    typedef std::function<void(const jz_hub::LlmConfig &)> LlmConfigHandler;
    void setLlmConfigHandler(LlmConfigHandler h) { m_onLlm = std::move(h); }

    // 搜索源配置(按源组织的端点 + Basic Auth 鉴权): 定义真源在 server 的 config.json search 段。
    // 首次在 helloAck 之后, 后台改搜索配置会再推一次(整体替换语义)。
    typedef std::function<void(const jz_hub::SearchConfig &)> SearchConfigHandler;
    void setSearchConfigHandler(SearchConfigHandler h) { m_onSearch = std::move(h); }

    // bot 包(定义 + 落盘文件): 定义真源在 server 的 chat.db, cli 只是镜像。
    // 首次在 helloAck 之后, 之后后台新建/改动/部署 bot 会再推一次。
    typedef std::function<void(const std::vector<jz_hub::BotPackage> &)> BotConfigHandler;
    void setBotConfigHandler(BotConfigHandler h) { m_onBots = std::move(h); }

    // 控制台当前工作区(server 下发, 按用户区分): rootDir 空 = 该用户停止监视。
    // 宿主维护 userId -> rootDir 的多份监视, 一个用户切换不影响其他人。
    typedef std::function<void(const std::string &, const std::string &)> WorkspaceHandler;
    void setWorkspaceHandler(WorkspaceHandler h) { m_onWorkspace = std::move(h); }
    // 工作区文件变动合并上报(cli -> server), 带 userId 让 server 定向推给本人。
    // 失败/离线静默丢弃(本来就是尽力而为提示)。
    void sendWorkspaceFiles(const std::string &userId, const std::string &rootDir,
                            const std::vector<std::string> &paths,
                            const std::vector<std::string> &kinds);

    void setTaskSubmitHandler(SubmitHandler h) { m_onSubmit = std::move(h); }
    void setTaskCancelHandler(TaskIdHandler h) { m_onCancel = std::move(h); }
    void setTaskInputHandler(TaskInputHandler h) { m_onInput = std::move(h); }
    void setTaskInterruptHandler(TaskInterruptHandler h) { m_onInterrupt = std::move(h); }
    void setResetHandler(std::function<void(const std::string &scope)> h) { m_onReset = std::move(h); }
    void setStateHandler(std::function<void()> h) { m_onState = std::move(h); }

    void connectToServer();

    // 任务状态变化时调一次(心跳定时器会带着它上报)
    void setTaskState(bool busy, int round, const std::string &taskId);

    void sendTaskEvent(const std::string &taskId, const std::string &type,
                       const jz_hub::TaskEventData &data);
    void sendTaskEnd(const std::string &taskId, const jz_hub::TaskEndResult &result);
    void sendTaskInputMiss(const std::string &taskId, const std::string &text);
    void sendContextMiss(const std::string &taskId);

    // 文件同步通道: 与任务控制面共用同一条 TCP(文件包在 onPacket 里按 isFilePack 分流)。
    // 工具/宿主用它 pushFile/pullFile 等, 完成走 sigTaskFinished 信号。
    JZNetFileTrans *fileTrans() { return &m_fileTrans; }
    std::shared_ptr<JZNetFileTrans::RouteStore> routeStore() const
    {
        return m_fileTrans.routeStore();
    }

    // 群信息查询(cli -> server 请求-回包): bot 想知道当前群(群名/成员/最近记录/文件空间)时用。
    // 数据在 server 的聊天库, cli 拿不到, 所以走控制面问 server, 回包异步回调。
    // 承诺**恰好回调一次**: 正常回包 / 超时 / 连接断开, 三选一 —— 工具层靠它回包给模型,
    // 漏掉一次就是"整轮挂在这一格工具上"。
    typedef std::function<void(bool ok, const jz_hub::GroupInfo &info, const std::string &error)>
        GroupInfoHandler;
    bool requestGroupInfo(const std::string &channelId, GroupInfoHandler cb);

    // bot 派活(cli -> server 请求-回包): 群里的 bot 把任务交给同群另一个 bot。
    // 异步语义: server 受理(子任务已入队)就回包, 子任务结束后由 server 唤醒父 bot,
    // 不在这条连接上下发结果。同样承诺恰好回调一次(回包 / 超时 / 断开)。
    typedef std::function<void(bool ok, const std::string &taskId, const std::string &botName,
                               const std::string &error)>
        BotCallHandler;
    bool requestBotCall(const std::string &parentTaskId, const std::string &target,
                        const std::string &text, BotCallHandler cb);

    // 知识库查询(cli -> server 请求-回包): knowledge_search / knowledge_fetch 共用一条通道。
    // 知识库在 server 端(data/knowledge.db), cli 拿不到。同样承诺恰好回调一次。
    typedef std::function<void(bool ok, const jz_hub::KnowledgeResult &result,
                               const std::string &error)>
        KnowledgeHandler;
    bool requestKnowledge(const jz_hub::KnowledgeReq &req, KnowledgeHandler cb);

    // 为 Goal 验证申请独立子任务(cli -> server 请求-回包): server 分配 taskId/contextId 并建
    // origin=verify 的 TaskRecord; 之后 goal 的上下文/事件都以这个 taskId 上报, 落到独立 ctx。
    // 承诺恰好回调一次(回包 / 超时 / 断线)。
    typedef std::function<void(bool ok, const std::string &taskId,
                               const std::string &contextId, const std::string &error)>
        VerifyTaskHandler;
    bool requestVerifyTask(const std::string &parentTaskId, const std::string &prompt,
                           VerifyTaskHandler cb);

    // ---- 任务进度 / 中止(cli -> server 请求-回包; 前台 bot 的 task_status / task_cancel) ----
    // 任务记录与"在跑的 run"都在 server 侧, cli 自己看不到 —— 前台 bot(只路由)也要能
    // 回答"做到哪了""别做了"。同样承诺恰好回调一次(回包 / 超时 / 断线)。
    typedef std::function<void(bool ok, const JZHubPackTaskStatusAck &ack,
                               const std::string &error)>
        TaskStatusHandler;
    bool requestTaskStatus(const std::string &taskId, TaskStatusHandler cb);

    typedef std::function<void(bool ok, const std::string &mode, const std::string &error)>
        TaskCancelHandler;
    // mode: stop = 硬停这一轮(已产出正文仍落成消息); steer = 语义打断(不取消任务, 只收尾说明)。
    bool requestTaskCancel(const std::string &taskId, const std::string &mode,
                           const std::string &text, TaskCancelHandler cb);

    // 聊天记录查询(cli -> server 请求-回包; bot 的 chat_history 工具)。
    // bot 的上下文只装最近这一代(隔太久会自动起新一代), 更早的对话由它按需回查 ——
    // 数据在 server 的 chat.db, cli 拿不到。beforeMs<=0 = 从现在往前算; keyword 空 = 不过滤;
    // excludeBotId 非空 = 排除这个 bot 自己的回复。同样承诺恰好回调一次。
    typedef std::function<void(bool ok, const jz_hub::ChatHistoryResult &result,
                               const std::string &error)>
        ChatHistoryHandler;
    bool requestChatHistory(const std::string &channelId, long long beforeMs, int limit,
                            const std::string &keyword, const std::string &excludeBotId,
                            ChatHistoryHandler cb);

protected:
    // 异步提交前先预检: 超限不让 formatPacket 触发 FATAL, 直接断开让 cli 重连。
    bool sendPack(const JZNetPack *pack);
    void onConnected();
    void onDisconnected();
    void onPacket(JZNetPackPtr pack);
    void sendHello();
    void sendHeartbeat();
    void scheduleReconnect();
    // 常驻看护(每 2s): 没连上就重连, 退避由 scheduleReconnect 登记的时间戳兑现
    void ensureConnected();
    void notifyState();

    Config m_config;
    std::string m_agentId;      // 生效的 agentId(配置空则回落 agentName)

    // 文件同步复用同一条 TCP: setClient 在 connectToServer 里(重连会重建 m_client)。
    JZNetFileTrans m_fileTrans;
    JZNetClient *m_client = nullptr;
    JZTimer *m_heartbeat = nullptr;
    JZTimer *m_watchdog = nullptr;   // 连接看护, connectToServer 首次创建
    int m_retryMs = 1000;
    int64_t m_nextRetryMs = 0;       // 早于这个时间点不重连(退避)
    int64_t m_connectAtMs = 0;       // 本轮发起连接的时刻(给这次尝试留够时间)

    bool m_online = false;
    bool m_helloAcked = false;
    bool m_acceptTasks = true;
    std::string m_lastError;
    int64_t m_serverTimeMs = 0;

    bool m_busy = false;
    int m_round = 0;
    std::string m_taskId;

    std::map<std::string, GroupInfoHandler> m_groupInfoWaits;  // reqId -> 回调
    int m_groupInfoSeq = 0;

    std::map<std::string, BotCallHandler> m_botCallWaits;      // reqId -> 回调
    int m_botCallSeq = 0;

    std::map<std::string, KnowledgeHandler> m_knowledgeWaits;  // reqId -> 回调
    int m_knowledgeSeq = 0;

    std::map<std::string, VerifyTaskHandler> m_verifyTaskWaits;  // reqId -> 回调
    int m_verifyTaskSeq = 0;

    std::map<std::string, TaskStatusHandler> m_taskStatusWaits;  // reqId -> 回调
    int m_taskStatusSeq = 0;

    std::map<std::string, TaskCancelHandler> m_taskCancelWaits;  // reqId -> 回调
    int m_taskCancelSeq = 0;

    std::map<std::string, ChatHistoryHandler> m_chatHistoryWaits;  // reqId -> 回调
    int m_chatHistorySeq = 0;

    std::function<std::vector<jz_hub::NodeInfo>()> m_nodesProvider;
    NodeConfigHandler m_onNodes;
    LlmConfigHandler m_onLlm;
    SearchConfigHandler m_onSearch;
    BotConfigHandler m_onBots;
    WorkspaceHandler m_onWorkspace;
    SubmitHandler m_onSubmit;
    TaskIdHandler m_onCancel;
    TaskInputHandler m_onInput;
    TaskInterruptHandler m_onInterrupt;
    FsHandler m_onFs;
    std::function<void(const std::string &)> m_onReset;
    std::function<void()> m_onState;
};

#endif // !JZ_AGENT_HUB_LINK_H_
