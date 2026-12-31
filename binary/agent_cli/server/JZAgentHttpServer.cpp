// JZAgentHttpServer —— 门面: 装配子模块 + 路由表(见 JZAgentHttpServer.h)
#include "JZAgentHttpServer.h"

#include "JZAgentHubPacket.h"     // 控制面协议(cli <-> server)
#include "JZDateTime.h"          // currentMSecsSinceEpoch
#include "JZTaskService.h"        // JZChildSpec(setChildSubmitter 的回调参数)
#include "JZCliConfigIO.h"        // jzCliContextWindow(内置 agent 的上下文窗口)
#include "JZDir.h"                // mkpath(data 目录)
#include "JZHttpServer.h"        // JZHttpServer / JZHttpHandler
#include "JZHttpStaticFiles.h"   // JZHttpStaticFiles(管理台静态资源)
#include "JZHttpUtil.h"           // respondJson / readTextFile
#include "JZPlatform.h"           // applicationDirPath
#include "JZFileInfo.h"           // exists
#include "JZTimer.h"
#include "JZThreadPool.h"
#include "JZDebug.h"

#include <algorithm>
#include <fstream>
#include <sstream>

using namespace std;

// ---------------------------------------------------------------------------
// 路由处理器: 把 HTTP 请求转交给门面, 门面再转给子模块。
//
// 为什么还要这一层: JZHttpServer 的路由表收的是 JZHttpHandler*, 而业务方法在子模块上。
// 与其给每个子模块都注册一个"自带路由"的接口, 不如让门面统一持有 handler ——
// 路由表(下面 startHttp)与它转发的方法(JZAgentHttpServer.h 里那 60 个 inline)
// 挨在一起读, 一眼能看出"这条 URL 归谁"。
// ---------------------------------------------------------------------------
class ApiStatusHandler : public JZHttpHandler
{
public:
    explicit ApiStatusHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiStatus(c, r); }
private:
    JZAgentHttpServer *m_s;
};

class ApiAgentsHandler : public JZHttpHandler
{
public:
    explicit ApiAgentsHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiAgents(c, r); }
private:
    JZAgentHttpServer *m_s;
};

class ApiAgentLogsHandler : public JZHttpHandler
{
public:
    explicit ApiAgentLogsHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiAgentLogs(c, r); }
private:
    JZAgentHttpServer *m_s;
};

class ApiAgentActionHandler : public JZHttpHandler
{
public:
    ApiAgentActionHandler(JZAgentHttpServer *s, const string &a) : m_s(s), m_action(a) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override
    {
        m_s->onApiAgentAction(c, r, m_action);
    }
private:
    JZAgentHttpServer *m_s;
    string m_action;   // start / stop / restart
};

// 控制面: 提交任务(POST /api/tasks) / 取消任务(POST /api/tasks/cancel)
class ApiTasksHandler : public JZHttpHandler
{
public:
    explicit ApiTasksHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override
    {
        // 同一个路径两种方法: GET = 历史列表, POST = 新建任务
        if (r.methodString() == "GET")
            m_s->onApiTaskList(c, r);
        else
            m_s->onApiTasks(c, r);
    }
private:
    JZAgentHttpServer *m_s;
};

// 控制台队列「插话」(POST /api/tasks/interject)
class ApiTaskInterjectHandler : public JZHttpHandler
{
public:
    explicit ApiTaskInterjectHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override
    {
        m_s->onApiTaskInterject(c, r);
    }
private:
    JZAgentHttpServer *m_s;
};

class ApiTaskDetailHandler : public JZHttpHandler
{
public:
    explicit ApiTaskDetailHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiTaskDetail(c, r); }
private:
    JZAgentHttpServer *m_s;
};

class ApiTaskIgnoreContextHashHandler : public JZHttpHandler
{
public:
    explicit ApiTaskIgnoreContextHashHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override
    {
        m_s->onApiTaskIgnoreContextHash(c, r);
    }
private:
    JZAgentHttpServer *m_s;
};

// 往前翻事件页("加载更多")
class ApiTaskEventsHandler : public JZHttpHandler
{
public:
    explicit ApiTaskEventsHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiTaskEvents(c, r); }
private:
    JZAgentHttpServer *m_s;
};

class ApiAgentDetailHandler : public JZHttpHandler
{
public:
    explicit ApiAgentDetailHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiAgentDetail(c, r); }
private:
    JZAgentHttpServer *m_s;
};

class ApiAgentForgetHandler : public JZHttpHandler
{
public:
    explicit ApiAgentForgetHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiAgentForget(c, r); }
private:
    JZAgentHttpServer *m_s;
};

// 未知路径: /api/* 回 JSON 404, 其它回 404 页面 —— 单页只接管已知路由, 不把未知 URL 当 200 壳
class NotFoundHandler : public JZHttpHandler
{
public:
    explicit NotFoundHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onNotFound(c, r); }
private:
    JZAgentHttpServer *m_s;
};

// 静态页: 一个页面一个文件(server_web/<name>), 不再是一个页面塞所有东西
class PageHandler : public JZHttpHandler
{
public:
    PageHandler(JZAgentHttpServer *s, const std::string &file) : m_s(s), m_file(file) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->servePage(c, r, m_file); }
private:
    JZAgentHttpServer *m_s;
    std::string m_file;
};

// 其余 handler: 形状与上面完全一致, 用一个宏避免几十份复制粘贴
#define JZ_ROUTE_HANDLER(NAME, METHOD)                                             \
    class NAME : public JZHttpHandler                                              \
    {                                                                              \
    public:                                                                        \
        explicit NAME(JZAgentHttpServer *s) : m_s(s) {}                             \
        void handle(JZHttpServerClient *c, const JZHttpRequest &r) override        \
        {                                                                          \
            m_s->METHOD(c, r);                                                     \
        }                                                                          \
    private:                                                                       \
        JZAgentHttpServer *m_s;                                                    \
    };

JZ_ROUTE_HANDLER(ApiTaskCancelHandler, onApiTaskCancel)
JZ_ROUTE_HANDLER(ApiTaskDeleteHandler, onApiTaskDelete)
JZ_ROUTE_HANDLER(ApiTaskSubscribeHandler, onApiTaskSubscribe)
// 网页常连(下行): /api/events 一条推全部(任务事件 + agent 快照 + 删除通知)
JZ_ROUTE_HANDLER(ApiEventsHandler, onApiEvents)
JZ_ROUTE_HANDLER(ApiAgentCardHandler, onApiAgentCard)
JZ_ROUTE_HANDLER(ApiAgentSystemPromptHandler, onApiAgentSystemPrompt)
JZ_ROUTE_HANDLER(ApiFsHandler, onApiFs)
// 文件内容(原始字节): raw=下载, upload=上传
JZ_ROUTE_HANDLER(ApiFsRawHandler, onApiFsRaw)
JZ_ROUTE_HANDLER(ApiFsUploadHandler, onApiFsUpload)
JZ_ROUTE_HANDLER(ApiFsCreateHandler, onApiFsCreate)
JZ_ROUTE_HANDLER(ApiFsRenameHandler, onApiFsRename)
JZ_ROUTE_HANDLER(ApiFsDeleteHandler, onApiFsDelete)
JZ_ROUTE_HANDLER(ApiFsOpHandler, onApiFsOp)
// 知识库: 列表 / 检索 / 取全文 / 入库 / 删除
JZ_ROUTE_HANDLER(ApiKnowledgeHandler, onApiKnowledge)
JZ_ROUTE_HANDLER(ApiKnowledgeSearchHandler, onApiKnowledgeSearch)
JZ_ROUTE_HANDLER(ApiKnowledgeFetchHandler, onApiKnowledgeFetch)
JZ_ROUTE_HANDLER(ApiKnowledgeAddHandler, onApiKnowledgeAdd)
JZ_ROUTE_HANDLER(ApiKnowledgeDeleteHandler, onApiKnowledgeDelete)
// 主机视图: 一次拿全「每个 agent + 它用过的目录」
JZ_ROUTE_HANDLER(ApiProjectsHandler, onApiProjects)
// 当前用户的通用设置(GET 读 / POST 写)
JZ_ROUTE_HANDLER(ApiUserSettingsHandler, onApiUserSettings)
// 控制台切换工作区: POST {agentId, dir}, dir 为空 = 取消监视
JZ_ROUTE_HANDLER(ApiWorkspaceHandler, onApiWorkspace)
JZ_ROUTE_HANDLER(ApiAdminDebugTaskHandler, onApiAdminDebugTask)
JZ_ROUTE_HANDLER(ApiAdminStatsHandler, onApiAdminStats)

