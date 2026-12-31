// JZAgentHttpServer —— agent_cli 管理服务器(**门面**: 装配子模块 + 路由表)
//
// 这个类现在只做三件事:
//   1) init/start: 读配置、开库、把各子模块 new 出来并互相接线;
//   2) 路由表: 每条 URL 交给对应子模块的 onApi*(见 startHttp);
//   3) 对外的少量入口(spawnAgent / snapshot* / submitTaskForTool)转发给子模块。
//
// 业务全在子模块里(见各自的头文件):
//   JZAuthModule    会话解析 / /api/* 总闸 / 登录失败封禁
//   JZTaskService   提交任务(唯一入口) / 号池借还 / 任务事件与终态
//   JZAgentModule   本机 inproc agent 启停 / cli 接入注册表(agents.json) / 档案
//   JZFsModule      目录浏览与读写 / 远端文件转发 / 群文件空间 / group_info
//   JZKnowledgeModule  知识库(检索/取全文 + 入库/列表/删除)
//   JZStreamModule  网页常连(SSE)与各域事件的过滤推送
//   JZSiteModule    体验页(静态/动态/数据 API) + 404 与页面壳
//   JZChatModule    账号 / 协作空间 / 群聊 / 单聊 / 定时任务
//
// 子模块之间怎么互访: 从门面拿对方指针(m_srv->chat() / m_srv->stream() / ...)。
// 所以门面头文件要 include 全部子模块头 —— 这是**唯一**一处把它们凑齐的地方。
//
// 网页/API 都挂在 JZHttpServer 上; 端口由 config.http.* 控制。
// 内网穿透不在本进程里做: 需要时用独立的 jzfrps / jzfrpc 进程。
#ifndef JZ_AGENT_HTTP_SERVER_H_
#define JZ_AGENT_HTTP_SERVER_H_

#include <deque>
#include <map>
#include <mutex>
#include <string>

#include "JZAgentAuth.h"
#include "JZAgentChatStore.h"
#include "JZAgentCliServer.h"
#include "JZAgentModule.h"
#include "JZAuthModule.h"
#include "JZChatModule.h"
#include "JZFsModule.h"
#include "JZHttpServer.h"       // JZHttpReqTimer
#include "JZKnowledgeModule.h"
#include "JZObject.h"
#include "JZServerContext.h"
#include "JZSiteModule.h"
#include "JZSiteRuntime.h"
#include "JZStreamModule.h"
#include "JZTaskService.h"

class JZHttpServer;
class JZHttpRequest;
class JZHttpServerClient;

