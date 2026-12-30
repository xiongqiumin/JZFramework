// JZTaskService —— 任务域: 提交/取消/删除/查询 + 号池借还 + 同步回包 + 任务事件回流
//
// 从 JZAgentHttpServer 拆出来的"一条任务的一生":
//   submitTask(A2A SendMessage 的唯一入口) → 借号 → 落记录 → 经控制面下发 →
//   事件回流(SSE status_update) → 终态(结算/群聊回帖/给提交方回包)。
//
// 与其它域的边界:
//   · 任务**记录**在 JZAgentCliServer(cli 域): 这里是"谁来提交、给谁回包";
//   · 网页常连(/api/events)、任务 SSE 订阅在 StreamService;
//   · 群聊收尾(chatFinishRun / chatWakeParent)在 ChatService —— 终态时调它。
#ifndef JZ_TASK_SERVICE_H_
#define JZ_TASK_SERVICE_H_

#include <map>
#include <set>
#include <string>
#include <vector>

#include "JZServerModule.h"

class JZHttpRequest;
class JZHttpServerClient;
class JZTimer;

// ---------------------------------------------------------------------------
// JZChildSpec —— 一条"子任务"的完整规格: 把活交给**另一条任务链**去做, 结果异步回收。
//
// 两种子任务在同一条链路上跑, 差别只有回收方式(见 JZTaskService::submitChild):
//   · origin="verify"  评审子任务(Goal/LLM 验证): cli 的 goal agent 用它自己的上下文评测,
//     结论回喂主任务, 主任务终态时由 finishVerifyChild 兜底收尾; **复用**同一条记录。
//   · origin="chat"    bot 互派(call_bot): 群里 A 把活交给 B, B 终态后把回复回喂 A。
// 两者都要: 独立工作区(project)、独立上下文(contextId)、独立任务记录、终态回收。
// 以前是两套代码各写一遍(JZAgentCliServer 里建 verify 记录 / JZChatModule 里组派活 body),
// 现在统一成"调用方填 JZChildSpec -> submitChild -> 同一个 submitTask"。
// ---------------------------------------------------------------------------
struct JZChildSpec
{
    std::string parentTaskId;   // 父任务(必填): 记录挂它下面, 回收也按它找回
    std::string agentId;        // 目标 cli; 空 = 与父任务同一台(跨 cli 本来就支持)
    std::string origin;         // 子任务来源: "verify" / "chat"(进任务记录, 决定回收方式)
    std::string prompt;         // 子任务这一轮要说的话(= 它的用户消息)
    std::string contextId;      // 子任务上下文(空 = ctx-<taskId>, 独立于父任务)
    std::string rootDir;        // 独立工作区(空 = 用父任务的 project)
    std::string botKey;         // 子任务由哪个 bot 做(billing.botKey, 状态聚合/留痕用)
    std::string submitter;      // 记在谁头上(配额/计费; 空 = 父任务的提交人)
    std::string verifyMode;     // 非空 = 这是一条 Goal 验证任务(前端据此亮「验证中」)
    std::string contTaskId;     // 复用一条已有记录(群聊链: 同一个 bot 的 taskId 链接着说)
    long long lastMsgSeq = 0;   // 群里留痕那条系统消息的 seq(0 = 不记)
    bool wakeup = false;        // 终态时把子任务结果回喂父任务(走 recordContinue)
    bool reusable = false;      // 复用父任务同一条子任务记录(verify 用; 派活是一次性)
};

class JZTaskService : public JZServerModule
{
public:
    explicit JZTaskService(JZServerContext *ctx, JZAgentHttpServer *srv, JZObject *parent = nullptr);
    ~JZTaskService() override;