// ---- 账号 / 群聊 / 后台 ----
JZ_ROUTE_HANDLER(ApiAuthLoginHandler, onApiAuthLogin)
JZ_ROUTE_HANDLER(ApiAuthLogoutHandler, onApiAuthLogout)
JZ_ROUTE_HANDLER(ApiAuthMeHandler, onApiAuthMe)
JZ_ROUTE_HANDLER(ApiAuthPasswordHandler, onApiAuthPassword)
JZ_ROUTE_HANDLER(ApiAuthRegisterHandler, onApiAuthRegister)
JZ_ROUTE_HANDLER(ApiAdminInvitesHandler, onApiAdminInvites)
JZ_ROUTE_HANDLER(ApiAdminUsersHandler, onApiAdminUsers)
JZ_ROUTE_HANDLER(ApiAdminUserUpdateHandler, onApiAdminUserUpdate)
JZ_ROUTE_HANDLER(ApiAdminSpacesHandler, onApiAdminSpaces)
JZ_ROUTE_HANDLER(ApiAdminSpaceDetailHandler, onApiAdminSpaceDetail)
JZ_ROUTE_HANDLER(ApiAdminSpaceMembersHandler, onApiAdminSpaceMembers)
JZ_ROUTE_HANDLER(ApiAdminBotsHandler, onApiAdminBots)
JZ_ROUTE_HANDLER(ApiAdminClisHandler, onApiAdminClis)
JZ_ROUTE_HANDLER(ApiAdminBillingHandler, onApiAdminBilling)
JZ_ROUTE_HANDLER(ApiAdminChatContextHandler, onApiAdminChatContext)
JZ_ROUTE_HANDLER(ApiAdminChatHealthHandler, onApiAdminChatHealth)
JZ_ROUTE_HANDLER(ApiAdminSchedulesHandler, onApiAdminSchedules)
JZ_ROUTE_HANDLER(ApiChannelsHandler, onApiChannels)
JZ_ROUTE_HANDLER(ApiChannelsReadHandler, onApiChannelsRead)
JZ_ROUTE_HANDLER(ApiChannelUpdateHandler, onApiChannelUpdate)
JZ_ROUTE_HANDLER(ApiChannelDeleteHandler, onApiChannelDelete)
JZ_ROUTE_HANDLER(ApiMessagesHandler, onApiMessages)
JZ_ROUTE_HANDLER(ApiMessageDeleteHandler, onApiMessageDelete)
JZ_ROUTE_HANDLER(ApiSpaceMembersViewHandler, onApiSpaceMembersView)
JZ_ROUTE_HANDLER(ApiContactsHandler, onApiContacts)
JZ_ROUTE_HANDLER(ApiUsersSearchHandler, onApiUsersSearch)
JZ_ROUTE_HANDLER(ApiChatBotInterruptHandler, onApiChatBotInterrupt)
JZ_ROUTE_HANDLER(ApiSpaceFilesHandler, onApiSpaceFiles)
JZ_ROUTE_HANDLER(ApiSpaceFileUploadHandler, onApiSpaceFileUpload)
JZ_ROUTE_HANDLER(ApiSpaceFileMkdirHandler, onApiSpaceFileMkdir)
JZ_ROUTE_HANDLER(ApiSpaceFileRenameHandler, onApiSpaceFileRename)
JZ_ROUTE_HANDLER(ApiSpaceFileDeleteHandler, onApiSpaceFileDelete)
JZ_ROUTE_HANDLER(SiteFileHandler, onSiteFile)
JZ_ROUTE_HANDLER(SiteAppHandler, onSiteApp)
JZ_ROUTE_HANDLER(ApiSiteDataHandler, onApiSiteData)
JZ_ROUTE_HANDLER(SpaceFileHandler, onSpaceFile)

#undef JZ_ROUTE_HANDLER

// ---------------------------------------------------------------------------
// 目录
// ---------------------------------------------------------------------------
// 数据目录: 配置里的 dataDir(相对路径按 exeDir 展开) 或 <exeDir>/data
string JZServerContext::dataDir() const
{
    if (config.dataDir.empty())
        return JZPlatform::applicationDirPath() + "/data";
    const string &d = config.dataDir;
    const bool isAbs = d[0] == '/' || d[0] == '\\' || (d.size() > 1 && d[1] == ':');
    return isAbs ? d : JZPlatform::applicationDirPath() + "/" + d;
}

// 体验页根目录: 配置里的 sitesDir 或 <dataDir>/sites
string JZServerContext::sitesDir() const
{
    if (config.sitesDir.empty())
        return dataDir() + "/sites";
    const string &d = config.sitesDir;
    const bool isAbs = d[0] == '/' || d[0] == '\\' || (d.size() > 1 && d[1] == ':');
    return isAbs ? d : dataDir() + "/" + d;
}

// 管理台网页的落盘目录(<exeDir>/server_web); 页面 CSS/JS 也从这里读
string JZServerContext::dashboardDir() const
{
    return JZPlatform::applicationDirPath() + "/server_web";
}

// ===========================================================================
// JZAgentHttpServer
// ===========================================================================
JZAgentHttpServer::JZAgentHttpServer(JZObject *parent)
    : JZObject(parent)
{
}

JZAgentHttpServer::~JZAgentHttpServer()
{
    // 顺序要紧: 子模块可能还在往门面/彼此的回调里跑, 先拆它们再拆共享状态。
    delete m_chatMod;
    m_chatMod = nullptr;
    delete m_site;
    m_site = nullptr;
    delete m_fs;
    m_fs = nullptr;
    delete m_knowledge;
    m_knowledge = nullptr;
    delete m_agent;
    m_agent = nullptr;
    delete m_task;
    m_task = nullptr;
    delete m_stream;
    m_stream = nullptr;
    delete m_auth;
    m_auth = nullptr;
    delete m_chat;
    m_chat = nullptr;
}

bool JZAgentHttpServer::init(const JZCliServerConfig &config, string &error)
{
    m_sctx.config = config;
    m_sctx.startTime = JZDateTime::currentMSecsSinceEpoch();
    // 模型清单是 server 的: cli 配置文件里不再有 llm, 连上来之后由我们下发(唯一模型真源)
    m_sctx.llm = config.llm;
    // 搜索源配置是 server 的: cli 配置文件里不再有 searchUrl, 连上来之后由我们下发
    m_sctx.search = config.search;
    m_http = nullptr;   // startHttp 里建

    // 号池(可选): 配了就在启动时建起来。配错直接启动失败 —— 带病上线只会让每条任务都莫名失败。
    if (!config.poolAccounts.empty())
    {
        string poolError;
        if (!m_sctx.pool.setAccounts(config.poolAccounts, poolError))
        {
            error = "号池配置有误: " + poolError;
            return false;
        }
        if (!config.poolDefaultModel.empty())
            m_sctx.pool.setDefaultModel(config.poolDefaultModel);

        // 下发给 cli 的清单改成"号池里出现过的模型名"(端点取该模型的第一个号):
        // cli 靠它校验模型名/上下文窗口, 真正每次任务用的端点与 token 由借号随任务下发。
        m_sctx.llm.models.clear();
        const vector<JZPoolAccount> accs = m_sctx.pool.snapshot();
        for (size_t i = 0; i < accs.size(); ++i)
            for (size_t k = 0; k < accs[i].models.size(); ++k)
            {
                const JZPoolModel &pm = accs[i].models[k];
                bool dup = false;
                for (size_t x = 0; x < m_sctx.llm.models.size(); ++x)
                    if (m_sctx.llm.models[x].name == pm.name)
                    {
                        dup = true;
                        break;
                    }
                if (dup)
                    continue;
                jz_hub::LlmModel lm;
                lm.name = pm.name;
                lm.url = accs[i].url;
                lm.token = accs[i].token;
                lm.contextWindow = pm.contextWindow;
                lm.thinking = pm.thinking;
                lm.vision = pm.vision;
                lm.body = pm.body;
                m_sctx.llm.models.push_back(lm);
            }
        if (m_sctx.llm.selected.empty() || !m_sctx.pool.hasModel(m_sctx.llm.selected))
            m_sctx.llm.selected = m_sctx.pool.defaultModel();
    }

    // 数据目录: 空 = <exeDir>/data。任务库/群聊库/ctx/agents.json 全在它下面。
    // 任务库的数据目录由 JZAgentCliServer::loadTaskStore(dataDir()) 在 start() 时设。
    {
        JZDir dbDir;
        dbDir.mkpath(m_sctx.dataDir());
        m_chat = new JZAgentChatStore(m_sctx.dataDir());
        m_sctx.chat = m_chat;
        string chatError;
        if (!m_chat->open(chatError))
        {
            error = "群聊库打开失败(" + m_chat->dbFile() + "): " + chatError +
                    " —— 请先运行 tools/init_db.py 初始化";
            return false;
        }
        if (m_chat->countUsers() == 0)
            jzWarning() << "账号库为空: 先运行 tools/init_db.py 创建管理员, 否则无法登录";
    }

    // HTTPS 证书: 页面/API 默认走 TLS(只加密, 不认证客户端), 所以这里先把服务器证书读进内存。
    // 读不到直接失败(而不是退回明文 HTTP): 静默降级等于把"起停 agent + 下发任务"的执行权
    // 暴露成裸 HTTP, 现场根本看不出来。
    m_httpCertPem.clear();
    m_httpKeyPem.clear();
    if (m_sctx.config.http.sslEnabled)
    {
        if (!readTextFile(m_sctx.config.http.certFile, m_httpCertPem))
        {
            error = "HTTPS 已启用, 但读不到服务器证书: " + m_sctx.config.http.certFile;
            return false;
        }
        if (!readTextFile(m_sctx.config.http.keyFile, m_httpKeyPem))
        {
            error = "HTTPS 已启用, 但读不到服务器私钥: " + m_sctx.config.http.keyFile;
            return false;
        }
    }

    // 为每个 agent 配置登记实例。真正的 cli 线程由 spawnAgent 在 hub 起来之后再起
    // (cli 一启动就接管控制面, hub 没起会白报一轮连接失败)。
    wireModules();
    m_agent->registerAgentInstances();
    return true;
}