// ---------------------------------------------------------------------------
// JZAgentHttpServer —— agent_cli 管理服务器
//   1) 控制面(hub): 等 cli 主动连进来, 点名下发 A2A Task;
//   2) 管理一系列 JZAgentCli 实例: **源码引用**, 每台跑在本进程的一个独立线程上
//      (见 JZInprocCli), 可 启停/重启/看状态; `agents` 为空 = 只当纯 hub(不起任何 cli);
//   3) cli 的日志走本进程的 JZLog(Agent 模块, 落到 <logFile 目录>/Agent.log),
//      提供后台网页 + 管理 API 查询。
// ---------------------------------------------------------------------------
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

    // ---- 子模块访问器(子模块之间互访就用这些) ----
    JZServerContext *ctx() { return &m_sctx; }
    JZAuthModule *auth() const { return m_auth; }
    JZTaskService *task() const { return m_task; }
    JZAgentModule *agent() const { return m_agent; }
    JZFsModule *fs() const { return m_fs; }
    JZKnowledgeModule *knowledge() const { return m_knowledge; }
    JZStreamModule *stream() const { return m_stream; }
    JZSiteModule *site() const { return m_site; }
    JZChatModule *chat() const { return m_chatMod; }

    // ---- 对外的 agent 管理(网页/API/工具调用) ----
    bool spawnAgent(const std::string &name);   // 启动(已在跑则忽略)
    bool stopAgent(const std::string &name);    // 优雅停止
    bool restartAgent(const std::string &name); // 重启

    // ---- 给 server_* 工具用 ----
    Json::Value snapshotAgents() const;
    Json::Value snapshotTasks(const std::string &agentId, const std::string &state,
                              int limit) const;
    Json::Value snapshotTask(const std::string &taskId) const;   // 不存在返回 null
    // 运维视图: 进程整体健康(端口/在线数/任务分布/号池/常连/等待方)
    Json::Value snapshotStatus() const;
    // 运维视图: 正在跑的任务(非终态) + 已跑时长 + 距上次活动的空闲时长
    Json::Value snapshotRunningTasks(int limit) const;
    // 运维视图: 任务耗时与成本统计(窗口内; 按 state / agent / origin 分组 + 最慢 N 条)
    Json::Value snapshotTaskStats(const std::string &agentId, int64_t windowMs, int topN) const;
    // 运维视图: 各 /api/* 的耗时统计(与 /api/admin/stats 同形状; 不含 reset 语义)
    Json::Value snapshotApiStats(bool wantDetails, int detailLimit) const;
    // 供工具调用: 与 POST /api/tasks 同一套逻辑, 但不等回包(waiter=nullptr)
    int submitTaskForTool(const Json::Value &body, Json::Value &ack, std::string &error);

    // ---- 路由处理器(供 handler 子类调用, 需 public) ----
    void onApiStatus(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_agent->onApiStatus(client, req); }
    void onApiAgents(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_agent->onApiAgents(client, req); }
    void onApiAgentLogs(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_agent->onApiAgentLogs(client, req); }
    void onApiAgentAction(JZHttpServerClient *client, const JZHttpRequest &req,
                          const std::string &action)
    { m_agent->onApiAgentAction(client, req, action); }
    void onApiAgentDetail(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_agent->onApiAgentDetail(client, req); }
    void onApiAgentForget(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_agent->onApiAgentForget(client, req); }
    void onApiProjects(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_agent->onApiProjects(client, req); }

    void onApiTasks(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_task->onApiTasks(client, req); }
    void onApiTaskInterject(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_task->onApiTaskInterject(client, req); }
    void onApiTaskList(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_task->onApiTaskList(client, req); }
    void onApiTaskDetail(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_task->onApiTaskDetail(client, req); }
    void onApiTaskCancel(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_task->onApiTaskCancel(client, req); }
    void onApiTaskDelete(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_task->onApiTaskDelete(client, req); }
    void onApiTaskIgnoreContextHash(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_task->onApiTaskIgnoreContextHash(client, req); }
    void onApiTaskEvents(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_task->onApiTaskEvents(client, req); }
    void onApiTaskSubscribe(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_task->onApiTaskSubscribe(client, req); }
    void onApiAgentCard(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_task->onApiAgentCard(client, req); }
    void onApiAgentSystemPrompt(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_task->onApiAgentSystemPrompt(client, req); }
    void onApiAdminDebugTask(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_task->onApiAdminDebugTask(client, req); }

    void onApiFs(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onApiFs(client, req); }
    void onApiFsRaw(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onApiFsRaw(client, req); }
    void onApiFsUpload(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onApiFsUpload(client, req); }
    void onApiFsCreate(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onApiFsCreate(client, req); }
    void onApiFsRename(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onApiFsRename(client, req); }
    void onApiFsDelete(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onApiFsDelete(client, req); }
    void onApiFsOp(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onApiFsOp(client, req); }
    void onApiWorkspace(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onApiWorkspace(client, req); }
    void onApiSpaceFiles(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onApiSpaceFiles(client, req); }
    void onApiSpaceFileUpload(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onApiSpaceFileUpload(client, req); }
    void onApiSpaceFileMkdir(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onApiSpaceFileMkdir(client, req); }
    void onApiSpaceFileRename(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onApiSpaceFileRename(client, req); }
    void onApiSpaceFileDelete(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onApiSpaceFileDelete(client, req); }
    void onSpaceFile(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_fs->onSpaceFile(client, req); }

    // ---- 知识库 ----
    void onApiKnowledge(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_knowledge->onApiKnowledge(client, req); }
    void onApiKnowledgeSearch(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_knowledge->onApiKnowledgeSearch(client, req); }
    void onApiKnowledgeFetch(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_knowledge->onApiKnowledgeFetch(client, req); }
    void onApiKnowledgeAdd(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_knowledge->onApiKnowledgeAdd(client, req); }
    void onApiKnowledgeDelete(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_knowledge->onApiKnowledgeDelete(client, req); }

    void onApiEvents(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_stream->onApiEvents(client, req); }

    void servePage(JZHttpServerClient *client, const JZHttpRequest &req, const std::string &name)
    { m_site->servePage(client, req, name); }
    void onNotFound(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_site->onNotFound(client, req); }
    void onSiteFile(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_site->onSiteFile(client, req); }
    void onSiteApp(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_site->onSiteApp(client, req); }
    void onApiSiteData(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_site->onApiSiteData(client, req); }

    // ---- 账号 / 群聊 / 协作空间 ----
    void onApiAuthLogin(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAuthLogin(client, req); }
    void onApiAuthLogout(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAuthLogout(client, req); }
    void onApiAuthMe(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAuthMe(client, req); }
    void onApiAuthPassword(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAuthPassword(client, req); }
    void onApiAuthRegister(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAuthRegister(client, req); }
    void onApiUserSettings(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiUserSettings(client, req); }
    void onApiAdminUsers(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAdminUsers(client, req); }
    void onApiAdminInvites(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAdminInvites(client, req); }
    void onApiAdminUserUpdate(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAdminUserUpdate(client, req); }
    void onApiAdminSpaces(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAdminSpaces(client, req); }
    void onApiAdminSpaceDetail(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAdminSpaceDetail(client, req); }
    void onApiAdminSpaceMembers(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAdminSpaceMembers(client, req); }
    void onApiAdminBots(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAdminBots(client, req); }
    void onApiAdminClis(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAdminClis(client, req); }
    void onApiAdminBilling(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAdminBilling(client, req); }
    void onApiAdminChatContext(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAdminChatContext(client, req); }
    void onApiAdminChatHealth(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAdminChatHealth(client, req); }
    void onApiAdminSchedules(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiAdminSchedules(client, req); }
    void onApiChannels(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiChannels(client, req); }
    void onApiChannelUpdate(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiChannelUpdate(client, req); }
    void onApiChannelDelete(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiChannelDelete(client, req); }
    void onApiChannelsRead(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiChannelsRead(client, req); }
    void onApiMessages(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiMessages(client, req); }
    void onApiMessageDelete(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiMessageDelete(client, req); }
    void onApiSpaceMembersView(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiSpaceMembersView(client, req); }
    void onApiContacts(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiContacts(client, req); }
    void onApiUsersSearch(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiUsersSearch(client, req); }
    void onApiChatBotInterrupt(JZHttpServerClient *client, const JZHttpRequest &req)
    { m_chatMod->onApiChatBotInterrupt(client, req); }

    // API 耗时统计(admin /api/admin/stats): 框架 hook 每次请求回调一次, 带多步明细
    void noteApiTiming(const JZHttpReqTimer &timer);
    // 各 API 耗时统计(admin)
    void onApiAdminStats(JZHttpServerClient *client, const JZHttpRequest &req);