    // ---- 提交任务(唯一入口) ----
    //   waiter 非空 = 同步模式(调用方不要自己回包, 回包在 taskEnd/done 时发出)
    //   返回 http 状态码; 202 = 已接受(异步), >=400 = 失败(ack 里有 error)
    //   origin: "user" = 人主动下发(HTTP/管理台), "agent" = 内置 agent 的工具内部派活。
    int submitTask(const Json::Value &body, JZHttpServerClient *waiter, Json::Value &ack,
                   std::string &error, const std::string &origin = std::string("user"),
                   const std::string &parentTaskId = std::string(),
                   const std::string &acceptEncoding = std::string());
    // 供 server_* 工具调用: 与 POST /api/tasks 同一套逻辑, 但不等回包(waiter=nullptr)
    int submitTaskForTool(const Json::Value &body, Json::Value &ack, std::string &error);

    // ---- 子任务(唯一入口): 把一条任务交给另一条任务链去做 ----
    //   校验(父任务存在 / 归属正确 / 目标 bot 可用) → 组 submitTask 的 body → 下发。
    //   两种子任务共用这一条(见 JZChildSpec 的注释): verify 与 call_bot 只差 origin/wakeup。
    //   ack = A2A Task(含 id/contextId), 调用方据此回 cli 的 ack 包。
    //   extraBody: 调用方(chat 域)要补的字段(channelId / groupContext / bot / botConfig)。
    //     合并进 body 再下发 —— 子任务链路本身不该认识"群"这个概念。
    int submitChild(const JZChildSpec &spec, const Json::Value &extraBody,
                    Json::Value &ack, std::string &error);

    // ---- 快照(server_* 工具读; 不存在返回 null) ----
    Json::Value snapshotTask(const std::string &taskId) const;