// ---------------------------------------------------------------------------
// 装配: 建子模块 + 接 cliLink 信号
//
// 构造顺序 = 依赖顺序(后面的模块可能在前面的模块里取指针, 但那是**调用时**才解引用,
// 所以真正的约束是: 所有模块都必须在任何回调发生之前建好 —— start() 里统一接线保证这点)。
// 所有权: 全部由门面持有, 析构时按依赖反序拆(见 ~JZAgentHttpServer)。
// ---------------------------------------------------------------------------
void JZAgentHttpServer::wireModules()
{
    m_auth = new JZAuthModule(&m_sctx, this, this);
    m_stream = new JZStreamModule(&m_sctx, this, this);
    m_task = new JZTaskService(&m_sctx, this, this);
    m_agent = new JZAgentModule(&m_sctx, this, this);
    m_fs = new JZFsModule(&m_sctx, this, this);
    m_knowledge = new JZKnowledgeModule(&m_sctx, this, this);
    m_site = new JZSiteModule(&m_sctx, this, this);
    m_chatMod = new JZChatModule(&m_sctx, this, this);

    // 知识库(可选): <dataDir>/knowledge.db, 与 chat.db / tasks.db 同域。
    // 打开失败只打 warning(内部已打), server 照常起 —— 知识库是可选的, 群聊/任务都不依赖它。
    {
        string kbError;
        m_knowledge->openStore(kbError);
    }

    m_sctx.cliLink = new JZAgentCliServer(this);
    m_sctx.cliLink = m_sctx.cliLink;

    // 接入凭据: 注册表就是 Agent 模块的 agents.json, 控制面在**应用层 hello** 时按 agentId
    // 问它要这台 cli 的 token。返回空 = 未注册/已停用 → hello 直接判失败并断开。
    m_sctx.cliLink->setCliTokenProvider([this](const std::string &cliId)
    {
        return m_agent->cliTokenFor(cliId);
    });
    // endpoints 表分配的全局路由 id(真源在 chat.db endpoints, 由 loadAgentStore 载入 known)。
    m_sctx.cliLink->setEndpointIdProvider([this](const std::string &agentId)
    {
        auto it = m_sctx.known.find(agentId);
        return it != m_sctx.known.end() ? it->second.id : 0;
    });
    // 远端节点清单的唯一真源在注册表(endpoints 表 / 后台「CLI」页): 控制面只问不存。
    m_sctx.cliLink->setNodeConfigProvider([this](const std::string &agentId)
    {
        std::vector<jz_hub::CliNode> nodes;
        auto it = m_sctx.known.find(agentId);
        if (it != m_sctx.known.end())
            nodes = it->second.nodes;
        return nodes;
    });
    // 模型清单: 真源在 server 的 config.json(llm 段), cli 配置文件里不再有 llm。
    m_sctx.cliLink->setLlmConfigProvider([this]() { return m_sctx.llm; });
    // 搜索源同理: 真源在 server 的 config.json(search 段), 端点与鉴权随 hello 下发。
    m_sctx.cliLink->setSearchConfigProvider([this]() { return m_sctx.search; });
    // bot 包同一条口径: 真源在 chat.db(bots 表), cli 只是镜像。
    m_sctx.cliLink->setBotConfigProvider([this](const std::string &agentId)
    {
        return m_chatMod->botPackagesFor(agentId);
    });
    // 子任务(verify / call_bot)的创建入口在 TaskService, cli 域只是把请求转过来 ——
    // 与 setBotRouteProvider 同一做法: cli 域不认识 http 域的子模块, 只存一个回调。
    m_sctx.cliLink->setChildSubmitter([this](const JZChildSpec &spec,
                                             const Json::Value &extraBody,
                                             Json::Value &ack, std::string &error)
    {
        return m_task->submitChild(spec, extraBody, ack, error);
    });
    // bot 路由(前台只做路由 / 委托后台)同理: 真源在 bots.route, cli 域只调不查库。
    m_sctx.cliLink->setBotRouteProvider([this](const std::string &botKey)
    {
        return m_chatMod->botRouteOf(botKey);
    });

    // ---- cli 域事件 -> 各子模块 ----
    // 只有一条信号(sigEvent): cli 域把所有"我做完了, 该你收尾了"都塞进 JZCliEvent 发过来,
    // 这里按 kind 分发给对应子模块。分发本身就是门面的活 —— 它是唯一知道"谁负责哪一块"的人。
    connect(&m_sctx.cliLink->sigEvent, this, [this](const JZCliEvent &ev)
    {
        switch (ev.kind)
        {
            case JZCliEvent::KindHello:
            {
                const JZHubPackHello *hello =
                    static_cast<const JZHubPackHello *>(ev.pack.get());
                if (hello)
                    onCliHello(ev.conn, *hello);
                break;
            }
            case JZCliEvent::KindAgentGone:
                handleAgentGone(ev.agentId, ev.reason);
                break;
            case JZCliEvent::KindTaskEvent:
                m_task->onCliTaskEvent(ev.taskId, ev.type, ev.data, ev.evData);
                break;
            case JZCliEvent::KindTaskEnd:
                m_task->onCliTaskEnd(ev.taskId, ev.result);
                break;
            case JZCliEvent::KindTaskFailed:
                m_task->onCliTaskFailed(ev.taskId, ev.state, ev.reason);
                break;
            case JZCliEvent::KindTaskInputMiss:
                m_chatMod->onHubTaskInputMiss(ev.taskId, ev.text);
                break;
            case JZCliEvent::KindContextMiss:
                m_task->onHubContextMiss(ev.taskId);
                break;
            case JZCliEvent::KindWorkspaceFiles:
            {
                Json::Value v(Json::objectValue);
                v["agentId"] = ev.agentId;
                v["dir"] = ev.rootDir;
                v["changes"] = ev.changes;
                // 按 userId 定向: 同一台 cli 上别人的工作区变动不会推到我的页面
                m_stream->broadcastPageEventToUser(ev.userId, "workspace_files", v);
                break;
            }
            case JZCliEvent::KindFsResult:
            {
                const JZHubPackFsRes *res = static_cast<const JZHubPackFsRes *>(ev.pack.get());
                if (res)
                    m_fs->onHubFsRes(*res);
                break;
            }
            case JZCliEvent::KindGroupInfoReq:
                m_fs->onCliGroupInfoReq(ev.conn, ev.reqId, ev.channelId);
                break;
            // 知识库查询(cli 的 knowledge_search / knowledge_fetch): 载荷整个包给出,
            // 字段在 jz_hub::KnowledgeReq 里(六七个), 不必在这里拆成基本类型再拼回去。
            case JZCliEvent::KindKnowledgeReq:
            {
                const JZHubPackKnowledgeReq *kb =
                    static_cast<const JZHubPackKnowledgeReq *>(ev.pack.get());
                if (kb)
                    m_knowledge->onCliKnowledgeReq(ev.conn, kb->reqId, kb->body);
                break;
            }
            case JZCliEvent::KindBotCallReq:
            {
                JZHubPackBotCallReq req;
                req.reqId = ev.reqId;
                req.parentTaskId = ev.parentTaskId;
                req.target = ev.target;
                req.text = ev.text;
                m_chatMod->onCliBotCallReq(ev.conn, req);
                break;
            }
            // 查当前任务的进度(task_status) / 中止当前一轮(task_cancel): 都由聊天模块回包
            // (子任务摘要、在跑的 run、群留痕都在它手上)。
            case JZCliEvent::KindTaskStatusReq:
                m_chatMod->onCliTaskStatusReq(ev.conn, ev.reqId, ev.taskId);
                break;
            case JZCliEvent::KindTaskCancelReq:
                m_chatMod->onCliTaskCancelReq(ev.conn, ev.reqId, ev.taskId, ev.type, ev.text);
                break;
            case JZCliEvent::KindChatHistoryReq:
                m_chatMod->onCliChatHistoryReq(ev.conn, ev.reqId, ev.channelId, ev.beforeMs,
                                               ev.limit, ev.keyword, ev.excludeBotId);
                break;
            default:
                break;      // KindNone / 以后加的 kind: 没人认领就先忽略
        }
    });
}