private:
    bool startHttp(std::string &error);

    // ---- 装配 ----
    void wireModules();                    // 建子模块 + 接 cliLink 信号 + 接线
    void onCliHello(uint64_t conn, const JZHubPackHello &hello);
    void handleAgentGone(const std::string &agentId, const std::string &reason);
    void reapTick();                       // 5s 巡检: 各域各扫自己那一份
    void onCliTaskEvent(const std::string &taskId, const std::string &type,
                        const std::string &data, const Json::Value &evData)
    { m_task->onCliTaskEvent(taskId, type, data, evData); }
    void onCliTaskEnd(const std::string &taskId, const Json::Value &result)
    { m_task->onCliTaskEnd(taskId, result); }
    void onCliTaskFailed(const std::string &taskId, const std::string &state,
                         const std::string &error)
    { m_task->onCliTaskFailed(taskId, state, error); }
    void onHubFsRes(const JZHubPackFsRes &res) { m_fs->onHubFsRes(res); }
    void onHubTaskInputMiss(const std::string &taskId, const std::string &text)
    { m_chatMod->onHubTaskInputMiss(taskId, text); }

    JZServerContext m_sctx;                // 子模块共享的状态包(config/库/号池/注册表)
    JZHttpServer *m_http = nullptr;
    JZTimer *m_reapTimer = nullptr;

    // init() 时读入的 PEM 内容(证书文件读不到就直接启动失败, 不静默降级成明文 HTTP)
    std::string m_httpCertPem;
    std::string m_httpKeyPem;

    // 子模块(所有权在这里; 构造顺序 = 依赖顺序, 见 wireModules 的注释)
    JZAuthModule *m_auth = nullptr;
    JZStreamModule *m_stream = nullptr;
    JZTaskService *m_task = nullptr;
    JZAgentModule *m_agent = nullptr;
    JZFsModule *m_fs = nullptr;
    JZKnowledgeModule *m_knowledge = nullptr;
    JZSiteModule *m_site = nullptr;
    JZChatModule *m_chatMod = nullptr;
    JZAgentChatStore *m_chat = nullptr;    // 见 m_sctx.chat(所有权也在门面)

    // API 耗时统计: key = 去掉 query 的路径, 只聚合数字, 不影响任何业务状态
    std::map<std::string, JZApiTimingStat> m_apiTiming;
    std::deque<JZApiRequestDetail> m_recentRequests;   // 最近 1000 条单次请求明细
    mutable std::mutex m_apiTimingMutex;   // mutable: snapshotApiStats() 是 const(只读快照也要上锁)
    int m_apiTimingDay = 0;         // 上次统计所属日期(yyyymmdd), 跨天清零
};

#endif // !JZ_AGENT_CLI_SERVER_H_