    // ---- 路由处理器 ----
    void onApiTasks(JZHttpServerClient *client, const JZHttpRequest &req);
    // 控制台队列「插话」: 直接转 cli 的 addPendingRequest; cli 已结束则降级成普通「接着说」
    void onApiTaskInterject(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiTaskList(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiTaskDetail(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiTaskCancel(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiTaskDelete(JZHttpServerClient *client, const JZHttpRequest &req);
    // 系统提示词弹窗点"忽略上下文指纹": 直接清掉 ctx 存档里的 hash, 下次提交跳过校验
    void onApiTaskIgnoreContextHash(JZHttpServerClient *client, const JZHttpRequest &req);
    // 事件分页: ?id=&before=<offset> 往前翻(加载更多); ?id=&after=<seq> 往后增量
    void onApiTaskEvents(JZHttpServerClient *client, const JZHttpRequest &req);
    // A2A: 订阅一个 Task 的状态/产物事件(SSE, 终态自动关流)。网页已改用 /api/events,
    // 这个接口只为兼容外部调用方保留。
    void onApiTaskSubscribe(JZHttpServerClient *client, const JZHttpRequest &req);
    // A2A AgentCard(能力自述), 供管理台回答"这台 agent 能干什么"
    Json::Value agentCardJson(const std::string &agentId) const;
    void onApiAgentCard(JZHttpServerClient *client, const JZHttpRequest &req);
    // admin 排障: 任务 + ctx 全貌
    void onApiAdminDebugTask(JZHttpServerClient *client, const JZHttpRequest &req);
    // 当前会话实际使用的系统提示词: 从 ctx 存档里的 system 消息读
    void onApiAgentSystemPrompt(JZHttpServerClient *client, const JZHttpRequest &req);

    // ---- cli 域信号接进来(终态/事件): 门面 JZAgentHttpServer 按 kind 分发, 所以是 public ----
    void onCliTaskEvent(const std::string &taskId, const std::string &type,
                        const std::string &data, const Json::Value &evData);
    void onCliTaskEnd(const std::string &taskId, const Json::Value &result);
    void onCliTaskFailed(const std::string &taskId, const std::string &state,
                         const std::string &error);
    // cli 增量上下文未命中(缓存缺失/指纹不符): 补齐全量 context 重发一次
    void onHubContextMiss(const std::string &taskId);
    // 任务"无响应"巡检(5s 定时器驱动): 判超时/取消在 cli 类, 这里只做群聊单轮超时提示
    void reapStuckTasks();
    // agent 掉线: 把它名下所有挂起的同步请求回 502(记录状态写"结果未知")
    void failPendingTasksOf(const std::string &agentId, const std::string &error);
    // 子任务结束时父 bot 还在收尾: 重试队列(原先在 JZChatModule 里)
    void retryChildWakes();

private:
    // ---- 子任务内部 ----
    // 见 submitChild: 组 body 的那半在 submitChild 里, 这里只留回收用的两个。
    // 子任务终态回收: 把它的结果回喂父任务(幂等; 父 bot 正忙时进重试队列)
    void wakeParentOf(const std::string &childTaskId);

    // ---- SSE(任务订阅 + 保活) ----
    void removeTaskStream(JZHttpServerClient *client);
    void dropTaskStreams(const std::string &taskId);     // 记录已删: 推 deleted 后关流
    void finishTaskStreams(const std::string &taskId);   // 终态: 补完整快照后关流
    void broadcastTaskEvent(const std::string &taskId, const std::string &event,
                            const std::string &payload, int seq = 0);
    // 15s 一个注释帧: 长任务没有事件时代理/浏览器可能把空闲连接掐掉
    void sendStreamKeepalive();

private:
    // ---- 号池 ----
    // 任务下发前借号: 按任务要跑的模型挑一个可用号, 把端点/token/能力写进 cliBody["llm"]。
    // 返回 false = 池里没有可用号(带 error), 调用方直接拒这条任务(503)。
    bool injectTaskLlm(const std::string &taskId, Json::Value &cliBody, std::string &error);
    // 任务收尾结算: 用任务记录里的 state / billing 回填号池(成本、成功与否、换号信号)
    void settleTaskAccount(const std::string &taskId);
    // 任务没真正发出去(413/下发失败): 只退还租约, 不动号的状态
    void releaseTaskAccount(const std::string &taskId);

    // ---- 进程内状态 ----
    std::map<std::string, std::string> m_taskAccount;   // taskId -> 借到的账号代号(结算用)
    // 增量提交暂存的 cliBody(含借号结果): taskId -> body, cli 回 contextMiss 时补齐
    // 全量 context 重发; 任务终态/agent 掉线时清理。
    std::map<std::string, Json::Value> m_pendingIncremental;
    int m_taskSeq = 0;
    int m_childSeq = 0;          // 验证子任务 id 序号(submitChild 分配)
    // ---- 子任务回收(统一表, 取代原来分散的 chatWakeParent / finishVerifyChild 状态) ----
    // 已经回喂过父任务的子任务(幂等: 它可能先后收到 end/fail 两条终态)
    std::set<std::string> m_childWoken;
    // 子任务结束时父 bot 还在收尾/正忙: 记下 5s 巡检重试
    struct ChildWakeup
    {
        int tries = 0;
        long long nextMs = 0;
    };
    std::map<std::string, ChildWakeup> m_childWakes;   // childTaskId -> 待重试
    // 已发过"单轮超时提示"的任务(同一任务只提示一次)
    std::set<std::string> m_turnTimeoutNotified;
    // 这一轮是不是"被打断的": taskId -> interrupted(用户停止执行) / timeout(单轮超时总结)。
    // 收尾时写进消息的 status 列。不能只放在 ChatRun 里 —— 停止执行的 15s 兜底会先把 run
    // erase 掉, 之后的真终态还得靠这里认出"这条不是完整回复"。
    std::map<std::string, std::string> m_chatInterruptStatus;

    // GET /api/tasks/subscribe?id= 的订阅者: taskId -> 若干 SSE 连接
    std::map<std::string, std::vector<JZHttpServerClient *> > m_taskStreams;
    // ?slim=1 的网页订阅者: 首帧/终态帧只发瘦信号(id/state/eventSeq), 不发完整 Task 快照
    std::set<JZHttpServerClient *> m_slimStreams;
    JZTimer *m_streamTimer = nullptr;


};

#endif // JZ_TASK_SERVICE_H_