bool JZAgentHttpServer::start(string &error)
{
    // 注册表先载盘再开监听: 控制面收到 hello 时要问它要 token, 空表 = 谁都被拒。
    m_agent->loadAgentStore();
    if (!m_sctx.cliLink->startHub(m_sctx.config.hub.bind, m_sctx.config.hub.port,
                             m_sctx.config.hub.token, error))
        return false;

    // 5s 巡检(心跳回收/卡死任务/卡死 fs/鉴权过期/SSE 心跳): 与控制面一起起来
    m_reapTimer = new JZTimer(this);
    connect(&m_reapTimer->sigTimeout, this, [this]() { reapTick(); });
    m_reapTimer->start(5000);

    if (!startHttp(error))   // 后台网页 + 管理 API
        return false;

    m_agent->startEnabledAgents();
    return true;
}

// 5s 巡检: 每一域扫自己那一份(心跳回收/卡死任务/卡死 fs/鉴权过期/SSE 心跳/文件过期)
void JZAgentHttpServer::reapTick()
{
    m_sctx.cliLink->reapDeadConnections();     // 心跳超时的 agent(内部 emit sigAgentGone)
    m_task->reapStuckTasks();     // 群聊单轮超时提示
    m_chatMod->runDueSchedules(); // 定时任务到点触发(群聊 × bot, origin='schedule')
    m_fs->reapStuckFs();           // 远端文件操作卡住(agent 掉线/正在跑任务)不能把 HTTP 挂死
    m_knowledge->reapStuckWebFetches();   // 网页入库的抓取上下文不能一直挂着(客户端已断开)
    m_auth->pruneAuthFails();      // 鉴权失败记录(过期就丢, 别被扫描器撑大)
    m_chatMod->flushUserOfflineStates();  // 常连断开宽限期到点: 确认离线并推送
    // 单聊过期文件清理: 要遍历磁盘目录, 不值当 5s 一趟 —— 每小时一次足够
    // (TTL 是按天算的, 晚删一小时没人看得出)。
    {
        const int64_t nowTick = (int64_t)JZPlatform::getTickCountMs();
        if (nowTick - m_sctx.lastDmReapTick >= 3600 * 1000)
        {
            m_sctx.lastDmReapTick = nowTick;
            m_chatMod->reapDmFiles();
        }
    }
    // API 耗时统计(含分步)和最近 1000 条明细每天清零: 5s 巡检里比对日期, 跨天即清。
    // 首次巡检记下当天日期(不清空), 之后只在跨天时清, 避免每次重启误清新的一天。
    {
        const JZDateTime now = JZDateTime::currentDateTime();
        const int day = now.year() * 10000 + now.month() * 100 + now.day();
        if (m_apiTimingDay == 0)
            m_apiTimingDay = day;
        else if (day != m_apiTimingDay)
        {
            m_apiTimingDay = day;
            lock_guard<mutex> lock(m_apiTimingMutex);
            m_apiTiming.clear();
            m_recentRequests.clear();
            jzInfo() << "API 耗时统计已按天清零";
        }
    }
    // 顺便当 SSE 心跳: 网页靠"20s 收不到任何帧"判断下行断了(前端 EVT_LAST)
    m_stream->sendKeepalive();
    m_stream->broadcastAgentEvent();
    // 主机在线/工作目录随任务变化: 页面不再 15s 轮询 /api/projects
    m_agent->broadcastProjectsEvent();
}

// ---------------------------------------------------------------------------
// cli 信号收尾
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onCliHello(uint64_t conn, const JZHubPackHello &hello)
{
    JZCliServerOnlineAgent *agent = m_sctx.cliLink->agentOf(conn);
    if (!agent)
        return;

    // 更新注册表里的那一条(离线后列表仍然认得出这台)。
    // ⚠ 只更新、不新建: 表里没有的 cli 在 hello 校验时就被拒了, 不存在"见过就记一条"。
    JZKnownAgent known;
    known.agentId = agent->agentId;
    known.name = agent->name;
    known.version = agent->version;
    known.rootDir = agent->rootDir;
    known.project = agent->project;
    known.modelName = agent->modelName;
    known.modelWindows = agent->modelWindows;   // 离线时控制台的模型下拉靠这份
    known.lastSeen = JZDateTime::currentMSecsSinceEpoch();
    m_agent->touchKnown(known);
    m_stream->broadcastAgentEvent();    // 网页常连: 立刻推一份 agent 列表
    // bot 上线: 群成员列表里的"离线"要跟着变(所有空间都受影响, 逐个推)
    if (m_sctx.chat)
    {
        vector<JZChatSpace> sps = m_sctx.chat->listSpaces();
        for (auto &sp : sps)
            m_chatMod->chatPushBotStates(sp.id);
    }
}

// agent 掉线收尾(三条来路: socket 断开 / 心跳超时 / 同 agentId 新连接顶替):
// 连接表已由 cli 通信类清理并 emit sigAgentGone, 这里只做业务收尾。
void JZAgentHttpServer::handleAgentGone(const string &agentId, const string &reason)
{
    jzWarning().noquote().nospace() << "cli 掉线: " << agentId << " (" << reason << ")";
    m_task->failPendingTasksOf(agentId, "agent " + agentId + " " + reason + ", 任务结果未知");

    // 还在非终态(异步模式没有提交方在等)的任务也要标死: 否则历史里会永远停在 working
    vector<string> running;
    for (const auto &kv : m_sctx.cliLink->tasks())
        if (kv.second.agentId == agentId && kv.second.state != "TASK_STATE_COMPLETED" &&
            kv.second.state != "TASK_STATE_FAILED" && kv.second.state != "TASK_STATE_CANCELED" &&
            kv.second.state != "TASK_STATE_REJECTED" && kv.second.state != "TASK_STATE_UNSPECIFIED")
            running.push_back(kv.first);
    for (const auto &id : running)
        m_sctx.cliLink->recordFail(id, "TASK_STATE_UNSPECIFIED",
                                   "agent " + agentId + " " + reason + ", 结果未知");

    m_stream->broadcastAgentEvent();    // 网页常连: 立刻推一份 agent 列表
    // bot 掉线: 成员列表里这批 bot 全部转"离线"(它的 run 也已被上面 recordFail 判死)
    if (m_sctx.chat)
    {
        vector<JZChatSpace> sps = m_sctx.chat->listSpaces();
        for (auto &sp : sps)
            m_chatMod->chatPushBotStates(sp.id);
    }
}

// ---------------------------------------------------------------------------
// API 耗时统计
// ---------------------------------------------------------------------------
void JZAgentHttpServer::noteApiTiming(const JZHttpReqTimer &timer)
{
    // query 不能进 key(带 taskId/token 会把同一接口拆成无数条, 还可能泄密)
    const string path = timer.uri().substr(0, timer.uri().find('?'));
    if (path.compare(0, 5, "/api/") != 0)
        return;
    int64_t ms = timer.totalMs();
    if (ms < 0)
        ms = 0;
    lock_guard<mutex> lock(m_apiTimingMutex);
    JZApiTimingStat &s = m_apiTiming[path];
    ++s.count;
    s.totalMs += ms;
    s.lastMs = ms;
    if (ms > s.maxMs)
        s.maxMs = ms;
    s.lastSteps = timer.stepsSummary();
    for (const auto &st : timer.steps())
    {
        JZApiStepStat &ss = s.steps[st.name];
        ++ss.count;
        ss.totalMs += st.ms;
        if (st.ms > ss.maxMs)
            ss.maxMs = st.ms;
    }

    // 单次请求明细: 保留最近 1000 条(环形淘汰最老的), 供排障/耗时分析
    JZApiRequestDetail d;
    d.at = (int64_t)JZDateTime::currentMSecsSinceEpoch();
    d.api = path;
    d.totalMs = ms;
    for (const auto &st : timer.steps())
        d.steps.push_back({st.name, st.ms});
    m_recentRequests.push_back(std::move(d));
    if (m_recentRequests.size() > 1000)
        m_recentRequests.pop_front();
}

void JZAgentHttpServer::onApiAdminStats(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!m_auth->adminGuard(client, req))
        return;

    const bool wantDetails = req.queryParam("details") == "1";
    int detailLimit = atoi(req.queryParam("limit").c_str());
    if (detailLimit <= 0 || detailLimit > 1000)
        detailLimit = 1000;
    // 聚合/出参与 server_api_stats 工具同一份实现(唯一处写 JSON 形状, 免得两处漂移)
    Json::Value out = snapshotApiStats(wantDetails, detailLimit);
    // reset 是 HTTP 独有的副作用(管理台「清零」按钮): 工具侧不提供, 只读
    if (req.queryParam("reset") == "1")
    {
        lock_guard<mutex> lock(m_apiTimingMutex);
        m_apiTiming.clear();
        m_recentRequests.clear();
    }
    respondJson(client, req, 200, out);
}

// ---------------------------------------------------------------------------
// 对外的少量入口(server_* 工具 / 网页)
// ---------------------------------------------------------------------------
Json::Value JZAgentHttpServer::snapshotAgents() const
{
    return m_sctx.cliLink ? m_sctx.cliLink->onlineAgentsJson() : Json::Value(Json::arrayValue);
}

Json::Value JZAgentHttpServer::snapshotTasks(const std::string &agentId,
                                             const std::string &state, int limit) const
{
    return m_sctx.cliLink ? m_sctx.cliLink->tasksJson(agentId, state, limit)
                          : Json::Value(Json::arrayValue);
}

Json::Value JZAgentHttpServer::snapshotTask(const std::string &taskId) const
{
    return m_task ? m_task->snapshotTask(taskId) : Json::Value(Json::nullValue);
}

// ---------------------------------------------------------------------------
// 运维快照(server_* 工具读): 只读现成状态, 不改任何业务字段
// ---------------------------------------------------------------------------

// 任务状态是否还"在跑"(与 cli 域的 isWorkingState 同口径)
static bool jzSnapshotIsWorking(const std::string &s)
{
    return s == "TASK_STATE_SUBMITTED" || s == "TASK_STATE_WORKING" ||
           s == "TASK_STATE_INPUT_REQUIRED" || s == "TASK_STATE_AUTH_REQUIRED";
}

// 文本截断(UTF-8 安全): 只给运维摘要用, 不能把多字节字符切坏
static std::string jzSnapshotClip(const std::string &s, size_t maxBytes)
{
    if (s.size() <= maxBytes)
        return s;
    std::string out = s.substr(0, maxBytes);
    while (!out.empty() && ((unsigned char)out.back() & 0xC0) == 0x80)
        out.pop_back();
    return out + "…";
}

Json::Value JZAgentHttpServer::snapshotStatus() const
{
    const int64_t now = (int64_t)JZDateTime::currentMSecsSinceEpoch();
    Json::Value out(Json::objectValue);

    out["uptimeMs"] = (Json::Int64)(now - m_sctx.startTime);
    out["serverTimeMs"] = (Json::Int64)now;
    out["dataDir"] = m_sctx.dataDir();

    // ---- 端口 ----
    Json::Value port(Json::objectValue);
    port["httpBind"] = m_sctx.config.http.bind;
    port["httpPort"] = m_sctx.config.http.port;
    port["httpScheme"] = m_sctx.config.http.sslEnabled ? "https" : "http";
    port["httpListening"] = (m_http != nullptr) && m_http->isListening();
    port["hubBind"] = m_sctx.config.hub.bind;
    port["hubPort"] = m_sctx.config.hub.port;
    port["hubListening"] = m_sctx.cliLink && m_sctx.cliLink->isListening();
    port["hubHasToken"] = !m_sctx.config.hub.token.empty();
    out["listen"] = port;

    // ---- agent: 本机实例 / 在线 / 档案 ----
    out["inprocAgents"] = m_agent ? m_agent->agentInstancesJson() : Json::Value(Json::arrayValue);
    const Json::Value online = snapshotAgents();
    out["onlineAgents"] = (Json::Int)(online.isArray() ? online.size() : 0);
    out["online"] = online;
    if (m_agent)
    {
        const Json::Value known = m_agent->knownAgentsJson();
        out["knownAgents"] = (Json::Int)(known.isArray() ? known.size() : 0);
    }

    // ---- 任务: 总数 / 非终态数 / 按状态分布 ----
    Json::Value byState(Json::objectValue);
    Json::Value byAgent(Json::objectValue);
    int total = 0, running = 0;
    if (m_sctx.cliLink)
    {
        for (const auto &kv : m_sctx.cliLink->tasks())
        {
            const JZAgentCliServer::TaskRecord &r = kv.second;
            ++total;
            const std::string st = r.state.empty() ? std::string("TASK_STATE_UNSPECIFIED") : r.state;
            byState[st] = byState.get(st, 0).asInt() + 1;
            const std::string ag = r.agentId.empty() ? std::string("(unknown)") : r.agentId;
            byAgent[ag] = byAgent.get(ag, 0).asInt() + 1;
            if (jzSnapshotIsWorking(r.state))
                ++running;
        }
    }
    Json::Value tasks(Json::objectValue);
    tasks["total"] = total;
    tasks["running"] = running;
    tasks["byState"] = byState;
    tasks["byAgent"] = byAgent;
    out["tasks"] = tasks;

    // ---- 号池(不输出 token) ----
    {
        const std::vector<JZPoolAccount> accs = m_sctx.pool.snapshot();
        const std::map<std::string, int> inflight = m_sctx.pool.inflightSnapshot();
        Json::Value pool(Json::objectValue);
        pool["enabled"] = !accs.empty();
        pool["defaultModel"] = m_sctx.pool.defaultModel();
        pool["maxInflightPerAccount"] = m_sctx.config.poolMaxInflight;
        Json::Value arr(Json::arrayValue);
        int totalInflight = 0;
        for (const JZPoolAccount &a : accs)
        {
            Json::Value one(Json::objectValue);
            one["name"] = a.name;
            one["provider"] = a.provider;
            one["status"] = a.status.empty() ? std::string("active") : a.status;
            one["priority"] = a.priority;
            const std::map<std::string, int>::const_iterator ii = inflight.find(a.name);
            const int iff = (ii == inflight.end()) ? 0 : ii->second;
            one["inflight"] = iff;
            totalInflight += iff;
            one["coolingSeconds"] = a.coolUntilMs > now ? (Json::Int64)((a.coolUntilMs - now + 999) / 1000)
                                                        : (Json::Int64)0;
            one["usedDaily"] = a.usedDaily;
            one["quotaDaily"] = a.quotaDaily;
            one["usedMonthly"] = a.usedMonthly;
            one["quotaMonthly"] = a.quotaMonthly;
            one["totalRequests"] = a.totalRequests;
            one["failedRequests"] = a.failedRequests;
            one["totalCost"] = a.totalCost;
            if (!a.lastError.empty())
                one["lastError"] = jzSnapshotClip(a.lastError, 300);
            Json::Value models(Json::arrayValue);
            for (const JZPoolModel &pm : a.models)
                models.append(pm.name);
            one["models"] = models;
            arr.append(one);
        }
        pool["accounts"] = arr;
        pool["totalInflight"] = totalInflight;
        out["pool"] = pool;
    }

    // ---- 下行常连(网页 SSE) / 同步等待方 ----
    out["pageStreams"] = m_stream ? (Json::Int)m_stream->pageStreams().size() : (Json::Int)0;
    out["taskWaiters"] = (Json::Int)m_sctx.taskWaiters.size();

    // ---- 配置要点(排障先看这几项) ----
    Json::Value cfg(Json::objectValue);
    cfg["chatMemberDailyQuota"] = m_sctx.config.http.chatMemberDailyQuota;
    cfg["chatTurnTimeoutMs"] = m_sctx.config.http.chatTurnTimeoutMs;
    cfg["chatContextFreshHours"] = m_sctx.config.http.chatContextFreshHours;
    cfg["trustProxy"] = m_sctx.config.http.trustProxy;
    cfg["siteEnabled"] = m_sctx.config.site.enabled;
    out["config"] = cfg;
    return out;
}

Json::Value JZAgentHttpServer::snapshotRunningTasks(int limit) const
{
    const int64_t now = (int64_t)JZDateTime::currentMSecsSinceEpoch();
    Json::Value arr(Json::arrayValue);
    if (!m_sctx.cliLink)
        return arr;
    if (limit <= 0 || limit > 200)
        limit = 50;

    // cli 的 m_taskOrder 是"创建顺序", 这里要在跑的: 全量扫(最多 500 条, 内存里很轻),
    // 按"已跑时长"倒序 —— 最久的在最前面, 那才是运维要找的。
    std::vector<std::pair<int64_t, Json::Value> > picked;
    for (const auto &kv : m_sctx.cliLink->tasks())
    {
        const JZAgentCliServer::TaskRecord &r = kv.second;
        if (!jzSnapshotIsWorking(r.state))
            continue;
        Json::Value one(Json::objectValue);
        one["taskId"] = r.taskId;
        one["agentId"] = r.agentId;
        one["state"] = r.state;
        one["origin"] = r.origin.empty() ? std::string("user") : r.origin;
        one["contextId"] = r.contextId;
        one["project"] = r.project;
        one["round"] = r.round;
        one["rounds"] = r.rounds;
        one["eventSeq"] = r.eventSeq;
        one["lastEventType"] = r.lastEventType;
        one["startMs"] = (Json::Int64)r.startMs;
        one["elapsedMs"] = r.startMs > 0 ? (Json::Int64)(now - r.startMs) : (Json::Int64)0;
        const int64_t lastAct = r.statusMs ? r.statusMs : (r.openAt ? r.openAt : r.startMs);
        one["idleMs"] = lastAct > 0 ? (Json::Int64)(now - lastAct) : (Json::Int64)0;
        if (!r.parentTaskId.empty())
            one["parentTaskId"] = r.parentTaskId;
        if (!r.verifyMode.empty())
            one["verifyMode"] = r.verifyMode;
        if (!r.modelName.empty())
            one["modelName"] = r.modelName;
        if (!r.accountName.empty())
            one["account"] = r.accountName;
        if (!r.prompt.empty())
            one["prompt"] = jzSnapshotClip(r.prompt, 200);
        picked.push_back(std::make_pair(one["elapsedMs"].asInt64(), one));
    }
    std::sort(picked.begin(), picked.end(),
              [](const std::pair<int64_t, Json::Value> &a,
                 const std::pair<int64_t, Json::Value> &b) { return a.first > b.first; });
    for (size_t i = 0; i < picked.size() && (int)i < limit; ++i)
        arr.append(picked[i].second);
    return arr;
}

Json::Value JZAgentHttpServer::snapshotTaskStats(const std::string &agentId,
                                                 int64_t windowMs, int topN) const
{
    const int64_t now = (int64_t)JZDateTime::currentMSecsSinceEpoch();
    if (windowMs <= 0)
        windowMs = 24LL * 3600 * 1000;
    if (topN <= 0 || topN > 50)
        topN = 10;

    struct Agg
    {
        int count = 0;
        int64_t totalMs = 0, maxMs = 0;
        std::vector<int64_t> durs;   // 算 p50/p90(样本量小, 直接排序)
        double cost = 0;
        int64_t prompt = 0, cached = 0, completion = 0;
        int failed = 0;
    };
    auto add = [](Agg &a, int64_t ms, const Json::Value &billing, bool failed)
    {
        ++a.count;
        a.totalMs += ms;
        if (ms > a.maxMs)
            a.maxMs = ms;
        a.durs.push_back(ms);
        if (failed)
            ++a.failed;
        if (billing.isObject())
        {
            a.cost += billing.get("cost", 0.0).asDouble();
            a.prompt += billing.get("prompt", (Json::Int64)0).asInt64();
            a.cached += billing.get("cached", (Json::Int64)0).asInt64();
            a.completion += billing.get("completion", (Json::Int64)0).asInt64();
        }
    };

    Agg all;
    std::map<std::string, Agg> byState, byAgent, byOrigin;
    std::vector<std::pair<int64_t, Json::Value> > slowest;

    if (m_sctx.cliLink)
    {
        for (const auto &kv : m_sctx.cliLink->tasks())
        {
            const JZAgentCliServer::TaskRecord &r = kv.second;
            if (!agentId.empty() && r.agentId != agentId)
                continue;
            if (jzSnapshotIsWorking(r.state))
                continue;                     // 在跑的不进耗时统计(还没定型)
            if (r.startMs <= 0 || r.endMs < r.startMs)
                continue;
            if (now - r.startMs > windowMs)
                continue;                     // 只看窗口内开始的
            const int64_t ms = r.endMs - r.startMs;
            const bool failed = (r.state == "TASK_STATE_FAILED" || r.state == "TASK_STATE_REJECTED" ||
                                 r.state == "TASK_STATE_CANCELED" || r.state == "TASK_STATE_UNSPECIFIED");
            add(all, ms, r.billing, failed);
            add(byState[r.state.empty() ? std::string("TASK_STATE_UNSPECIFIED") : r.state], ms,
                r.billing, failed);
            add(byAgent[r.agentId.empty() ? std::string("(unknown)") : r.agentId], ms, r.billing, failed);
            add(byOrigin[r.origin.empty() ? std::string("user") : r.origin], ms, r.billing, failed);

            Json::Value one(Json::objectValue);
            one["taskId"] = r.taskId;
            one["agentId"] = r.agentId;
            one["state"] = r.state;
            one["origin"] = r.origin.empty() ? std::string("user") : r.origin;
            one["costMs"] = (Json::Int64)ms;
            one["startMs"] = (Json::Int64)r.startMs;
            one["endMs"] = (Json::Int64)r.endMs;
            one["rounds"] = r.rounds;
            if (r.billing.isObject())
                one["cost"] = r.billing.get("cost", 0.0).asDouble();
            if (!r.prompt.empty())
                one["prompt"] = jzSnapshotClip(r.prompt, 200);
            slowest.push_back(std::make_pair(ms, one));
        }
    }

    auto percentile = [](std::vector<int64_t> v, double p) -> int64_t
    {
        if (v.empty())
            return 0;
        std::sort(v.begin(), v.end());
        size_t idx = (size_t)(p * (double)(v.size() - 1) + 0.5);
        if (idx >= v.size())
            idx = v.size() - 1;
        return v[idx];
    };
    auto toJson = [&percentile](const Agg &a) -> Json::Value
    {
        Json::Value j(Json::objectValue);
        j["count"] = a.count;
        j["failed"] = a.failed;
        j["avgMs"] = a.count ? (Json::Int64)(a.totalMs / a.count) : (Json::Int64)0;
        j["maxMs"] = (Json::Int64)a.maxMs;
        j["p50Ms"] = (Json::Int64)percentile(a.durs, 0.50);
        j["p90Ms"] = (Json::Int64)percentile(a.durs, 0.90);
        j["totalMs"] = (Json::Int64)a.totalMs;
        j["cost"] = a.cost;
        j["promptTokens"] = (Json::Int64)a.prompt;
        j["cachedTokens"] = (Json::Int64)a.cached;
        j["completionTokens"] = (Json::Int64)a.completion;
        return j;
    };
    auto mapsToJson = [&toJson](const std::map<std::string, Agg> &m) -> Json::Value
    {
        Json::Value o(Json::objectValue);
        for (const auto &kv : m)
            o[kv.first] = toJson(kv.second);
        return o;
    };

    Json::Value out(Json::objectValue);
    out["windowMs"] = (Json::Int64)windowMs;
    out["agentId"] = agentId;
    out["summary"] = toJson(all);
    out["byState"] = mapsToJson(byState);
    out["byAgent"] = mapsToJson(byAgent);
    out["byOrigin"] = mapsToJson(byOrigin);

    std::sort(slowest.begin(), slowest.end(),
              [](const std::pair<int64_t, Json::Value> &a,
                 const std::pair<int64_t, Json::Value> &b) { return a.first > b.first; });
    Json::Value slow(Json::arrayValue);
    for (size_t i = 0; i < slowest.size() && (int)i < topN; ++i)
        slow.append(slowest[i].second);
    out["slowest"] = slow;
    return out;
}

Json::Value JZAgentHttpServer::snapshotApiStats(bool wantDetails, int detailLimit) const
{
    if (detailLimit <= 0 || detailLimit > 1000)
        detailLimit = 1000;

    std::map<std::string, JZApiTimingStat> snap;
    std::deque<JZApiRequestDetail> details;
    {
        std::lock_guard<std::mutex> lock(m_apiTimingMutex);
        snap = m_apiTiming;
        if (wantDetails)
        {
            const size_t n = std::min<size_t>((size_t)detailLimit, m_recentRequests.size());
            details.assign(m_recentRequests.end() - n, m_recentRequests.end());
        }
    }

    Json::Value arr(Json::arrayValue);
    for (const auto &kv : snap)
    {
        Json::Value one(Json::objectValue);
        one["api"] = kv.first;
        one["count"] = (Json::Int64)kv.second.count;
        one["totalMs"] = (Json::Int64)kv.second.totalMs;
        one["avgMs"] = kv.second.count ? (double)kv.second.totalMs / kv.second.count : 0.0;
        one["maxMs"] = (Json::Int64)kv.second.maxMs;
        one["lastMs"] = (Json::Int64)kv.second.lastMs;
        one["lastSteps"] = kv.second.lastSteps;
        Json::Value steps(Json::arrayValue);
        for (const auto &skv : kv.second.steps)
        {
            Json::Value so(Json::objectValue);
            so["name"] = skv.first;
            so["count"] = (Json::Int64)skv.second.count;
            so["avgMs"] = skv.second.count ? (double)skv.second.totalMs / skv.second.count : 0.0;
            so["maxMs"] = (Json::Int64)skv.second.maxMs;
            steps.append(so);
        }
        one["steps"] = steps;
        arr.append(one);
    }
    Json::Value out(Json::objectValue);
    out["apis"] = arr;       // 统计跨天清零(见 reapTick)
    if (wantDetails)
    {
        Json::Value darr(Json::arrayValue);
        for (const auto &d : details)
        {
            Json::Value one(Json::objectValue);
            one["at"] = (Json::Int64)d.at;
            one["api"] = d.api;
            one["totalMs"] = (Json::Int64)d.totalMs;
            Json::Value steps(Json::arrayValue);
            for (const auto &sp : d.steps)
            {
                Json::Value so(Json::objectValue);
                so["name"] = sp.first;
                so["ms"] = (Json::Int64)sp.second;
                steps.append(so);
            }
            one["steps"] = steps;
            darr.append(one);
        }
        out["details"] = darr;
    }
    return out;
}

int JZAgentHttpServer::submitTaskForTool(const Json::Value &body, Json::Value &ack, string &error)
{
    return m_task ? m_task->submitTaskForTool(body, ack, error) : 503;
}

bool JZAgentHttpServer::spawnAgent(const string &name)
{
    return m_agent && m_agent->spawnAgent(name);
}

bool JZAgentHttpServer::stopAgent(const string &name)
{
    return m_agent && m_agent->stopAgent(name);
}

bool JZAgentHttpServer::restartAgent(const string &name)
{
    return m_agent && m_agent->restartAgent(name);
}

// ---------------------------------------------------------------------------
// 路由表
// ---------------------------------------------------------------------------
bool JZAgentHttpServer::startHttp(string &error)
{
    // 工作线程池(框架级 Qt 风格): 回包序列化/压缩等纯 CPU 活丢给它, 不碰 server 共享状态。
    m_sctx.threadPool = JZThreadPool::globalInstance();
    jzInfo() << "工作线程池: " << m_sctx.threadPool->maxThreadCount() << " 线程(回包序列化/压缩)";

    m_http = new JZHttpServer(this);
    // 统一计时: 框架 hook 覆盖所有路由(含鉴权拦截/404), 这里只聚合 /api/*。
    m_http->setRequestTimingHook([this](const JZHttpReqTimer &timer) {
        noteApiTiming(timer);
    });

    // 页面级 server-side JS(体验页动态后端): site.enabled 时才建运行时。
    string siteNote;
    m_site->startRuntime(siteNote);
    jzInfo() << siteNote.c_str();

    // HTTPS: 证书在 init() 里已读进内存(读不到就不会走到这里)。
    //   只给 cert/key、不给 sslCa ⇒ 单向 TLS(仅加密, 不验客户端)。
    if (m_sctx.config.http.sslEnabled)
    {
        JZSSLConfig ssl;
        ssl.sslCert = m_httpCertPem;
        ssl.sslKey = m_httpKeyPem;
        m_http->setSslConfig(ssl);
    }
    else
    {
        jzWarning() << "http.ssl.enabled=false: 管理台/API 将以明文 HTTP 暴露(仅限完全可信的隔离网络)";
    }
    // 客户端 IP 的来源(应用层策略, 见 httpAuthGuard 里的 clientIpOf):
    // 默认只认 TCP 对端; 挡在 nginx 后面时由配置显式打开(read X-Forwarded-For)
    if (m_sctx.config.http.trustProxy)
        jzWarning() << "http.trustProxy=true: 客户端 IP 取自 X-Forwarded-For, "
                       "请确认端口只对反向代理可达(否则按 IP 的失败封禁可被伪造绕过)";
    // 应用层鉴权: 只护 /api/*(静态页/JS 不护, 否则连登录页都打不开)。
    // TLS 只保证"路上没人看", 不保证"对面是谁", 所以这两层必须同时开。
    m_http->setAuthFilter([this](JZHttpServerClient *client, const JZHttpRequest &req)
    {
        return m_auth->httpAuthGuard(client, req);
    });

    // 任务记录: 先载盘, 否则重启后历史全丢
    // 任务库归 cli 通信类所有, 由它打开并只载入摘要; 本类只经接口查询。
    // (cli 注册表 agents.json 在 start() 里、开控制面之前已经载过)
    m_sctx.cliLink->loadTaskStore(m_sctx.dataDir());

    // ---- 管理 API(精确路由, 优先于兜底) ----
    m_http->addRoute("/api/status", new ApiStatusHandler(this));
    m_http->addRoute("/api/tasks/interject", new ApiTaskInterjectHandler(this));
    m_http->addRoute("/api/tasks/cancel", new ApiTaskCancelHandler(this));
    m_http->addRoute("/api/tasks/ignore-context-hash", new ApiTaskIgnoreContextHashHandler(this));
    m_http->addRoute("/api/tasks/delete", new ApiTaskDeleteHandler(this));
    m_http->addRoute("/api/tasks/detail", new ApiTaskDetailHandler(this));
    m_http->addRoute("/api/tasks/events", new ApiTaskEventsHandler(this));
    m_http->addRoute("/api/tasks/subscribe", new ApiTaskSubscribeHandler(this));
    m_http->addRoute("/api/events", new ApiEventsHandler(this));
    m_http->addRoute("/api/tasks", new ApiTasksHandler(this));
    m_http->addRoute("/api/agent", new ApiAgentDetailHandler(this));
    m_http->addRoute("/api/agent/card", new ApiAgentCardHandler(this));
    m_http->addRoute("/api/agent/system-prompt", new ApiAgentSystemPromptHandler(this));
    m_http->addRoute("/api/fs", new ApiFsHandler(this));
    m_http->addRoute("/api/fs/raw", new ApiFsRawHandler(this));
    m_http->addRoute("/api/fs/upload", new ApiFsUploadHandler(this));
    m_http->addRoute("/api/fs/create", new ApiFsCreateHandler(this));
    m_http->addRoute("/api/fs/rename", new ApiFsRenameHandler(this));
    m_http->addRoute("/api/fs/delete", new ApiFsDeleteHandler(this));
    m_http->addRoute("/api/fs/op", new ApiFsOpHandler(this));
    // 知识库(全部 admin): 列表 / 检索 / 取全文 / 入库 / 删除。
    // 入库/删除给 admin 是刻意的 —— 知识库是权威来源, 只有人能改它(模型只能检索)。
    m_http->addRoute("/api/knowledge", new ApiKnowledgeHandler(this));
    m_http->addRoute("/api/knowledge/search", new ApiKnowledgeSearchHandler(this));
    m_http->addRoute("/api/knowledge/fetch", new ApiKnowledgeFetchHandler(this));
    m_http->addRoute("/api/knowledge/add", new ApiKnowledgeAddHandler(this));
    m_http->addRoute("/api/knowledge/delete", new ApiKnowledgeDeleteHandler(this));
    m_http->addRoute("/api/projects", new ApiProjectsHandler(this));
    m_http->addRoute("/api/agent/forget", new ApiAgentForgetHandler(this));
    m_http->addRoute("/api/agents", new ApiAgentsHandler(this));
    m_http->addRoute("/api/agents/logs", new ApiAgentLogsHandler(this));
    m_http->addRoute("/api/agents/start", new ApiAgentActionHandler(this, "start"));
    m_http->addRoute("/api/agents/stop", new ApiAgentActionHandler(this, "stop"));
    m_http->addRoute("/api/agents/restart", new ApiAgentActionHandler(this, "restart"));

    // ---- 账号 / 群聊 / 协作空间 ----
    m_http->addRoute("/api/auth/login", new ApiAuthLoginHandler(this));
    m_http->addRoute("/api/auth/logout", new ApiAuthLogoutHandler(this));
    m_http->addRoute("/api/auth/me", new ApiAuthMeHandler(this));
    m_http->addRoute("/api/user/settings", new ApiUserSettingsHandler(this));
    m_http->addRoute("/api/workspace", new ApiWorkspaceHandler(this));
    m_http->addRoute("/api/auth/password", new ApiAuthPasswordHandler(this));
    m_http->addRoute("/api/auth/register", new ApiAuthRegisterHandler(this));
    m_http->addRoute("/api/admin/users", new ApiAdminUsersHandler(this));
    m_http->addRoute("/api/admin/invites", new ApiAdminInvitesHandler(this));
    m_http->addRoute("/api/admin/user/update", new ApiAdminUserUpdateHandler(this));
    m_http->addRoute("/api/admin/spaces", new ApiAdminSpacesHandler(this));
    m_http->addRoute("/api/admin/space/detail", new ApiAdminSpaceDetailHandler(this));
    m_http->addRoute("/api/admin/space/members", new ApiAdminSpaceMembersHandler(this));
    m_http->addRoute("/api/admin/bots", new ApiAdminBotsHandler(this));
    m_http->addRoute("/api/admin/clis", new ApiAdminClisHandler(this));
    m_http->addRoute("/api/admin/billing", new ApiAdminBillingHandler(this));
    m_http->addRoute("/api/admin/chat/context", new ApiAdminChatContextHandler(this));
    m_http->addRoute("/api/admin/chat/health", new ApiAdminChatHealthHandler(this));
    m_http->addRoute("/api/admin/debug/task", new ApiAdminDebugTaskHandler(this));
    m_http->addRoute("/api/admin/stats", new ApiAdminStatsHandler(this));
    m_http->addRoute("/api/admin/schedules", new ApiAdminSchedulesHandler(this));
    m_http->addRoute("/api/channels", new ApiChannelsHandler(this));
    m_http->addRoute("/api/channels/read", new ApiChannelsReadHandler(this));
    m_http->addRoute("/api/channels/update", new ApiChannelUpdateHandler(this));
    m_http->addRoute("/api/channels/delete", new ApiChannelDeleteHandler(this));
    m_http->addRoute("/api/messages", new ApiMessagesHandler(this));
    m_http->addRoute("/api/messages/delete", new ApiMessageDeleteHandler(this));
    m_http->addRoute("/api/space/members", new ApiSpaceMembersViewHandler(this));
    // 联系人与单聊 / 找人(登录用户可用): 企业内用户直接聊, 没有"加好友"这一步
    m_http->addRoute("/api/contacts", new ApiContactsHandler(this));
    m_http->addRoute("/api/users/search", new ApiUsersSearchHandler(this));
    // 群聊 bot 打断: 右栏成员列表右键「停止执行」(mode=stop; mode=steer 语义打断)
    m_http->addRoute("/api/chat/bots/interrupt", new ApiChatBotInterruptHandler(this));
    // 群文件(成员可用): 列表/上传/目录/改名/删除。root 固定在群空间内, 与管理台 /api/fs* 并存。
    m_http->addRoute("/api/space/files", new ApiSpaceFilesHandler(this));
    m_http->addRoute("/api/space/files/upload", new ApiSpaceFileUploadHandler(this));
    m_http->addRoute("/api/space/files/mkdir", new ApiSpaceFileMkdirHandler(this));
    m_http->addRoute("/api/space/files/rename", new ApiSpaceFileRenameHandler(this));
    m_http->addRoute("/api/space/files/delete", new ApiSpaceFileDeleteHandler(this));
    // 体验页: 同源静态, 响应头强制 CSP sandbox(见 onSiteFile)
    m_http->addRoute("/site/<path:path>", new SiteFileHandler(this));
    // 体验页的**动态后端**: 页面目录里的 server.ts/server.js 在 server 进程里执行
    m_http->addRoute("/site-app/<path:path>", new SiteAppHandler(this));
    // 页面数据 API: 页面里的浏览器 JS 调它读写自己的数据
    m_http->addRoute("/api/site/data/<path:path>", new ApiSiteDataHandler(this));
    // 群文件空间下载: /space/<channelId>/<space>/<name>(仅群成员/admin)
    m_http->addRoute("/space/<path:path>", new SpaceFileHandler(this));

    // 管理台页面资源: 全部来自 <exeDir>/server_web/
    //   CMake 从 binary/agent_cli/server/webui + web/ui 拷过来
    JZHttpStaticFiles *webFiles = new JZHttpStaticFiles(m_sctx.dashboardDir());
    // 管理台的页面每次构建都可能变: 让浏览器回源校验(ETag), 不要吃 1 小时缓存
    webFiles->setCacheMaxAge(0);
    m_http->addRoute("/app.css", webFiles);
    m_http->addRoute("/app.js", webFiles);           // 通用核心(桌面/手机共用)
    m_http->addRoute("/shared-view.js", webFiles);   // 端无关展示组件
    m_http->addRoute("/desktop-ui.js", webFiles);    // 桌面控制台 UI
    m_http->addRoute("/mobile-ui.js", webFiles);     // 手机控制台 UI
    m_http->addRoute("/mobile.css", webFiles);       // 手机控制台独立样式
    // 群聊 / 登录 / 后台: 每个页面一份独立脚本(不改 app.js 那 3000 行)
    m_http->addRoute("/chat.js", webFiles);
    m_http->addRoute("/chat.css", webFiles);
    m_http->addRoute("/login.js", webFiles);
    m_http->addRoute("/register.js", webFiles);
    m_http->addRoute("/manage.js", webFiles);
    m_http->addRoute("/common.js", webFiles);
    m_http->addRoute("/lazyList.js", webFiles);   // 通用按需列表(首屏+游标翻页+局部 patch)
    // 单页壳: 外壳样式/路由脚本 + 运行时拉取的视图片段(views/*.frag.html)
    m_http->addRoute("/spa.css", webFiles);
    m_http->addRoute("/spa.js", webFiles);
    m_http->addRoute("/views/<path:path>", webFiles);
    m_http->addRoute("/ui/<path:path>", webFiles);
    // /vendor/*  第三方前端库(highlight.js 等), 全是本地文件 —— 不走 CDN
    m_http->addRoute("/vendor/<path:path>", webFiles);
    // /test/*  本地自检页(如手机壳里的 mobile_test.html); 不加这条会被首页兜底吃掉
    m_http->addRoute("/test/<path:path>", webFiles);

    // 单页壳: 只有 "/" 一个入口, 具体走哪个视图由客户端路由(spa.js)按 pathname 决定。
    //   服务端不再按 UA / 入口分流, 也没有旧入口要兼容 —— 多一条别名就多一份"这条 URL
    //   算不算存在"的歧义(书签、404 判定、前端路由都要跟着认一遍)。
    m_http->addRoute("/", new PageHandler(this, "app.html"));
    // 未知路径不回壳: 真 404(/api/* 回 JSON)。否则写错地址/静态资源丢失都变成静默 200。
    m_http->addRoute("/<path:path>", new NotFoundHandler(this));

    if (!m_http->listen(m_sctx.config.http.bind, m_sctx.config.http.port))
    {
        // HTTPS 下"端口没起来"和"浏览器握手失败"在外部看起来一样, 所以这里必须说清楚是监听失败,
        // 而不是让运维去怀疑证书。
        error = string("管理网页监听失败: ")
                + (m_sctx.config.http.sslEnabled ? "https://" : "http://")
                + m_sctx.config.http.bind + ":" + to_string(m_sctx.config.http.port)
                + " (端口被占用, 或 bind 地址不属于本机网卡)";
        jzWarning() << error.c_str();
        return false;
    }
    jzInfo() << "管理网页已启动: " << (m_sctx.config.http.sslEnabled ? "https://" : "http://")
             << m_sctx.config.http.bind << ":" << m_sctx.config.http.port
             << (m_sctx.config.http.sslEnabled ? "  (单向 TLS, 无客户端认证)" : "  (明文!)");
    return true;
}