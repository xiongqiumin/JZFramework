#include "JZAgentHttpServer.h"
#include "JZAgentCliServer.h"    // 控制面传输层(与远端 cli 通信, friend + 双向指针)

#include "JZNet/JZNetServer.h"   // 控制面(hub): cli 出站连进来的 JZNetServer
#include "JZAgentAuth.h"          // 密码 KDF / 会话 token 哈希 / 登录 cookie
#include "JZAgentHubPacket.h"    // 控制面协议(cli <-> server)
#include "JZHubJson.h"           // 控制面结构 -> 网页 JSON(只在 HTTP 出口)
#include "JZHttpServer.h"        // 后台网页 / 管理 API
#include "JZHttpStaticFiles.h"
#include "JZInprocCli.h"          // inproc 模式: cli 跑在同进程的独立线程里(源码引用)
#include "JZCliConfigIO.h"        // jzCliContextWindow(内置 agent 的上下文窗口)
#include "JZDir.h"               // mkpath(data 目录)
#include "JZPlatform.h"          // applicationDirPath
#include "JZFileInfo.h"          // exists
#include "JZMutex.h"             // JZMutex / JZMutexLocker(日志跨线程读写保护)
#include "JZDateTime.h"          // currentMSecsSinceEpoch
#include "JZTimer.h"             // 任务超时(到点回 504 并请求 cli 取消)
#include "JZDebug.h"
#include "JZLog.h"            // jzLogDirOf: /api/agents/logs 读 Agent.log 尾部
#include "JZJson.h"              // Json::Value / FastWriter
#include "JZCodeTools.h"         // codeNormalizePath(切换工作目录时规范化路径)
#include "JZFileOps.h"           // 文件树/目录选择器: 本机执行(远端走控制面转发到 cli)
#include "JZStd.h"               // str_trimmed(CSRF: Sec-Fetch-Site / Origin / Referer 判来源)

#include <algorithm>
#include <cstdio>        // snprintf(SSE chunked 长度前缀)
#include <ctime>         // gmtime / strftime(TaskStatus.timestamp)
#include <deque>
#include <fstream>       // 管理台页面从磁盘读(server_web/index.html)
#include <functional>    // std::hash: contextId 被改写成安全文件名时补个防撞后缀
#include <sstream>
#ifndef _WIN32
#include <sys/stat.h>    // chmod: agents.json 里是各台 cli 的接入 token, 只给本用户读
#endif

using namespace std;

// 慢请求探针: 本地部署没有"网络抖动", 页面上的"请求超时"只可能是这里阻塞了事件循环。
// 超过 500ms 就往 stderr 打一行(启动脚本重定向到 logs/server.err.txt), 直接看是哪条接口。
struct SlowReqGuard
{
    const char *name;
    long long t0;
    explicit SlowReqGuard(const char *n) : name(n), t0(JZPlatform::getTickCountMs()) {}
    ~SlowReqGuard()
    {
        const long long dt = JZPlatform::getTickCountMs() - t0;
        if (dt >= 500)
        {
            fprintf(stderr, "[slow] %s %lldms\n", name, dt);
            fflush(stderr);
        }
    }
};

// ---- 控制面发包预检/上下文裁剪(只动 application 层, JZNet 不碰) ----
static string stripJsonNewline(string s)
{
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
}

// HTTP / server 下发不携带任意执行命令(verify 脚本/命令/超时)。benchmark 走本地直接 API, 不受影响。
// maxVerifyRounds 只是轮次上限(LLM verify / Goal 迭代次数用得上), 不是执行命令, 保留透传。
static void stripVerifyFields(Json::Value &body)
{
    static const char *keys[] = {
        "verifyCmd", "verify_cmd", "verify_script",
        "verifyTimeout", "verify_timeout"
    };
    for (const char *k : keys)
        body.removeMember(k);
}

static string headBytesUtf8(const string &s, size_t n)
{
    if (s.size() <= n)
        return s;
    while (n > 0 && (s[n] & 0xC0) == 0x80)
        n--;
    return s.substr(0, n);
}

static bool isContextBoundary(const Json::Value &m)
{
    if (!m.isObject())
        return false;
    if (m.get("role", "").asString() == "user")
        return true;
    const string kind = m.get("kind", "").asString();
    return kind == "summary" || kind == "context_start" || kind == "conversation_start";
}

static void capContextMessage(Json::Value &msg, size_t textMax)
{
    if (!msg.isObject())
        return;

    if (msg.isMember("content"))
    {
        Json::Value &content = msg["content"];
        if (content.isString() && content.asString().size() > textMax)
        {
            string s = content.asString();
            content = headBytesUtf8(s, textMax) + "\n...[控制面单包上限, 已裁剪]";
        }
        else if (content.isArray())
        {
            for (Json::ArrayIndex i = 0; i < content.size(); i++)
            {
                Json::Value &part = content[i];
                if (!part.isObject())
                    continue;
                if (part.get("type", "").asString() == "text" && part.isMember("text"))
                {
                    string s = part["text"].asString();
                    if (s.size() > textMax)
                        part["text"] = headBytesUtf8(s, textMax) + "\n...[控制面单包上限, 已裁剪]";
                }
                else if (part.get("type", "").asString() == "image_url")
                {
                    part.removeMember("image_url");
                    part["type"] = "text";
                    part["text"] = "[控制面单包上限, 已省略图片]";
                }
            }
        }
    }

    if (!msg.isMember("tool_calls"))
        return;
    Json::Value &calls = msg["tool_calls"];
    if (calls.isArray())
    {
        for (Json::ArrayIndex i = 0; i < calls.size(); i++)
        {
            Json::Value &call = calls[i];
            if (!call.isObject() || !call.isMember("function") || !call["function"].isObject())
                continue;
            Json::Value &fn = call["function"];
            if (!fn.isMember("arguments"))
                continue;
            Json::Value &args = fn["arguments"];
            if (args.isString() && args.asString().size() > textMax)
            {
                string s = args.asString();
                args = headBytesUtf8(s, textMax) + "...}";   // 参数本身可能不是完整 JSON, 只求可发送
            }
        }
    }
}

static bool buildTaskSubmitPack(const string &taskId, const Json::Value &cliBody,
                                const Json::Value &ctx, JZHubPackTaskSubmit &submit)
{
    Json::Value body(cliBody);
    if (ctx.isObject())
    {
        body["context"] = ctx;
        // 上下文指纹随快照一起回给 cli: 它加载完重算一遍, 不一致就拒绝执行(见 runTask)。
        // 降级路径(下面的历史裁剪/正文截断)会 removeMember 掉它 —— 那份 ctx 已经不是原样了。
        if (ctx.isMember("contextHash"))
            body["contextHash"] = ctx["contextHash"];
    }
    submit.taskId = taskId;
    // 逐字段容错读取: readMember 严格模式下任意字段类型不符就会中断后续字段,
    // channelId/botConfig 这类关键字段不能因为 context 里的可选字段缺失而丢掉。
    {
        JZJsonStream js(&body);
        js.readMemberDefault("prompt", submit.body.prompt, string());
        js.readMemberDefault("modelName", submit.body.modelName, string());
        // 缺省即 false / 0(与旧行为一致: HTTP 层不显式给就是不覆盖成"配置默认值")
        {
            bool v = false;
            js.readMemberDefault("use_memory", v, false);
            submit.body.use_memory = JZOptional<bool>::Some(v);
        }
        {
            int32_t v = 0;
            js.readMemberDefault("max_retries", v, (int32_t)0);
            submit.body.max_retries = JZOptional<int32_t>::Some(v);
            v = 0;
            js.readMemberDefault("max_rounds", v, (int32_t)0);
            submit.body.max_rounds = JZOptional<int32_t>::Some(v);
        }
        // LLM 验证配置透传(Goal 模式用 verify sub-agent 做验收循环)
        {
            string s;
            js.readMemberDefault("verify_mode", s, string());
            if (!s.empty())
                submit.body.verify_mode = JZOptional<string>::Some(s);
            s.clear();
            js.readMemberDefault("verify_prompt", s, string());
            if (!s.empty())
                submit.body.verify_prompt = JZOptional<string>::Some(s);
            s.clear();
            js.readMemberDefault("verify_model", s, string());
            if (!s.empty())
                submit.body.verify_model = JZOptional<string>::Some(s);
            int32_t vr = 0;
            js.readMemberDefault("max_verify_rounds", vr, (int32_t)0);
            if (vr > 0)
                submit.body.max_verify_rounds = JZOptional<int32_t>::Some(vr);
        }
        js.readMemberDefault("rootDir", submit.body.rootDir, string());
        js.readMemberDefault("bot", submit.body.bot, string());
        js.readMemberDefault("channelId", submit.body.channelId, string());
        js.readMemberDefault("groupContext", submit.body.groupContext, string());
        js.readMemberDefault("compress_only", submit.body.compress_only, false);
        js.readMemberDefault("contextHash", submit.body.contextHash, string());
        if (body["images"].isArray())
            for (Json::ArrayIndex i = 0; i < body["images"].size(); ++i)
                submit.body.images.push_back(body["images"][i].asString());
        if (body["messages"].isArray())
        {
            JZJsonStream ms(&body["messages"]);
            ms >> submit.body.messages;
        }
        if (body.isMember("botConfig") && body["botConfig"].isObject())
        {
            // botConfig 来自 server 的 bots 表, 字段名与结构略有差异(userId 而非 id)。
            // 逐字段容错读, 严格 readMember 遇到缺字段会中断后续 dir/model。
            const Json::Value &bj = body["botConfig"];
            JZJsonStream bs(&bj);
            jz_hub::BotConfig bc;
            bs.readMemberDefault("id", bc.id, string());
            bs.readMemberDefault("userId", bc.userId, string());
            bs.readMemberDefault("name", bc.name, string());
            bs.readMemberDefault("description", bc.description, string());
            bs.readMemberDefault("dir", bc.dir, string());
            bs.readMemberDefault("model", bc.model, string());
            bs.readMemberDefault("enabled", bc.enabled, false);
            {
                int64_t t = 0;
                bs.readMemberDefault("createdAt", t, (int64_t)0);
                bc.createdAt = t;
            }
            {
                int64_t t = 0;
                bs.readMemberDefault("updatedAt", t, (int64_t)0);
                bc.updatedAt = t;
            }
            bs.readMemberDefault("createdBy", bc.createdBy, string());
            if (bj["tools"].isArray())
                for (Json::ArrayIndex i = 0; i < bj["tools"].size(); ++i)
                    bc.tools.push_back(bj["tools"][i].asString());
            if (bc.id.empty())
                bc.id = bc.userId;
            submit.body.botConfig = JZOptional<jz_hub::BotConfig>::Some(bc);
        }
        if (body.isMember("context") && body["context"].isObject())
        {
            jz_hub::TaskContext tc;
            JZJsonStream cs(&body["context"]);
            cs >> tc;
            submit.body.context = JZOptional<jz_hub::TaskContext>::Some(tc);
        }
        // 号池借到的模型端点(server 自己填的, 不是提交方给的): 端点/token/上下文/能力一次带走
        if (body.isMember("llm") && body["llm"].isObject())
        {
            const Json::Value &lj = body["llm"];
            JZJsonStream ls(&lj);
            jz_hub::LlmModel lm;
            ls.readMemberDefault("name", lm.name, string());
            ls.readMemberDefault("url", lm.url, string());
            ls.readMemberDefault("token", lm.token, string());
            ls.readMemberDefault("contextWindow", lm.contextWindow, (int32_t)0);
            ls.readMemberDefault("thinking", lm.thinking, string());
            {
                bool v = false;
                ls.readMemberDefault("vision", v, false);
                lm.vision = v;
            }
            submit.body.llm = JZOptional<jz_hub::LlmModel>::Some(lm);
        }
    }
    return hubPackSendable(&submit);
}

// 上下文压缩只影响"发给模型的这一段": ctx 文件保留完整历史(聊天记录要用),
// 真正交给 cli 之前从**最后一条 summary** 开始截(摘要在内, 它前面的是被压掉的旧消息)。
// 没有 summary 就整体照发。
static void trimHistoryToLastSummary(Json::Value &ctx)
{
    if (!ctx.isObject())
        return;
    Json::Value &hist = ctx["history"];
    if (!hist.isArray())
        return;
    Json::ArrayIndex last = 0;
    bool found = false;
    for (Json::ArrayIndex i = 0; i < hist.size(); i++)
    {
        if (hist[i].isObject() && hist[i].get("kind", "").asString() == "summary")
        {
            last = i;
            found = true;
        }
    }
    if (!found || last == 0)
        return;
    Json::Value cut(Json::arrayValue);
    for (Json::ArrayIndex i = last; i < hist.size(); i++)
        cut.append(hist[i]);
    hist = cut;
}

// 让「继续」在 10MB 单包上限内也能送出去: 先按完整轮次丢最老的, 再裁大字段。
// 返回 false 时调用方给 413, 绝不把超限包交给 JZNetClient::sendPacket。
static bool fitTaskSubmitContext(Json::Value &ctx, const Json::Value &cliBody,
                                 const string &taskId,
                                 JZHubPackTaskSubmit &submit, string &error)
{
    if (buildTaskSubmitPack(taskId, cliBody, ctx, submit))
        return true;

    if (!ctx.isObject() || !ctx["history"].isArray() || ctx["history"].empty())
    {
        error = "任务载荷超过控制面单包上限("
                + to_string(JZNetPackManager::maxPackSize() / (1024 * 1024)) + "MB), 请缩短指令或图片";
        return false;
    }

    const Json::Value hist = ctx["history"];
    for (Json::ArrayIndex i = 1; i < hist.size(); i++)
    {
        if (!isContextBoundary(hist[i]))
            continue;
        Json::Value cut(Json::arrayValue);
        for (Json::ArrayIndex j = i; j < hist.size(); j++)
            cut.append(hist[j]);
        Json::Value tryCtx(ctx);
        tryCtx["history"] = cut;
        tryCtx.removeMember("contextHash");    // 裁过历史, 指纹失效, 不能拿来做校验
        if (buildTaskSubmitPack(taskId, cliBody, tryCtx, submit))
        {
            jzInfo() << "续会话上下文超过控制面包上限, 丢弃最早的 " << i << " 条历史";
            ctx = tryCtx;
            return true;
        }
    }

    // 单轮里就有巨型工具输出: 逐级裁剪正文/参数, 保住消息骨架和角色配对。
    for (size_t limit = 32 * 1024; limit >= 1024; limit /= 2)
    {
        Json::Value tryCtx(ctx);
        Json::Value &hist2 = tryCtx["history"];
        for (Json::ArrayIndex i = 0; i < hist2.size(); i++)
            capContextMessage(hist2[i], limit);
        tryCtx.removeMember("contextHash");    // 正文被截过, 指纹失效
        if (buildTaskSubmitPack(taskId, cliBody, tryCtx, submit))
        {
            jzInfo() << "续会话上下文超过控制面包上限, 正文裁到 " << limit << " 字节/条";
            ctx = tryCtx;
            return true;
        }
    }

    error = "任务载荷超过控制面单包上限("
            + to_string(JZNetPackManager::maxPackSize() / (1024 * 1024)) + "MB), 请新建会话或缩短指令/图片";
    return false;
}

// ===========================================================================
// 单个被管理 agent 的运行实例
// ===========================================================================
struct JZCliServerAgentInstance
{
    JZCliServerAgentConfig cfg;
    JZInprocCli *inproc = nullptr;                     // 源码引用: 一台 cli = 一个线程
    JZCliAgentState state = JZCliAgent_Stopped;
    int64_t startTime = 0;
    int64_t stopTime = 0;

    mutable JZMutex mutex;          // 保护 logs / state(线程写, HTTP 线程读)
    std::deque<std::string> logs;   // 启停阶段的少量记录(运行日志走 JZLog 的 Agent.log)
    size_t logMax = 200;
};

// ---------------------------------------------------------------------------
// 路由处理器(把 HTTP 请求转交给 JZAgentHttpServer 的对应方法)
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

// 账号 / 群聊 / 后台的 handler: 形状与上面完全一致, 用一个宏避免十几份复制粘贴
#define JZ_CHAT_HANDLER(NAME, METHOD)                                              \
    class NAME : public JZHttpHandler                                              \
    {                                                                              \
    public:                                                                        \
        explicit NAME(JZAgentHttpServer *s) : m_s(s) {}                              \
        void handle(JZHttpServerClient *c, const JZHttpRequest &r) override         \
        {                                                                          \
            m_s->METHOD(c, r);                                                     \
        }                                                                          \
    private:                                                                       \
        JZAgentHttpServer *m_s;                                                     \
    };

JZ_CHAT_HANDLER(ApiAuthLoginHandler, onApiAuthLogin)
JZ_CHAT_HANDLER(ApiAuthLogoutHandler, onApiAuthLogout)
JZ_CHAT_HANDLER(ApiAuthMeHandler, onApiAuthMe)
JZ_CHAT_HANDLER(ApiAuthPasswordHandler, onApiAuthPassword)
JZ_CHAT_HANDLER(ApiAuthRegisterHandler, onApiAuthRegister)
JZ_CHAT_HANDLER(ApiAdminInvitesHandler, onApiAdminInvites)
JZ_CHAT_HANDLER(ApiAdminUsersHandler, onApiAdminUsers)
JZ_CHAT_HANDLER(ApiAdminUserUpdateHandler, onApiAdminUserUpdate)
JZ_CHAT_HANDLER(ApiAdminSpacesHandler, onApiAdminSpaces)
JZ_CHAT_HANDLER(ApiAdminSpaceDetailHandler, onApiAdminSpaceDetail)
JZ_CHAT_HANDLER(ApiAdminSpaceMembersHandler, onApiAdminSpaceMembers)
JZ_CHAT_HANDLER(ApiAdminBotsHandler, onApiAdminBots)
JZ_CHAT_HANDLER(ApiAdminClisHandler, onApiAdminClis)
JZ_CHAT_HANDLER(ApiAdminBillingHandler, onApiAdminBilling)
JZ_CHAT_HANDLER(ApiAdminChatContextHandler, onApiAdminChatContext)
JZ_CHAT_HANDLER(ApiAdminChatHealthHandler, onApiAdminChatHealth)
JZ_CHAT_HANDLER(ApiAdminDebugTaskHandler, onApiAdminDebugTask)
JZ_CHAT_HANDLER(ApiAdminStatsHandler, onApiAdminStats)
JZ_CHAT_HANDLER(ApiAdminSchedulesHandler, onApiAdminSchedules)
JZ_CHAT_HANDLER(ApiChannelsHandler, onApiChannels)
JZ_CHAT_HANDLER(ApiChannelsReadHandler, onApiChannelsRead)
JZ_CHAT_HANDLER(ApiChannelUpdateHandler, onApiChannelUpdate)
JZ_CHAT_HANDLER(ApiChannelDeleteHandler, onApiChannelDelete)
JZ_CHAT_HANDLER(ApiMessagesHandler, onApiMessages)
JZ_CHAT_HANDLER(ApiMessageDeleteHandler, onApiMessageDelete)
JZ_CHAT_HANDLER(ApiSpaceMembersViewHandler, onApiSpaceMembersView)
JZ_CHAT_HANDLER(ApiContactsHandler, onApiContacts)
JZ_CHAT_HANDLER(ApiUsersSearchHandler, onApiUsersSearch)
JZ_CHAT_HANDLER(ApiChatBotInterruptHandler, onApiChatBotInterrupt)
JZ_CHAT_HANDLER(ApiSpaceFilesHandler, onApiSpaceFiles)
JZ_CHAT_HANDLER(ApiSpaceFileUploadHandler, onApiSpaceFileUpload)
JZ_CHAT_HANDLER(ApiSpaceFileMkdirHandler, onApiSpaceFileMkdir)
JZ_CHAT_HANDLER(ApiSpaceFileRenameHandler, onApiSpaceFileRename)
JZ_CHAT_HANDLER(ApiSpaceFileDeleteHandler, onApiSpaceFileDelete)
JZ_CHAT_HANDLER(SiteFileHandler, onSiteFile)
JZ_CHAT_HANDLER(SiteAppHandler, onSiteApp)
JZ_CHAT_HANDLER(ApiSiteDataHandler, onApiSiteData)
JZ_CHAT_HANDLER(SpaceFileHandler, onSpaceFile)

#undef JZ_CHAT_HANDLER

class ApiTaskCancelHandler : public JZHttpHandler
{
public:
    explicit ApiTaskCancelHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiTaskCancel(c, r); }
private:
    JZAgentHttpServer *m_s;
};

class ApiTaskDeleteHandler : public JZHttpHandler
{
public:
    explicit ApiTaskDeleteHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiTaskDelete(c, r); }
private:
    JZAgentHttpServer *m_s;
};

class ApiTaskSubscribeHandler : public JZHttpHandler
{
public:
    explicit ApiTaskSubscribeHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiTaskSubscribe(c, r); }
private:
    JZAgentHttpServer *m_s;
};

// 网页常连(下行): /api/events 一条推全部(任务事件 + agent 快照 + 删除通知)
class ApiEventsHandler : public JZHttpHandler
{
public:
    explicit ApiEventsHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiEvents(c, r); }
private:
    JZAgentHttpServer *m_s;
};

class ApiAgentCardHandler : public JZHttpHandler
{
public:
    explicit ApiAgentCardHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiAgentCard(c, r); }
private:
    JZAgentHttpServer *m_s;
};

class ApiAgentSystemPromptHandler : public JZHttpHandler
{
public:
    explicit ApiAgentSystemPromptHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiAgentSystemPrompt(c, r); }
private:
    JZAgentHttpServer *m_s;
};

// 目录浏览器(网页上切换到某个工作目录): 只列 server 本机的目录。
// 托管模式下 cli 都是本机子进程, 文件系统和 server 是同一个。
class ApiFsHandler : public JZHttpHandler
{
public:
    explicit ApiFsHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiFs(c, r); }
private:
    JZAgentHttpServer *m_s;
};

// 文件内容(原始字节), 见 onApiFsRaw 的注释
class ApiFsRawHandler : public JZHttpHandler
{
public:
    explicit ApiFsRawHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiFsRaw(c, r); }
private:
    JZAgentHttpServer *m_s;
};

// 在工作区里新建目录/空文件(网页文件树的写入口)
class ApiFsCreateHandler : public JZHttpHandler
{
public:
    explicit ApiFsCreateHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiFsCreate(c, r); }
private:
    JZAgentHttpServer *m_s;
};

class ApiFsRenameHandler : public JZHttpHandler
{
public:
    explicit ApiFsRenameHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiFsRename(c, r); }
private:
    JZAgentHttpServer *m_s;
};

class ApiFsDeleteHandler : public JZHttpHandler
{
public:
    explicit ApiFsDeleteHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiFsDelete(c, r); }
private:
    JZAgentHttpServer *m_s;
};

class ApiFsOpHandler : public JZHttpHandler
{
public:
    explicit ApiFsOpHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiFsOp(c, r); }
private:
    JZAgentHttpServer *m_s;
};

// 主机视图: 一次拿全「每个 agent + 它用过的目录」
class ApiProjectsHandler : public JZHttpHandler
{
public:
    explicit ApiProjectsHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiProjects(c, r); }
private:
    JZAgentHttpServer *m_s;
};

// 当前用户的通用设置(GET 读 / POST 写)
class ApiUserSettingsHandler : public JZHttpHandler
{
public:
    explicit ApiUserSettingsHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiUserSettings(c, r); }
private:
    JZAgentHttpServer *m_s;
};

// 控制台切换工作区: POST {agentId, dir}, dir 为空 = 取消监视
class ApiWorkspaceHandler : public JZHttpHandler
{
public:
    explicit ApiWorkspaceHandler(JZAgentHttpServer *s) : m_s(s) {}
    void handle(JZHttpServerClient *c, const JZHttpRequest &r) override { m_s->onApiWorkspace(c, r); }
private:
    JZAgentHttpServer *m_s;
};

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------
static void respondJson(JZHttpServerClient *client, const JZHttpRequest &req, int code, const Json::Value &v,
                        const JZHttpCookie *cookie = nullptr)
{
    JZHttpRespone resp;
    resp.setStatusCode(code);

    // 错误响应统一成 {"error": "..."}: 以前 4xx/5xx 有的回对象、有的回裸字符串
    // (Json::Value("目录不存在: ...")), 而裸字符串在 JSON 里就是个 string ——
    // 前端取 j.error 永远是 undefined, 网页上只剩一句"HTTP 404", 现场根本不知道
    // 缺的是哪个路径/哪个参数。在这里收口, 所有接口一次性统一。
    Json::Value body = v;
    if (code >= 400 && v.isString())
    {
        body = Json::Value(Json::objectValue);
        body["error"] = v;
    }
    resp.setJson(Json::FastWriter().write(body));
    if (cookie)
        resp.setCookie(*cookie);
    client->response(resp, req);
}

// 有副作用的接口只接受 POST。
// 为什么: 浏览器能被第三方页面用 <a href> / <meta refresh> / location.href 指使, 带着
// 受害者的 cookie 发一次**顶层 GET** —— 那是 CSRF, 不是"缺 token", 所以 token 校验拦不住。
// 而跨站 POST 在 SameSite=Lax|Strict 下都带不上 cookie, 于是"方法必须是 POST"从协议层
// 把这条路堵死, 和 isCrossSiteRequest(来源校验)互为兜底(一个管旧浏览器, 一个管新浏览器)。
// 参数仍可以用 query 传(POST /api/tasks/cancel?id=x 完全合法) —— 限制的是**方法**, 不是取参方式。
static bool requirePost(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (req.method() == JZHttpRequest::POST)
        return true;

    JZHttpRespone resp;
    resp.setStatusCode(405);
    resp.setHeader("Allow", "POST");
    resp.setJson(Json::FastWriter().write(
        Json::Value("该接口只接受 POST(收到 " + req.methodString() + ")")));
    client->response(resp, req);
    return false;
}

// 浏览器到服务端那一跳是不是 https —— 决定 cookie 要不要带 Secure。
//   直连: 后端开了 TLS 就是 https;
//   前面挂 nginx 时: 后端是明文, 看 X-Forwarded-Proto(多级代理可能是 "https, http", 取第一段)。
static bool isClientHttps(const JZHttpRequest &req, bool backendTls)
{
    if (backendTls)
        return true;

    string proto = req.header("X-Forwarded-Proto");
    size_t comma = proto.find(',');
    if (comma != string::npos)
        proto = proto.substr(0, comma);

    size_t b = proto.find_first_not_of(" \t");
    size_t e = proto.find_last_not_of(" \t");
    if (b == string::npos)
        return false;
    proto = proto.substr(b, e - b + 1);
    for (size_t i = 0; i < proto.size(); i++)
    {
        if (proto[i] >= 'A' && proto[i] <= 'Z')
            proto[i] = (char)(proto[i] + 32);
    }
    return proto == "https";
}

// 只做 query 取值需要的编码: 保留 unreserved 字符, 其余按 %XX
static string urlEncodeComponent(const string &s)
{
    static const char *hex = "0123456789ABCDEF";
    string out;
    for (size_t i = 0; i < s.size(); i++)
    {
        unsigned char c = (unsigned char)s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~')
            out += (char)c;
        else
        {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0x0F];
        }
    }
    return out;
}

static void respondText(JZHttpServerClient *client, const JZHttpRequest &req, int code,
                        const string &text, const string &ctype = "text/plain; charset=utf-8",
                        const string &cacheControl = string(),
                        const string &vary = string())
{
    JZHttpRespone resp;
    resp.setStatusCode(code);
    resp.setContentType(ctype);
    if (!cacheControl.empty())
        resp.setHeader("Cache-Control", cacheControl);
    // 同一 URL 按 UA 返回不同 HTML: 中间有代理/缓存时必须声明 Vary
    if (!vary.empty())
        resp.setHeader("Vary", vary);
    resp.setBody(text);
    client->response(resp, req);
}

// 任务回包是**异步**的(等 cli 跑完), 那时请求对象早没了 —— 只能用 buffer 版本。
// ---------------------------------------------------------------------------
// /api/* 的应用层鉴权(见 JZAgentAuth.h)
//
// 为什么只护 /api/*: 静态页 / JS / css 是"拿到也没用"的东西, 而登录页本身要靠它们
// 才能加载出来 —— 把静态资源也护上, 用户永远看不到可以输入用户名/密码的界面。
//
// 会话 token(随机串, 不是密码)来源优先级:
//   1) cookie  jz_user=...    ← 登录成功后由服务端下发(HttpOnly); 浏览器之后**每个请求**都带
//   2) header  X-JZ-Token: ...   ← 脚本/自动化
//   3) header  Authorization: Bearer ...
// ⚠ **不支持** ?token=<...>: URL 会进浏览器历史 / Referer / 反向代理的 access log,
//   HTTPS 只保护传输过程, 保护不了这些记录。脚本/调试请改用上面两个头。
// ---------------------------------------------------------------------------
// 从请求里取会话 token(cookie > 头); 取不到返回空串
static string tokenFromRequest(const JZHttpRequest &req)
{
    string tk = req.cookie(jzAuthCookieName());
    if (tk.empty())
        tk = req.header("X-JZ-Token");
    if (tk.empty())
    {
        string auth = req.header("Authorization");
        if (auth.size() > 7 && str_toLower(auth.substr(0, 7)) == "bearer ")
            tk = auth.substr(7);
    }
    return tk;
}

string JZAgentHttpServer::sessionTokenOf(const JZHttpRequest &req) const
{
    return tokenFromRequest(req);
}

// ---------------------------------------------------------------------------
// 客户端 IP —— 这是**部署策略**, 归应用层; 框架的 req.remoteAddr() 永远只报 TCP 对端。
//   http.trustProxy=false(默认): 直接用对端地址。
//   http.trustProxy=true: 前面确实挂了 nginx 之类、且监听端口只对反代可达, 才取
//     X-Forwarded-For 首段(多级代理是逗号列表, 最左 = 最初的客户端)。
// 首段必须"看着像 IP"才采用: 这个头完全由客户端控制, 不校验形态就能塞几 KB 垃圾进来,
// 而它会成为 m_authFails 的 key(按 IP 的失败计数) —— 等于把内存放大倍数交给对方。
// ---------------------------------------------------------------------------
static bool looksLikeIpAddress(const string &s)
{
    if (s.empty() || s.size() > 45)   // IPv6 文本形式最长 45 字符
        return false;
    for (size_t i = 0; i < s.size(); i++)
    {
        const char c = s[i];
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                        (c >= 'A' && c <= 'F') || c == '.' || c == ':';
        if (!ok)
            return false;
    }
    return true;
}

static string clientIpOf(const JZHttpRequest &req, const string &peerIp, bool trustProxy)
{
    if (!trustProxy)
        return peerIp;

    const string xff = req.header("X-Forwarded-For");
    if (xff.empty())
        return peerIp;

    const size_t comma = xff.find(',');
    const string first = str_trimmed((comma == string::npos) ? xff : xff.substr(0, comma));
    return looksLikeIpAddress(first) ? first : peerIp;
}

// ---------------------------------------------------------------------------
// CSRF 判定: 这个 /api/* 请求是不是"别的站点"发起的。
//
// 为什么 token 正确还不够: token 存在 cookie 里, 浏览器对**顶层 GET 导航**会自动带上它
// (SameSite=Lax 的例外正是顶层 GET)。于是第三方页面里一句
//   <meta http-equiv="refresh" content="0;url=https://admin:8088/api/agents/stop?name=a1">
// 就能借受害者的登录态停 agent / 删任务 —— 攻击者全程不需要知道 token。
// 前端 cookie 已改 SameSite=Strict, 这里再从服务端判一道, 因为:
//   · Strict 是"浏览器愿意配合"才生效(旧浏览器不认识这个属性, 会退回 None/Lax);
//   · token 也可能走 X-JZ-Token / Authorization 头(脚本), 那条路径没有 cookie 策略 ——
//     服务端统一判来源, 两种来源一个口径。
//
// 判定顺序:
//   1) Sec-Fetch-Site —— 现代浏览器必发, 只有 "cross-site" 算攻击
//      (same-origin / same-site / none=地址栏/书签 都放行);
//   2) 没有它(旧浏览器): 用 Origin / Referer 的 host 与 Host 比;
//   3) 两者都没有(curl / 脚本 / 隐私模式): 放行 —— 非浏览器请求没有"自动携带 cookie"
//      这回事, 带得出 token 就是有权限, 也是自动化脚本的既有用法。
// ---------------------------------------------------------------------------
static bool isCrossSiteRequest(const JZHttpRequest &req)
{
    const string sfs = str_toLower(str_trimmed(req.header("Sec-Fetch-Site")));
    if (!sfs.empty())
        return sfs == "cross-site";

    const string host = str_toLower(str_trimmed(req.header("Host")));
    static const char *kSourceHeaders[] = {"Origin", "Referer"};
    for (const char *name : kSourceHeaders)
    {
        const string v = str_toLower(str_trimmed(req.header(name)));
        if (v.empty())
            continue;
        const size_t scheme = v.find("://");
        if (scheme == string::npos)
            continue;      // "null"(sandbox iframe) 之类: 判不出来, 交给 token
        const size_t slash = v.find('/', scheme + 3);
        const string src = v.substr(scheme + 3,
                                    (slash == string::npos ? v.size() : slash) - scheme - 3);
        if (!src.empty() && src != host)
            return true;
        if (!src.empty())
            return false;  // 同源, 不用再看下一个头
    }
    return false;
}

// 异步回包拿不到当次 req, 由 TaskWaiter/PendingFs 记下 Accept-Encoding 传进来。
static void respondJsonAsync(JZHttpServerClient *client, int code, const Json::Value &v,
                             const string &acceptEncoding = string())
{
    if (!client)
        return;
    JZHttpRespone resp;
    resp.setStatusCode(code);
    resp.setJson(Json::FastWriter().write(v));
    resp.applyContentEncoding(acceptEncoding);
    client->response(resp.toByteArray());
}

static bool parseJsonText(const string &text, Json::Value &out)
{
    Json::Reader reader;
    return reader.parse(text, out) && !out.isNull();
}

// ---------------------------------------------------------------------------
// A2A v1.0 在管理台侧的落地辅助
//   - 内部状态词(running/success/...)一个不改, 只在输出时映射成 TaskState;
//   - events / artifacts / history 在内存里存的是"一行 JSON 字符串", 落盘时组装成数组;
//   - SSE 用 chunked 分块(与 agent_cli 的 /events 同口径), 浏览器与非浏览器客户端都能逐帧读。
// ---------------------------------------------------------------------------
// 只有一套状态: A2A TaskState。cli 上报的 success/failed/cancelled 只在边界映射一次。
static const char *kStateSubmitted = "TASK_STATE_SUBMITTED";
static const char *kStateWorking = "TASK_STATE_WORKING";
static const char *kStateCompleted = "TASK_STATE_COMPLETED";
static const char *kStateFailed = "TASK_STATE_FAILED";
static const char *kStateCanceled = "TASK_STATE_CANCELED";
static const char *kStateRejected = "TASK_STATE_REJECTED";
static const char *kStateUnknown = "TASK_STATE_UNSPECIFIED";

// 任务来源: 管理台的"任务日志"只列 user, agent 内部派活(内置 agent 的工具)不算一条用户任务。
static const char *kOriginUser = "user";
static const char *kOriginAgent = "agent";

static bool isWorkingState(const string &s)
{
    return s == kStateSubmitted || s == kStateWorking ||
           s == "TASK_STATE_INPUT_REQUIRED" || s == "TASK_STATE_AUTH_REQUIRED";
}

static string stateFromResult(const string &status)
{
    if (status == "success")   return kStateCompleted;
    if (status == "cancelled") return kStateCanceled;
    if (status == "rejected")  return kStateRejected;
    if (status == "failed" || status == "timeout") return kStateFailed;
    return kStateUnknown;      // lost / 未知: 结果不确定, 不能当成 completed
}

static string isoTime(long long ms)
{
    if (ms <= 0)
        return string();
    time_t sec = (time_t)(ms / 1000);
    tm tmv;
#ifdef _WIN32
    gmtime_s(&tmv, &sec);
#else
    gmtime_r(&sec, &tmv);
#endif
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tmv);
    return string(buf);
}

// A2A SendMessage 的 Message -> cli /task 需要的纯文本指令(只在这里转换一次)
static string messageText(const Json::Value &body)
{
    const Json::Value &msg = body.get("message", Json::Value::null);
    if (msg.isObject())
    {
        const Json::Value &parts = msg.get("parts", Json::Value::null);
        if (parts.isArray())
        {
            string text;
            for (Json::ArrayIndex i = 0; i < parts.size(); ++i)
            {
                const string one = parts[i].get("text", "").asString();
                if (!text.empty() && !one.empty()) text += "\n";
                text += one;
            }
            return text;
        }
    }
    return string();
}

static string toJsonLine(const Json::Value &v)
{
    string s = Json::FastWriter().write(v);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
}

static Json::Value jsonStringArray(const vector<string> &items)
{
    Json::Value arr(Json::arrayValue);
    for (const auto &s : items)
    {
        Json::Value v;
        arr.append(parseJsonText(s, v) ? v : Json::Value(s));
    }
    return arr;
}

// 只取 [begin, end) 这一段
static Json::Value jsonStringArrayFrom(const vector<string> &items, size_t begin, size_t end)
{
    Json::Value arr(Json::arrayValue);
    if (end > items.size())
        end = items.size();
    for (size_t i = begin; i < end; ++i)
    {
        Json::Value v;
        arr.append(parseJsonText(items[i], v) ? v : Json::Value(items[i]));
    }
    return arr;
}

// 一页事件的起点: 末端 limit 条, 不再往前对齐到 user_msg。
// 对齐会把分页线切在超长单轮的 tool_call/tool_result 中间(页首出现孤立结果块),
// 现在详情与翻页统一按条数分页: 首屏 200 条, 上拉每次额外 100 条。
static size_t eventPageBegin(const vector<string> &/*items*/, size_t end, size_t limit)
{
    if (end <= limit)
        return 0;
    return end - limit;
}

static vector<string> stringsFromJson(const Json::Value &arr)
{
    vector<string> out;
    if (!arr.isArray())
        return out;
    for (Json::ArrayIndex i = 0; i < arr.size(); ++i)
    {
        const Json::Value &v = arr[i];
        out.push_back(v.isString() ? v.asString() : toJsonLine(v));
    }
    return out;
}

// hub 包里的 data 可能是 JSON 对象/字符串, 也可能被上游裁过而不合法; 一律归成 Value,
// 文本太长就截断(事件序列要落库, 一条巨型日志会撑爆 payload_json)。
static Json::Value looseJson(const string &text)
{
    if (text.empty())
        return Json::Value(Json::objectValue);
    Json::Value v;
    if (parseJsonText(text, v))
        return v;
    return Json::Value(text.size() > 4000 ? text.substr(0, 4000) + "…" : text);
}

static string makeSseFrame(const string &event, const string &payload)
{
    string frame;
    if (!event.empty())
        frame += "event: " + event + "\n";
    string data;
    data.reserve(payload.size());
    for (char c : payload)
        data += (c == '\n' || c == '\r') ? ' ' : c;   // SSE 帧里 data 必须单行
    frame += "data: " + data + "\n\n";
    return frame;
}

static string sseChunk(const string &frame)
{
    char head[32];
    snprintf(head, sizeof(head), "%x\r\n", (unsigned)frame.size());
    return string(head) + frame + "\r\n";
}

// 网页专用的"瘦"Task 帧: /tasks 详情页把 SSE 当纯信号, 收到帧自己 GET /api/tasks/detail。
// 完整 Task 快照随 events 累积能到几 MB, 单帧会撑爆 3MB send buffer 被 net 层关连,
// 而 EventSource 自动重连后的首帧又是同一个大帧 —— 于是变成反复拉大包的重连风暴。
// 网页订阅(?slim=1)只发 id/state/eventSeq; 不带 slim 的 A2A 调用方仍拿完整 Task, 语义不变。
static Json::Value makeSlimTaskSignal(const string &taskId, const string &state, Json::Int64 eventSeq)
{
    Json::Value j(Json::objectValue);
    j["id"] = taskId;
    j["state"] = state;
    j["eventSeq"] = eventSeq;
    return j;
}

static const char *stateString(JZCliAgentState s)
{
    switch (s)
    {
        case JZCliAgent_Running:  return "running";
        case JZCliAgent_Starting: return "starting";
        default:                  return "stopped";
    }
}

static Json::Value agentToJson(JZCliServerAgentInstance *inst)
{
    Json::Value j;
    j["name"] = inst->cfg.name;
    j["enabled"] = inst->cfg.enabled;
    j["args"] = Json::arrayValue;
    for (const auto &a : inst->cfg.args)
        j["args"].append(a);
    j["running"] = (inst->state == JZCliAgent_Running);
    j["state"] = stateString(inst->state);
    j["startTime"] = inst->startTime;
    j["stopTime"] = inst->stopTime;
    {
        JZMutexLocker lock(&inst->mutex);
        j["logLines"] = (int)inst->logs.size();
    }
    return j;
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
    // 页面级 JS 运行时: 先停引擎线程(每个 app 一条线程), 再删对象
    delete m_siteRuntime;
    m_siteRuntime = nullptr;

    for (auto &kv : m_agents)
    {
        // inproc: 先让线程退出(join 之后才安全 delete, 否则线程还在跑对象就没了)
        if (kv.second->inproc)
        {
            kv.second->inproc->stop();
            delete kv.second->inproc;
            kv.second->inproc = nullptr;
        }
        delete kv.second;
    }
    m_agents.clear();
    delete m_chat;
    m_chat = nullptr;
}

// 整文件读成文本(证书/私钥/CA 都是 PEM 文本); 读不到返回 false
static bool readTextFile(const string &path, string &out)
{
    out.clear();
    ifstream ifs(path, ios::binary);
    if (!ifs)
        return false;
    stringstream ss;
    ss << ifs.rdbuf();
    out = ss.str();
    return !out.empty();
}

bool JZAgentHttpServer::init(const JZCliServerConfig &config, std::string &error)
{
    m_config = config;
    // 模型清单是 server 的: cli 配置文件里不再有 llm, 连上来之后由我们下发(唯一模型真源)
    m_llm = config.llm;

    // 号池(可选): 配了就在启动时建起来。配错直接启动失败 —— 带病上线只会让每条任务都莫名失败。
    if (!config.poolAccounts.empty())
    {
        std::string poolError;
        if (!m_pool.setAccounts(config.poolAccounts, poolError))
        {
            error = "号池配置有误: " + poolError;
            return false;
        }
        if (!config.poolDefaultModel.empty())
            m_pool.setDefaultModel(config.poolDefaultModel);

        // 下发给 cli 的清单改成"号池里出现过的模型名"(端点取该模型的第一个号):
        // cli 靠它校验模型名/上下文窗口, 真正每次任务用的端点与 token 由借号随任务下发。
        m_llm.models.clear();
        const std::vector<JZPoolAccount> accs = m_pool.snapshot();
        for (size_t i = 0; i < accs.size(); ++i)
            for (size_t k = 0; k < accs[i].models.size(); ++k)
            {
                const JZPoolModel &pm = accs[i].models[k];
                bool dup = false;
                for (size_t x = 0; x < m_llm.models.size(); ++x)
                    if (m_llm.models[x].name == pm.name)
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
                m_llm.models.push_back(lm);
            }
        if (m_llm.selected.empty() || !m_pool.hasModel(m_llm.selected))
            m_llm.selected = m_pool.defaultModel();
    }

    // 数据目录: 空 = <exeDir>/data。任务库/群聊库/ctx/agents.json 全在它下面。
    // 任务库的数据目录由 JZAgentCliServer::loadTaskStore(dataDir()) 在 start() 时设。

    // 账号 + 群聊库: 打不开就直接失败 —— 没有它就是"未初始化", 起来也只能登录不了。
    {
        JZDir dbDir;
        dbDir.mkpath(dataDir());
        m_chat = new JZAgentChatStore(dataDir());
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
    if (m_config.http.sslEnabled)
    {
        if (!readTextFile(m_config.http.certFile, m_httpCertPem))
        {
            error = "HTTPS 已启用, 但读不到服务器证书: " + m_config.http.certFile;
            return false;
        }
        if (!readTextFile(m_config.http.keyFile, m_httpKeyPem))
        {
            error = "HTTPS 已启用, 但读不到服务器私钥: " + m_config.http.keyFile;
            return false;
        }
    }

    // 为每个 agent 配置登记实例。真正的 cli 线程由 spawnAgent 在 hub 起来之后再起
    // (cli 一启动就接管控制面, hub 没起会白报一轮连接失败)。
    for (const auto &ac : m_config.agents)
    {
        auto *inst = new JZCliServerAgentInstance();
        inst->cfg = ac;
        m_agents[ac.name] = inst;
    }

    return true;
}

bool JZAgentHttpServer::start(std::string &error)
{
    m_startTime = JZDateTime::currentMSecsSinceEpoch();

    // 两个端口都是"必须起来"的: 控制面挂了管不了远端 cli, 管理台挂了人什么都看不见。
    // 失败就直接返回, 由 main 打印原因并退出 —— 不带着半死不活的状态进事件循环。
    // 控制面(JZNet)独立成 JZAgentCliServer: 传输 + cli 域业务(收包分发)都在那边;
    // 本类只监听它的信号做 HTTP 域收尾, 不直接碰 hub 包、不反向调 cli 类的业务。
    m_cliLink = new JZAgentCliServer();
    // 接入凭据: 注册表就是本类的 m_known(agents.json), 控制面在**应用层 hello** 时按 agentId
    // 问这里要这台 cli 的 token。返回空 = 未注册/已停用 → hello 直接判失败并断开。
    m_cliLink->setCliTokenProvider([this](const std::string &cliId)
    {
        return cliTokenFor(cliId);
    });
    // 远端节点清单的唯一真源在本类(agents.json / 后台「CLI」页): 控制面只问不存。
    // hello 之后与后台改动时, JZAgentCliServer 拿这份清单发包给对应 cli。
    m_cliLink->setNodeConfigProvider([this](const std::string &agentId)
    {
        std::vector<jz_hub::CliNode> nodes;
        auto it = m_known.find(agentId);
        if (it != m_known.end())
            nodes = it->second.nodes;
        return nodes;
    });
    // 模型清单: 真源在 server 的 config.json(llm 段), cli 配置文件里不再有 llm —— hello 后推一次。
    m_cliLink->setLlmConfigProvider([this]() { return m_llm; });
    // bot 包同一条口径: 真源在 chat.db(bots 表), cli 只是镜像。取数在 http 域(那边能看 botJsonOf)。
    m_cliLink->setBotConfigProvider([this](const std::string &agentId)
    {
        return botPackagesFor(agentId);
    });
    connect(&m_cliLink->sigHello, this, [this](uint64_t conn, const JZHubPackHello &hello)
    {
        onCliHello(conn, hello);
    });
    connect(&m_cliLink->sigAgentGone, this, [this](const std::string &agentId, const std::string &reason)
    {
        handleAgentGone(agentId, reason);
    });
    connect(&m_cliLink->sigTaskEvent, this, [this](const std::string &taskId, const std::string &type,
                                                   const std::string &data, const Json::Value &evData)
    {
        onCliTaskEvent(taskId, type, data, evData);
    });
    connect(&m_cliLink->sigWorkspaceFiles, this, [this](const std::string &userId,
                                                        const std::string &agentId,
                                                        const std::string &rootDir,
                                                        const Json::Value &changes)
    {
        Json::Value v(Json::objectValue);
        v["agentId"] = agentId;
        v["dir"] = rootDir;
        v["changes"] = changes;
        // 按 userId 定向: 同一台 cli 上别人的工作区变动不会推到我的页面
        broadcastPageEventToUser(userId, "workspace_files", v);
    });
    connect(&m_cliLink->sigTaskInputMiss, this, [this](const std::string &taskId, const std::string &text)
    {
        onHubTaskInputMiss(taskId, text);
    });
    connect(&m_cliLink->sigTaskEnd, this, [this](const std::string &taskId, const Json::Value &result)
    {
        onCliTaskEnd(taskId, result);
    });
    connect(&m_cliLink->sigTaskFailed, this, [this](const std::string &taskId, const std::string &state,
                                                    const std::string &error)
    {
        onCliTaskFailed(taskId, state, error);
    });
    connect(&m_cliLink->sigFsResult, this, [this](const JZHubPackFsRes &res)
    {
        onHubFsRes(res);
    });
    connect(&m_cliLink->sigGroupInfoReq, this,
            [this](uint64_t conn, const std::string &reqId, const std::string &channelId)
    {
        onCliGroupInfoReq(conn, reqId, channelId);
    });
    connect(&m_cliLink->sigBotCallReq, this,
            [this](uint64_t conn, const std::string &reqId, const std::string &parentTaskId,
                   const std::string &target, const std::string &text)
    {
        JZHubPackBotCallReq req;
        req.reqId = reqId;
        req.parentTaskId = parentTaskId;
        req.target = target;
        req.text = text;
        onCliBotCallReq(conn, req);
    });
    // 注册表先载盘再开监听: 控制面收到 hello 时要问它要 token, 空表 = 谁都被拒。
    loadAgentStore();
    if (!m_cliLink->startHub(m_config.hub.bind, m_config.hub.port, m_config.hub.token, error))
        return false;
    // 5s 巡检(心跳回收/卡死任务/卡死 fs/鉴权过期/SSE 心跳): 与控制面一起起来
    m_reapTimer = new JZTimer(this);
    connect(&m_reapTimer->sigTimeout, this, [this]()
    {
        m_cliLink->reapDeadConnections();     // 心跳超时的 agent(内部 emit sigAgentGone)
        reapStuckTasks();     // 群聊单轮超时提示 + 无响应超时(判失败/取消在 cli 类)
        runDueSchedules();    // 定时任务到点触发(群聊 × bot, origin='schedule')
        reapStuckFs();        // 远端文件操作卡住(agent 掉线/正在跑任务)不能把 HTTP 挂死
        pruneAuthFails();     // 鉴权失败记录(过期就丢, 别被扫描器撑大)
        flushUserOfflineStates();  // 常连断开宽限期到点: 确认离线并推送
        // 单聊过期文件清理: 要遍历磁盘目录, 不值当 5s 一趟 —— 每小时一次足够
        // (TTL 是按天算的, 晚删一小时没人看得出)。
        {
            const int64_t nowTick = (int64_t)JZPlatform::getTickCountMs();
            if (nowTick - m_lastDmReapTick >= 3600 * 1000)
            {
                m_lastDmReapTick = nowTick;
                reapDmFiles();
                reapTaskFiles();      // 控制台任务文件: 同一条巡检, 同一套 TTL 判定
            }
        }
        // 顺便当 SSE 心跳: 网页靠"20s 收不到任何帧"判断下行断了(前端 EVT_LAST)
        broadcastAgentEvent();
        // 主机在线/工作目录随任务变化: 页面不再 15s 轮询 /api/projects
        broadcastProjectsEvent();
    });
    m_reapTimer->start(5000);
    if (!startHttp(error))   // 后台网页 + 管理 API
        return false;

    for (const auto &kv : m_agents)
        if (kv.second->cfg.enabled)
            spawnAgent(kv.first);
    return true;
}

// ---------------------------------------------------------------------------
// 收包分发已拆到 JZAgentCliServer(见 JZAgentCliServer.h): 传输 + cli 域业务
// 都在那边(hello 顶旧/登记/回 ack、心跳、事件解压、终态解析、在线状态维护)。
// 本类只监听它的信号做 HTTP 域收尾 —— 任务记录、群聊、bot 缓存/档案/SSE、挂起请求回包。
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onCliHello(uint64_t conn, const JZHubPackHello &hello)
{
    JZCliServerOnlineAgent *agent = m_cliLink->agentOf(conn);
    if (!agent)
        return;

    // 更新注册表里的那一条(离线后列表仍然认得出这台)。
    // ⚠ 只更新、不新建: 表里没有的 cli 在 hello 校验时就被拒了, 不存在"见过就记一条"。
    KnownAgent known;
    known.agentId = agent->agentId;
    known.name = agent->name;
    known.version = agent->version;
    known.rootDir = agent->rootDir;
    known.project = agent->project;
    known.modelName = agent->modelName;
    known.modelWindows = agent->modelWindows;   // 离线时控制台的模型下拉靠这份
    known.lastSeen = JZDateTime::currentMSecsSinceEpoch();
    touchKnown(known);
    broadcastAgentEvent();      // 网页常连: 立刻推一份 agent 列表
    // bot 上线: 群成员列表里的"离线"要跟着变(所有空间都受影响, 逐个推)
    if (m_chat)
    {
        vector<JZChatSpace> sps = m_chat->listSpaces();
        for (auto &sp : sps)
            chatPushBotStates(sp.id);
    }
}

void JZAgentHttpServer::onCliTaskEvent(const std::string &taskId, const std::string &type,
                                       const std::string &data, const Json::Value &evData)
{
    // 任务记录(含 ctx 增量/reply 合并)已由 cli 通信类落好; 这里只做 HTTP 域收尾:
    // SSE 推这一条原始分片 + 群聊按字段取值(reply.text / error.text)。
    JZAgentCliServer::TaskRecord *r = m_cliLink->findTask(taskId);
    if (r)
    {
        Json::Value v = looseJson(data);
        Json::Value wire(Json::objectValue);
        wire["seq"] = r->eventSeq;
        wire["at"] = (Json::Int64)JZDateTime::currentMSecsSinceEpoch();
        wire["type"] = type;
        if (v.isObject() && v["id"].isString() && !v["id"].asString().empty())
            wire["id"] = v["id"];   // tool_call/tool_result: ToolCall 的 id
        wire["data"] = v;
        broadcastTaskEvent(taskId, "status_update", toJsonLine(wire), r->eventSeq);
    }
    // evData 由 cli 通信类解过, 解不开就是纯文本事件(Json::Value(data))。
    chatOnTaskEvent(taskId, type, evData);
}

// ---------------------------------------------------------------------------
// 号池接线: 借号(下发端点) / 结算(回填成本与成败) / 退租(没发出去)
// ---------------------------------------------------------------------------

bool JZAgentHttpServer::injectTaskLlm(const std::string &taskId, Json::Value &cliBody,
                                      std::string &error)
{
    if (m_pool.empty())
        return true;   // 没配号池: 沿用 llm 清单(老路径)

    // 模型名: 任务指定 > bot 固定模型 > 号池默认(bot 只要声明模型名, 端点在这里选)
    std::string model = cliBody.get("modelName", "").asString();
    if (model.empty() && cliBody.isMember("botConfig") && cliBody["botConfig"].isObject())
        model = cliBody["botConfig"].get("model", "").asString();
    if (model.empty())
        model = m_pool.defaultModel();
    if (model.empty())
    {
        error = "号池里没有可用模型(给 pool.accounts[].models 配一条)";
        return false;
    }

    // 粘性键 = 会话(contextId): 多轮对话落在同一个号上才吃得到 prompt cache。
    std::string sessionKey;
    if (JZAgentCliServer::TaskRecord *rec = m_cliLink->findTask(taskId))
        sessionKey = rec->contextId;
    if (sessionKey.empty())
        sessionKey = taskId;

    const std::string botId = cliBody.get("bot", "").asString();
    std::string borrowError;
    const JZAccountLease lease = m_pool.borrow(botId, sessionKey, model,
                                               m_config.poolMaxInflight, borrowError);
    if (!lease.valid)
    {
        error = borrowError;
        return false;
    }
    if (lease.modelInfo.contextWindow <= 0)
    {
        m_pool.release(lease.accountName);
        error = "模型 " + model + " 在号 " + lease.accountName + " 上没有配 contextWindow";
        return false;
    }

    Json::Value llm(Json::objectValue);
    llm["name"] = model;
    llm["url"] = lease.url;
    llm["token"] = lease.token;
    llm["contextWindow"] = lease.modelInfo.contextWindow;
    llm["thinking"] = lease.modelInfo.thinking;
    llm["vision"] = lease.modelInfo.vision;
    cliBody["llm"] = llm;
    cliBody["modelName"] = model;          // 让 cli 的 selectedModel 与借到的号一致
    m_taskAccount[taskId] = lease.accountName;
    if (JZAgentCliServer::TaskRecord *rec = m_cliLink->findTask(taskId))
        rec->accountName = lease.accountName;   // 任务记录里能看到"这条跑在哪个号"
    return true;
}

void JZAgentHttpServer::settleTaskAccount(const std::string &taskId)
{
    std::map<std::string, std::string>::iterator it = m_taskAccount.find(taskId);
    if (it == m_taskAccount.end())
        return;   // 这条任务没借号(号池没启用 / 早期就拒了)
    const std::string accName = it->second;
    m_taskAccount.erase(it);

    JZAgentCliServer::TaskRecord *rec = m_cliLink->findTask(taskId);
    // 取消 / 被拒 / 结果未知: 任务根本没拿模型跑起来(用户点了停、参数不对、cli 早期拒绝),
    // 都不是号的错 —— 只退租, 不冷却。只有真的跑过并失败才计入号的健康度。
    const std::string state = rec ? rec->state : std::string();
    if (state == "TASK_STATE_CANCELED" || state == "TASK_STATE_REJECTED" ||
        state == "TASK_STATE_UNSPECIFIED")
    {
        m_pool.release(accName);
        return;
    }

    JZAccountUsage usage;
    usage.success = (rec && rec->state == "TASK_STATE_COMPLETED");
    if (rec && rec->billing.isObject())
    {
        usage.cost = rec->billing.get("cost", 0).asDouble();
        usage.requests = rec->billing.get("requests", 0).asInt();
    }
    if (!usage.success)
        usage.error = rec ? rec->error : std::string("任务未完成");
    // "要不要换号"由下一次 borrow 决定, 这里只负责把状态喂回去
    const JZResult<bool> r = m_pool.settle(accName, usage);
    if (r.isError())
        jzWarning() << "号池结算失败:" << r.errorMessage().c_str() << " task=" << taskId.c_str();
}

void JZAgentHttpServer::releaseTaskAccount(const std::string &taskId)
{
    std::map<std::string, std::string>::iterator it = m_taskAccount.find(taskId);
    if (it == m_taskAccount.end())
        return;
    m_pool.release(it->second);
    m_taskAccount.erase(it);
}

void JZAgentHttpServer::onCliTaskEnd(const std::string &taskId, const Json::Value &result)
{
    // 记录/计费/终态已由 cli 通信类落好; 这里做 SSE 终态 + 群聊回帖 + 挂起请求回包。
    settleTaskAccount(taskId);   // 号池: 成本/成败回填(要在 billing 算完之后)
    JZAgentCliServer::TaskRecord *rec = m_cliLink->findTask(taskId);
    if (rec)
    {
        Json::Value tail(Json::objectValue);
        tail["state"] = rec->state;
        tail["error"] = rec->error;
        tail["verifyRounds"] = rec->rounds;
        tail["artifacts"] = (int)rec->artifacts.size();
        broadcastTaskEvent(taskId, "task_end", toJsonLine(tail), rec->eventSeq);
        broadcastTaskEvent(taskId, "artifact_update",
                           toJsonLine(jsonStringArray(rec->artifacts)), rec->eventSeq);
        finishTaskStreams(taskId);
    }
    // 群聊派出去的活: 把累积的 reply 落成一条 bot 消息(不在这里就永远只在 typing)
    chatFinishRun(taskId);
    // 这条是 bot 互派的子任务 -> 让父 bot 接着走一轮(异步回收端)
    chatWakeParent(taskId);

    // 先把同步等待方摘下来, 并抓一份"这一轮终态"的快照 —— 下面的补录会把同一个 taskId
    // 接着开成新一轮(recordContinue), 再拿 rec 现算就把回包状态写成 SUBMITTED 了。
    auto pit = m_taskWaiters.find(taskId);
    const bool hasWaiter = (pit != m_taskWaiters.end());
    TaskWaiter pt;
    Json::Value doneJson;
    if (hasWaiter)
    {
        pt = pit->second;
        m_taskWaiters.erase(pit);
        doneJson = rec ? m_cliLink->taskJson(*rec) : Json::Value(Json::objectValue);
    }

    // 竞态窗口漏掉的插队消息: 任务已终态, 补 recordContinue。
    // ⚠ 必须在 waiter 判断之前 —— 群聊派活走 submitTask(body, nullptr) 不登记 waiter,
    //   放到 return 后面的话正常 COMPLETED 永远补不上(只有失败路径 onCliTaskFailed 能补)。
    flushTaskMissInputs(taskId);

    if (!hasWaiter)
    {
        jzInfo().noquote().nospace() << "任务结束(无提交方在等): " << taskId;
        return;
    }

    // 同步等待方拿到的也是 A2A Task, 与 GetTask / SubscribeToTask 同一形状
    respondJsonAsync(pt.client, 200, doneJson, pt.acceptEncoding);
    jzInfo().noquote().nospace() << "任务完成: " << taskId << "  agent=" << pt.agentId
                                 << "  state=" << (rec ? rec->state : string(kStateUnknown));
}

void JZAgentHttpServer::onCliTaskFailed(const std::string &taskId, const std::string &state,
                                        const std::string &error)
{
    // 失败记录已由 cli 通信类落好; 这里只推 SSE 终态 + 补竞态窗口漏掉的插队消息。
    settleTaskAccount(taskId);   // 号池: 失败/超时也要结算(该冷却的冷却)
    JZAgentCliServer::TaskRecord *rec = m_cliLink->findTask(taskId);
    if (rec)
    {
        Json::Value tail(Json::objectValue);
        tail["state"] = state;
        tail["error"] = error;
        broadcastTaskEvent(taskId, "task_end", toJsonLine(tail), rec->eventSeq);
        finishTaskStreams(taskId);
    }
    flushTaskMissInputs(taskId);
    // 子任务失败/超时同样要回执给父 bot(否则父 bot 会永远等一个它不知道的死活)
    chatWakeParent(taskId);
}

// ---------------------------------------------------------------------------
// 远端文件操作: 把 op 转给 cli, 等它回包(fsRes)再回 HTTP
// ---------------------------------------------------------------------------
bool JZAgentHttpServer::fsForward(const string &agentId, const string &op, const Json::Value &body,
                                 JZHttpServerClient *client, const string &kind, string &error,
                                 const string &acceptEncoding)
{
    error.clear();

    const uint64_t conn = m_cliLink->connOf(agentId);
    if (conn == 0 || !m_cliLink->hasHub())
    {
        error = "没有在线的 agent: " + agentId;
        return false;
    }
    JZHubPackFsReq req;
    req.reqId = "fs" + to_string(++m_fsSeq) + "-" + to_string(JZPlatform::getTickCountMs());
    req.op = op;
    {
        // jz_hub_protocol_pb 的 JSON operator>> 是按**必填成员**读的: 少一个字段就 makeError,
        // 后面字段全不读。HTTP 侧每个 op 只带自己要用的字段(如 rename 不带 maxBytes),
        // 直接喂给生成器会让 root/dir/name 全丢 —— 表现就是远端 rename/create 报"缺少 root/path/name"。
        // 这里先把 FsReqBody 的全部字段补齐(缺省值), 再走同一份生成代码。
        Json::Value full(body);
        if (!full.isObject())
            full = Json::Value(Json::objectValue);
        if (!full.isMember("path")) full["path"] = "";
        if (!full.isMember("defaultDir")) full["defaultDir"] = "";
        if (!full.isMember("maxBytes")) full["maxBytes"] = (Json::Int64)0;
        if (!full.isMember("root")) full["root"] = "";
        if (!full.isMember("dir")) full["dir"] = "";
        if (!full.isMember("name")) full["name"] = "";
        if (!full.isMember("kind")) full["kind"] = "";
        JZJsonStream bs(&full);
        bs >> req.body;
        if (bs.isError())
        {
            error = "文件操作参数序列化失败: " + bs.errorString();
            return false;
        }
    }

    PendingFs p;
    p.op = op;
    p.agentId = agentId;
    p.client = client;
    p.kind = kind;
    p.acceptEncoding = acceptEncoding;
    p.deadline = JZPlatform::getTickCountMs() + 8000;   // 远端 cli 可能正在跑任务, 给 8s
    m_pendingFs[req.reqId] = p;

    // 提交方提前断开: 只丢回包通道, 别把悬空指针留到回包那一刻
    if (client)
    {
        connect(static_cast<JZSignal<JZObject*>*>(&client->sigDestroyed), this, [this](JZObject *obj)
        {
            for (auto &kv : m_pendingFs)
                if (kv.second.client == static_cast<JZHttpServerClient *>(obj))
                    kv.second.client = nullptr;
        });
    }

    jzInfo().noquote().nospace() << "远端文件操作: " << op << " -> " << agentId
                                 << "  req=" << req.reqId;
    m_cliLink->sendPack(conn, &req);
    return true;
}

int JZAgentHttpServer::fsRoute(JZHttpServerClient *client, const JZHttpRequest &req,
                              const string &agentId, const string &op, const Json::Value &body,
                              const string &kind)
{
    // 没指定 agent: 文件就在 server 本机, 直接读盘
    if (agentId.empty())
        return 0;

    // 指定了 agent 就必须在**它那台机器**上执行: 离线不能悄悄回落到 server 本机的同名路径
    if (m_cliLink->connOf(agentId) == 0)
    {
        respondJson(client, req, 503, Json::Value("agent 不在线: " + agentId));
        return 2;
    }

    string error;
    if (!fsForward(agentId, op, body, client, kind, error, req.header("Accept-Encoding")))
    {
        respondJson(client, req, 503, Json::Value(error));
        return 2;
    }
    return 1;                        // 已转发, 等 fsRes 回包
}

void JZAgentHttpServer::onHubFsRes(const JZHubPackFsRes &res)
{
    auto it = m_pendingFs.find(res.reqId);
    if (it == m_pendingFs.end())
        return;                     // 已经超时回过 504, 或提交方断了
    PendingFs p = it->second;
    m_pendingFs.erase(it);
    if (!p.client)
        return;

    const string body(res.body.constData(), res.body.size());

    if (!res.ok)
    {
        Json::Value e(Json::objectValue);
        e["error"] = res.error.empty() ? string("远端文件操作失败") : res.error;
        respondJsonAsync(p.client, 404, e, p.acceptEncoding);
        return;
    }

    if (p.kind == "raw")
    {
        // 与本地 /api/fs/raw 完全一样的响应形状(前端按 X-File-Size 判断截断)
        JZHttpRespone resp;
        resp.setStatusCode(200);
        resp.setContentType("application/octet-stream");
        resp.setHeader("Cache-Control", "no-store");
        resp.setHeader("X-File-Size", to_string((long long)res.size));
        resp.setHeader("X-File-Mtime", to_string((long long)res.mtime));
        if (res.truncated)
            resp.setHeader("X-File-Truncated", "1");
        resp.setBody(body);
        resp.applyContentEncoding(p.acceptEncoding);
        p.client->response(resp.toByteArray());
        return;
    }

    // list / create / rename / delete: 回包是结构体的 JZDataStream 二进制, 在这里解成网页要的 JSON
    Json::Value j(Json::objectValue);
    JZByteArray buf(res.body.constData(), res.body.size());
    JZDataStream ds(&buf);
    if (p.op == "list")
    {
        jz_hub::FsListResult list;
        ds >> list;
        j = hubJsonOf(list);
    }
    else
    {
        jz_hub::FsChangeResult change;
        ds >> change;
        j["ok"] = true;
        j["path"] = change.path;
        j["kind"] = change.kind;
    }
    if (ds.isError())
    {
        Json::Value e(Json::objectValue);
        e["error"] = "cli 返回的文件结果解不开(协议不匹配?)";
        respondJsonAsync(p.client, 502, e, p.acceptEncoding);
        return;
    }
    respondJsonAsync(p.client, 200, j, p.acceptEncoding);
}

// ---------------------------------------------------------------------------
// 群信息查询(cli 的 group_info 工具): 查聊天库组 JSON 回 ack。
// 数据都在 server 侧(群名/成员/最近记录/文件空间), cli 只转发不落业务。
// ---------------------------------------------------------------------------

// 群空间目录扫描: 递归列出 <dir> 下所有文件, rel 是相对群目录的路径("default/x.html")。
// left 是剩余条数预算(调用方给的硬上限), 到 0 就停 —— 结果要进提示词, 不能无界。
static void collectSpaceFiles(const string &dir, const string &rel, Json::Value &out, int &left)
{
    if (left <= 0)
        return;
    JZDir d(dir);
    if (!d.exists())
        return;
    std::vector<JZFileInfo> list =
        d.entryInfoList(JZDir::Files | JZDir::Dirs | JZDir::NoDotAndDotDot);
    for (size_t i = 0; i < list.size() && left > 0; ++i)
    {
        const string name = list[i].fileName();
        if (name.empty() || name[0] == '.')
            continue;                       // 隐藏文件/临时文件不进清单
        const string childRel = rel.empty() ? name : rel + "/" + name;
        if (list[i].isDir())
        {
            collectSpaceFiles(list[i].filePath(), childRel, out, left);
            continue;
        }
        if (!list[i].isFile())
            continue;
        Json::Value o(Json::objectValue);
        o["path"] = childRel;
        o["size"] = list[i].size();
        o["mtime"] = (Json::Int64)list[i].lastModified();
        out.append(o);
        --left;
    }
}

void JZAgentHttpServer::onCliGroupInfoReq(uint64_t conn, const std::string &reqId,
                                          const std::string &channelId)
{
    JZHubPackGroupInfoAck ack;
    ack.reqId = reqId;

    // 归属校验: 控制面口令是全局的, 但群信息(含群历史)是客户数据, 只允许
    // "本 agent 有 bot 在这个群里"的 cli 查, 避免一个 cli 拿别的 channelId 读别的群。
    const JZCliServerOnlineAgent *ag = m_cliLink->agentOf(conn);
    if (!ag || ag->agentId.empty())
    {
        ack.ok = false;
        ack.error = "无法识别发起查询的 agent";
        m_cliLink->sendPack(conn, &ack);
        return;
    }
    if (!chatAgentInChannel(channelId, ag->agentId))
    {
        ack.ok = false;
        ack.error = "本 agent 没有 bot 在这个群里, 不能查群信息";
        m_cliLink->sendPack(conn, &ack);
        return;
    }

    Json::Value info;
    std::string error;
    if (buildGroupInfo(channelId, info, error))
    {
        ack.ok = true;
        JZJsonStream is(&info);
        is >> ack.info;    // 群信息本体在聊天库(JSON 模型), 这里是控制面唯一的一次转换
    }
    else
    {
        ack.ok = false;
        ack.error = error;
    }
    m_cliLink->sendPack(conn, &ack);
}

// 该 agent 是否有 bot 在这个群里(群信息查询的归属校验)。
bool JZAgentHttpServer::chatAgentInChannel(const std::string &channelId,
                                           const std::string &agentId) const
{
    if (!m_chat || channelId.empty() || agentId.empty())
        return false;
    const string spaceId = chatSpaceOfChannel(channelId);
    if (spaceId.empty())
        return false;
    vector<pair<string, string> > ms = m_chat->spaceMembers(spaceId);
    for (auto &kv : ms)
    {
        if (kv.first != "bot")
            continue;
        Json::Value bot;
        string aid, bid;
        if (findBot(kv.second, bot, aid, bid) && aid == agentId)
            return true;
        // 上报清单里没有(离线/新 agent 未 hello): 按 botKey = <agentId>#<botId> 兜底
        if (kv.second.rfind(agentId + "#", 0) == 0)
            return true;
    }
    return false;
}

bool JZAgentHttpServer::buildGroupInfo(const std::string &channelId, Json::Value &info,
                                       std::string &error) const
{
    error.clear();
    info = Json::Value(Json::objectValue);
    if (!m_chat || !m_chat->isOpen())
    {
        error = "群聊服务未就绪";
        return false;
    }
    JZChatChannel ch;
    if (!m_chat->findChannel(channelId, ch))
    {
        error = "没有这个群: " + channelId;
        return false;
    }
    info["channelId"] = channelId;
    info["channelName"] = ch.isDm() ? string("单聊") : ch.name;
    info["description"] = ch.description;   // 群简介: 让 agent 通过 group_info 也能看到群定位

    // 群成员: user 用账号名, bot 用上报清单里的名字
    Json::Value members(Json::arrayValue);
    const string spaceId = chatSpaceOfChannel(channelId);
    // 单聊的成员在 channel_members(单聊没有 space): 不补这一段, bot 在单聊里 group_info
    // 会看到"群里一个人都没有"。
    const vector<pair<string, string> > dmMembers =
        ch.isDm() ? m_chat->channelMembers(channelId)
                  : vector<pair<string, string> >();
    const vector<pair<string, string> > ms = spaceId.empty() ? dmMembers
                                                             : m_chat->spaceMembers(spaceId);
    {
        for (size_t i = 0; i < ms.size(); ++i)
        {
            const pair<string, string> &kv = ms[i];
            Json::Value o(Json::objectValue);
            o["kind"] = kv.first;
            o["id"] = kv.second;
            if (kv.first == "user")
            {
                JZChatUser u;
                if (m_chat->findUser(kv.second, u))
                    o["name"] = u.name;
                else
                    o["name"] = kv.second;
            }
            else
            {
                Json::Value bot;
                string aid, bid;
                if (findBot(kv.second, bot, aid, bid))
                    o["name"] = bot.get("name", bid).asString();
                else
                    o["name"] = kv.second;
            }
            members.append(o);
        }
    }
    info["members"] = members;

    // 最近群聊记录(升序, 最后 50 条): senderName + text, 就是网页聊天区看到的样子
    Json::Value messages(Json::arrayValue);
    vector<JZChatMessage> msgs = m_chat->listMessages(channelId, -1, -1, 50);
    for (size_t i = 0; i < msgs.size(); ++i)
    {
        Json::Value o(Json::objectValue);
        o["senderKind"] = msgs[i].senderKind;
        o["senderName"] = msgs[i].senderName;
        o["text"] = msgs[i].text;
        // 用 string 传时间: JZJsonStream 的 int64 严格模式不认 JsonCpp 的 uintValue(大正数)
        o["createdAt"] = to_string((long long)msgs[i].createdAt);
        messages.append(o);
    }
    info["messages"] = messages;

    // 群文件空间: 产物本来就在群里(每个群一个目录), 所以"有哪些文件 / 链接怎么拼"属于群信息:
    // agent 查一次就能引用已有产物, 不需要额外的"发布/分享"动作。这里给
    //   remoteBase    file_sync 的 remote 前缀
    //   downloadBase  下载前缀(配了 http.publicBase = 绝对地址; 否则是站内相对路径)
    //   files[]       现存的文件(path 相对 remoteBase 的上一级, 即 "default/report.html")
    Json::Value fs(Json::objectValue);
    fs["remoteBase"] = chatSpaceRemoteBase();
    const string dlBase = chatSpaceDownloadBase(channelId, m_config.http.publicBase);
    fs["downloadBase"] = dlBase;

    Json::Value files(Json::arrayValue);
    const string root = m_cliLink ? m_cliLink->spaceRootDir() : string();
    if (!root.empty())
    {
        int left = 200;                       // 扫描上限: 群信息是提示词素材, 不能无界
        collectSpaceFiles(root + "/" + channelId, "", files, left);
        // 新文件在前(按 mtime 降序), 最近的产物就是 agent 最可能要引用的
        std::vector<Json::Value> tmp;
        for (Json::ArrayIndex i = 0; i < files.size(); ++i)
            tmp.push_back(files[i]);
        std::sort(tmp.begin(), tmp.end(), [](const Json::Value &a, const Json::Value &b) {
            return a["mtime"].asInt64() > b["mtime"].asInt64();
        });
        for (Json::ArrayIndex i = 0; i < (Json::ArrayIndex)tmp.size(); ++i)
        {
            // 下载前缀只有配上 publicBase 才是绝对地址; 相对路径不编 url, 免得给出点不开的链接
            if (!dlBase.empty() && dlBase[0] != '/')
                tmp[i]["url"] = dlBase + tmp[i]["path"].asString();
            files[i] = tmp[i];
        }
    }
    fs["files"] = files;
    info["fileSpace"] = fs;
    return true;
}

string JZAgentHttpServer::chatSpaceRemoteBase() const
{
    return "default/";
}

string JZAgentHttpServer::chatSpaceDownloadBase(const string &channelId,
                                                const string &publicBase) const
{
    return publicBase + "/space/" + channelId + "/";
}

string JZAgentHttpServer::chatPublicBase(const JZHttpRequest &req) const
{
    // 配了固定对外基址就用它: 反代改写 Host / 端口映射不一致时, 请求头里的 Host 不是
    // 用户实际访问的地址。
    if (!m_config.http.publicBase.empty())
        return m_config.http.publicBase;

    const string host = req.header("Host");
    if (host.empty())
        return string();                 // 拿不到 Host 就退回站内相对路径, 至少浏览器里还能点

    string scheme = m_config.http.sslEnabled ? "https" : "http";
    if (m_config.http.trustProxy)
    {
        // 反代终止 TLS 时本进程看到的是明文; 只有显式信任代理才采信它写的协议。
        // 值可能是 "https, http" 这种链, 只取第一段。
        string proto = req.header("X-Forwarded-Proto");
        const size_t comma = proto.find(',');
        if (comma != string::npos)
            proto = proto.substr(0, comma);
        const size_t b = proto.find_first_not_of(" \t");
        const size_t e = proto.find_last_not_of(" \t");
        proto = (b == string::npos) ? string() : proto.substr(b, e - b + 1);
        if (proto == "http" || proto == "https")
            scheme = proto;
    }
    return scheme + "://" + host;
}

// 超时清扫(由 5s 巡检调用): 远端 cli 掉线/卡住时不能把 HTTP 请求一直挂着
void JZAgentHttpServer::reapStuckFs()
{
    if (m_pendingFs.empty())
        return;

    const int64_t now = JZPlatform::getTickCountMs();
    vector<string> dead;
    for (auto &kv : m_pendingFs)
        if (kv.second.deadline > 0 && now > kv.second.deadline)
            dead.push_back(kv.first);

    for (const auto &id : dead)
    {
        auto it = m_pendingFs.find(id);
        if (it == m_pendingFs.end())
            continue;
        JZHttpServerClient *c = it->second.client;
        const string acceptEncoding = it->second.acceptEncoding;
        m_pendingFs.erase(it);
        if (!c)
            continue;
        Json::Value e(Json::objectValue);
        e["error"] = "远端 agent 响应超时(可能正在跑任务或已掉线)";
        respondJsonAsync(c, 504, e, acceptEncoding);
    }
}

// agent 掉线收尾(三条来路: socket 断开 / 心跳超时 / 同 agentId 新连接顶替):
// 连接表已由 cli 通信类清理并 emit sigAgentGone, 这里只做 HTTP 域业务收尾。
void JZAgentHttpServer::handleAgentGone(const string &agentId, const string &reason)
{
    jzWarning().noquote().nospace() << "cli 掉线: " << agentId << " (" << reason << ")";
    failPendingTasksOf(agentId, "agent " + agentId + " " + reason + ", 任务结果未知");

    // 还在非终态(异步模式没有提交方在等)的任务也要标死: 否则历史里会永远停在 working
    vector<string> running;
    for (const auto &kv : m_cliLink->tasks())
        if (kv.second.agentId == agentId && isWorkingState(kv.second.state))
            running.push_back(kv.first);
    for (const auto &id : running)
        m_cliLink->recordFail(id, kStateUnknown, "agent " + agentId + " " + reason + ", 结果未知");

    broadcastAgentEvent();          // 网页常连: 立刻推一份 agent 列表
    // bot 掉线: 成员列表里这批 bot 全部转"离线"(它的 run 也已被下面 recordFail 判死)
    if (m_chat)
    {
        vector<JZChatSpace> sps = m_chat->listSpaces();
        for (auto &sp : sps)
            chatPushBotStates(sp.id);
    }
}

// 5s 巡检: 群聊单轮超时提示(这里做) + 无响应超时(判失败/取消在 cli 通信类)。
void JZAgentHttpServer::reapStuckTasks()
{
    if (m_config.http.chatTurnTimeoutMs > 0)
    {
        const int64_t nowEpoch = (int64_t)JZDateTime::currentMSecsSinceEpoch();
        for (auto it = m_cliLink->tasks().begin(); it != m_cliLink->tasks().end(); ++it)
        {
            const JZAgentCliServer::TaskRecord &rec = it->second;
            if (rec.origin != "chat" || !isWorkingState(rec.state))
                continue;
            if (m_turnTimeoutNotified.count(rec.taskId))
                continue;
            if (nowEpoch - rec.startMs < m_config.http.chatTurnTimeoutMs)
                continue;
            m_turnTimeoutNotified.insert(rec.taskId);
            // 收尾时标记: bot 被强制收尾后回的那个"总结"不是正常答复, 落库消息带 status=timeout
            m_chatInterruptStatus[rec.taskId] = "timeout";
            const uint64_t conn = m_cliLink->connOf(rec.agentId);
            if (conn != 0 && m_cliLink->hasHub())
            {
                // 与语义打断同一个包, 只是提示词不同: cli 侧 abortRun + 禁工具 + 起收尾轮
                JZHubPackTaskInterrupt tt;
                tt.taskId = rec.taskId;
                tt.text = "执行时间过长，是否遇到困难？请简单总结当前任务状态、遇到的困难以及下一步计划，不要调用工具。";
                m_cliLink->sendPack(conn, &tt);
            }
        }
    }

    // cli 判超时并 recordFail + 取消; 这里只给挂起请求回 504(与 GetTask 同形状)
    for (const string &taskId : m_cliLink->reapStuckTasks())
    {
        auto w = m_taskWaiters.find(taskId);
        if (w == m_taskWaiters.end())
            continue;
        TaskWaiter pt = w->second;
        m_taskWaiters.erase(w);
        JZAgentCliServer::TaskRecord *rec = m_cliLink->findTask(taskId);
        respondJsonAsync(pt.client, 504,
                         rec ? m_cliLink->taskJson(*rec) : Json::Value(Json::objectValue),
                         pt.acceptEncoding);
    }

    // bot 互派: 子任务结束时父 bot 还在收尾(常见于秒级子任务)的重试队列
    chatRetryBotWakes();

    // 「停止执行」的兜底: cli 迟迟不回终态(取消被卡住/正在跑长工具)时, 15s 后先把群里
    // 这一轮收掉 —— 已产出的正文照常落成消息。任务本身仍归 cli 通信类的无响应超时判死,
    // 这里不替它 recordFail(它可能还在真跑, 贸然判死会让回来的结果无处可落)。
    if (!m_chatRuns.empty())
    {
        const int64_t nowMs = (int64_t)JZDateTime::currentMSecsSinceEpoch();
        vector<string> stuck;
        for (auto &rk : m_chatRuns)
            if (rk.second.stopping && rk.second.stopAt > 0 && nowMs - rk.second.stopAt > 15000)
                stuck.push_back(rk.first);
        for (size_t i = 0; i < stuck.size(); ++i)
        {
            jzWarning().noquote() << "停止执行超时收尾:" << stuck[i].c_str();
            chatFinishRun(stuck[i]);
        }
    }

    // 兜底收尾记录: 正常几百毫秒后就被真终态清掉; 任务一直不回终态时靠这里过期, 不攒内存。
    if (!m_chatClosedTasks.empty())
    {
        const int64_t nowMs3 = (int64_t)JZDateTime::currentMSecsSinceEpoch();
        for (auto it = m_chatClosedTasks.begin(); it != m_chatClosedTasks.end();)
        {
            if (nowMs3 - it->second > 600000)
                it = m_chatClosedTasks.erase(it);
            else
                ++it;
        }
    }
}

void JZAgentHttpServer::failPendingTasksOf(const string &agentId, const string &error)
{
    for (auto it = m_taskWaiters.begin(); it != m_taskWaiters.end(); )
    {
        if (it->second.agentId != agentId)
        {
            ++it;
            continue;
        }
        TaskWaiter pt = it->second;
        it = m_taskWaiters.erase(it);

        // 对提交方是 502; 历史必须保留"结果未知"
        m_cliLink->recordFail(pt.taskId, kStateUnknown, error);
        JZAgentCliServer::TaskRecord *rec = m_cliLink->findTask(pt.taskId);
        respondJsonAsync(pt.client, 502,
                         rec ? m_cliLink->taskJson(*rec) : Json::Value(Json::objectValue),
                         pt.acceptEncoding);
    }
}

// ---------------------------------------------------------------------------
// 任务记录: server 侧历史(SQLite 实现在 JZAgentTaskStore)
//   在线快照 onlineAgentsJson 已随在线表归 JZAgentCliServer, 这里只经 m_cliLink 取。
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// cli 注册表: agents.json(整文件重写, 数量很小)
//   一条记录 = 一台**已注册**的 cli: 展示信息(hello 抄回来的) + 节点清单 + 接入凭据(token/enabled)。
//   没有"未注册档案"这种状态: 表里没有这台 = 它连不上, 也不会因为连过一次就多出一条。
//   ⚠ token 必须可逆存(控制面要拿它派生密钥), 所以是明文 + 文件 600; API 从不回 token。
// ---------------------------------------------------------------------------
void JZAgentHttpServer::loadAgentStore()
{
    m_agentFile = dataDir() + "/agents.json";

    ifstream ifs(m_agentFile, ios::binary);
    if (!ifs)
        return;

    stringstream ss;
    ss << ifs.rdbuf();
    Json::Value root;
    if (!parseJsonText(ss.str(), root) || !root.isArray())
    {
        jzWarning() << "agents.json 解析失败, 先忽略:" << m_agentFile;
        return;
    }

    for (Json::ArrayIndex i = 0; i < root.size(); ++i)
    {
        const Json::Value &j = root[i];
        KnownAgent a;
        a.agentId = j.get("agentId", "").asString();
        if (a.agentId.empty())
            continue;
        // 注册凭据: 没有 token 的记录没有任何意义(连不上、也不该存在), 直接丢掉不载入
        a.token = j.get("token", "").asString();
        if (a.token.empty())
            continue;
        a.enabled = j.get("enabled", false).asBool();
        a.name = j.get("name", "").asString();
        a.version = j.get("version", "").asString();
        a.rootDir = j.get("rootDir", "").asString();
        a.project = j.get("project", "").asString();
        a.modelName = j.get("modelName", "").asString();
        if (j["modelWindows"].isObject())
        {
            const Json::Value &mw = j["modelWindows"];
            for (auto it = mw.begin(); it != mw.end(); ++it)
                a.modelWindows[it.key().asString()] = (*it).asInt();
        }
        a.firstSeen = (long long)j.get("firstSeen", 0).asInt64();
        a.lastSeen = (long long)j.get("lastSeen", 0).asInt64();
        a.connects = j.get("connects", 0).asInt();
        // 远端节点清单(后台「CLI」页维护): 与任务/在线状态无关, 离线也要留着
        if (j["nodes"].isArray())
        {
            for (Json::ArrayIndex n = 0; n < j["nodes"].size(); ++n)
            {
                const Json::Value &jn = j["nodes"][n];
                jz_hub::CliNode node;
                node.name = jn.get("name", "").asString();
                node.host = jn.get("host", "").asString();
                node.port = jn.get("port", 7500).asInt();
                node.token = jn.get("token", "").asString();
                if (!node.name.empty() && !node.host.empty())
                    a.nodes.push_back(node);
            }
        }
        m_known[a.agentId] = a;
    }
    size_t off = 0;
    for (const auto &kv : m_known)
        if (!kv.second.enabled)
            ++off;
    jzInfo().noquote().nospace() << "cli 注册表: " << m_known.size() << " 台已注册"
                                 << (off ? (" (" + to_string(off) + " 台停用)").c_str() : "");
}

void JZAgentHttpServer::saveAgentStore()
{
    if (m_agentFile.empty())
        return;
    Json::Value arr(Json::arrayValue);
    for (const auto &kv : m_known)
    {
        const KnownAgent &a = kv.second;
        Json::Value j(Json::objectValue);
        j["agentId"] = a.agentId;
        j["name"] = a.name;
        j["version"] = a.version;
        j["rootDir"] = a.rootDir;
        j["project"] = a.project;
        j["modelName"] = a.modelName;
        j["firstSeen"] = (Json::Int64)a.firstSeen;
        j["lastSeen"] = (Json::Int64)a.lastSeen;
        j["connects"] = a.connects;
        // 远端节点清单: 这里是唯一真源(cli 配置里没有), 必须随档案一起落盘
        Json::Value nodes(Json::arrayValue);
        for (const jz_hub::CliNode &n : a.nodes)
        {
            Json::Value jn(Json::objectValue);
            jn["name"] = n.name;
            jn["host"] = n.host;
            jn["port"] = n.port;
            jn["token"] = n.token;
            nodes.append(jn);
        }
        j["nodes"] = nodes;
        // 模型集合: 离线时控制台的模型下拉也要完整(否则只剩默认一个)
        if (!a.modelWindows.empty())
        {
            Json::Value mw(Json::objectValue);
            for (const auto &m : a.modelWindows)
                mw[m.first] = m.second;
            j["modelWindows"] = mw;
        }
        // 接入凭据(明文 token, 见 loadAgentStore 的说明)
        j["token"] = a.token;
        j["enabled"] = a.enabled;
        arr.append(j);
    }
    ofstream ofs(m_agentFile, ios::binary | ios::trunc);
    if (!ofs)
    {
        jzWarning() << "agent 记录写不进去:" << m_agentFile;
        return;
    }
    ofs << arr.toStyledString();
    ofs.close();
#ifndef _WIN32
    // 里面是各台 cli 的接入 token(可逆, 控制面要拿它派生密钥): 只给本用户读
    ::chmod(m_agentFile.c_str(), 0600);
#endif
}

// hello 之后的档案更新: **只更新已注册的那一条**, 永不新建。
// (能走到这里的一定是 hello 里 token 核对通过的 id; 这里再挡一次是防边角路径把表写脏。)
void JZAgentHttpServer::touchKnown(const KnownAgent &info)
{
    auto it = m_known.find(info.agentId);
    if (it == m_known.end())
    {
        jzWarning().noquote().nospace() << "hello 的 cli 不在注册表里, 不建档案: " << info.agentId;
        return;
    }
    KnownAgent &a = it->second;
    if (a.firstSeen == 0)
        a.firstSeen = info.firstSeen ? info.firstSeen : a.lastSeen;
    if (!info.name.empty())
        a.name = info.name;
    if (!info.version.empty())
        a.version = info.version;
    if (!info.rootDir.empty())
        a.rootDir = info.rootDir;
    if (!info.project.empty())
        a.project = info.project;
    if (!info.modelName.empty())
        a.modelName = info.modelName;
    if (!info.modelWindows.empty())
        a.modelWindows = info.modelWindows;
    a.lastSeen = info.lastSeen;
    a.connects = a.connects + 1;
    saveAgentStore();
}

// ---------------------------------------------------------------------------
// cli 接入注册表: 只有这里登记过的 cli 才被控制面接受(表里没有 = hi 也上不了线)。
//   控制面在**应用层 hello** 里要 token(cliTokenFor), 管理台在**网页上**增删改(registerCli 等)。
// ---------------------------------------------------------------------------
// 唯一的"server 自己摇 token"的地方: inproc cli(server 自己拉起、没有页面参与)。
// 管理台注册/重置的 token 一律由页面给(见 cliTokenOk)。
std::string JZAgentHttpServer::newCliToken()
{
    return jzAuthRandomToken(32);     // 32 字节随机 -> 64 位 hex
}

// cli id 会进 json / 日志 / API / 页面: 限死安全字符, 免得一个怪名字把别处搞脏
static bool cliIdOk(const std::string &id)
{
    if (id.empty() || id.size() > 64)
        return false;
    for (size_t i = 0; i < id.size(); ++i)
    {
        const char c = id[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                        || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok)
            return false;
    }
    return true;
}

// token 由**调用方**给(管理台页面随机生成 / 手工填): server 自己不再摇随机数。
// token 是这台 cli 的身份凭据(hello 里核对), 不要求某种编码;
// 只限"8~256 位可见 ASCII": 能塞进 JSON/配置/日志而不用操心转义与编码。
static bool cliTokenOk(const std::string &token)
{
    if (token.size() < 8 || token.size() > 256)
        return false;
    for (size_t i = 0; i < token.size(); ++i)
    {
        const unsigned char c = (unsigned char)token[i];
        if (c < 0x21 || c > 0x7E)          // 空格/控制字符/中文一律不收
            return false;
    }
    return true;
}

std::string JZAgentHttpServer::cliTokenFor(const std::string &agentId) const
{
    if (agentId.empty())
        return std::string();
    auto it = m_known.find(agentId);
    if (it == m_known.end())
        return std::string();     // 没注册: hello 里没有可核对的 token, 上线直接拒
    const KnownAgent &a = it->second;
    if (!a.enabled)
        return std::string();     // 已停用: 同上
    return a.token;
}

std::string JZAgentHttpServer::registerCli(const std::string &agentId, const std::string &name,
                                           const std::string &token, std::string &error)
{
    error.clear();
    if (agentId.empty())
    {
        error = "cli id 不能为空(就是 cli 配置里的 server.agentId)";
        return std::string();
    }
    if (!cliIdOk(agentId))
    {
        error = "cli id 只能用字母/数字/.-_ 且不超过 64 字符: " + agentId;
        return std::string();
    }
    if (!cliTokenOk(token))
    {
        error = "token 必传, 8~256 位可见 ASCII 字符(不含空格/中文; 管理台页面会随机生成一个)";
        return std::string();
    }

    auto it = m_known.find(agentId);
    if (it != m_known.end())
    {
        error = it->second.enabled
            ? "这台 cli 已经注册过(要换 token 用「重置」)"
            : "这台 cli 已注册但被停用(先在「CLI」页启用, 或用「重置」)";
        return std::string();
    }

    KnownAgent &a = m_known[agentId];
    a.agentId = agentId;
    if (!name.empty())
        a.name = name;
    a.token = token;
    a.enabled = true;
    if (a.lastSeen == 0)
        a.lastSeen = JZDateTime::currentMSecsSinceEpoch();
    saveAgentStore();
    jzInfo().noquote().nospace() << "cli 注册: " << agentId
                                 << (a.name.empty() ? "" : (" (" + a.name + ")").c_str());
    return a.token;
}

std::string JZAgentHttpServer::resetCliToken(const std::string &agentId, const std::string &token,
                                             std::string &error)
{
    error.clear();
    auto it = m_known.find(agentId);
    if (it == m_known.end())
    {
        error = "这台 cli 还没注册: " + agentId;
        return std::string();
    }
    if (!cliTokenOk(token))
    {
        error = "token 必传, 8~256 位可见 ASCII 字符(不含空格/中文; 管理台页面会随机生成一个)";
        return std::string();
    }
    it->second.token = token;
    it->second.enabled = true;
    saveAgentStore();
    // 旧 token 立刻失效: 在线的那条连接拿到的是旧密钥, 直接断掉让它带新 token 重连
    const uint64_t conn = m_cliLink->connOf(agentId);
    if (conn != 0)
    {
        jzInfo().noquote().nospace() << "cli 重置 token: " << agentId << " 断开旧连接 conn=" << conn;
        m_cliLink->closeConnection(conn);
    }
    return it->second.token;
}

bool JZAgentHttpServer::setCliEnabled(const std::string &agentId, bool enabled, std::string &error)
{
    error.clear();
    auto it = m_known.find(agentId);
    if (it == m_known.end())
    {
        error = "这台 cli 还没注册: " + agentId;
        return false;
    }
    it->second.enabled = enabled;
    saveAgentStore();
    if (!enabled)
    {
        const uint64_t conn = m_cliLink->connOf(agentId);
        if (conn != 0)
        {
            jzInfo().noquote().nospace() << "cli 停用: " << agentId << " 断开在线连接 conn=" << conn;
            m_cliLink->closeConnection(conn);
        }
    }
    return true;
}

bool JZAgentHttpServer::removeCli(const std::string &agentId, std::string &error)
{
    error.clear();
    auto it = m_known.find(agentId);
    if (it == m_known.end())
    {
        error = "没有这条记录: " + agentId;
        return false;
    }
    // 在线就先断开: 断了它重连时 hello 会被拒(注册表里已经没有这条)
    const uint64_t conn = m_cliLink->connOf(agentId);
    if (conn != 0)
        m_cliLink->closeConnection(conn);
    m_known.erase(it);
    saveAgentStore();
    jzInfo().noquote().nospace() << "cli 注销: " << agentId;
    return true;
}

// 列表页要的: 全部见过的 agent, 在线/离线都在里面(在线优先, 其次按最近一次在线排序)
Json::Value JZAgentHttpServer::knownAgentsJson() const
{
    // Json::Value 的迭代器不是随机访问的, 不能直接 std::sort -> 先攒进 vector
    std::vector<Json::Value> items;
    items.reserve(m_known.size() + 1);

    for (const auto &kv : m_known)
    {
        const KnownAgent &a = kv.second;
        Json::Value j(Json::objectValue);
        j["agentId"] = a.agentId;
        j["name"] = a.name;
        j["version"] = a.version;
        j["rootDir"] = a.rootDir;
        j["project"] = a.project;
        j["modelName"] = a.modelName;
        j["firstSeen"] = (Json::Int64)a.firstSeen;
        j["connects"] = a.connects;
        j["builtin"] = false;
        j["enabled"] = a.enabled;      // 已注册 = 恒真(表里没有它连不上), 只有停用与否

        const uint64_t conn = m_cliLink->connOf(a.agentId);
        const bool online = (conn != 0);
        j["online"] = online;
        j["lastSeen"] = (Json::Int64)a.lastSeen;
        j["busy"] = false;
        j["taskId"] = "";
        j["round"] = 0;
        j["lastEventType"] = "";
        j["nodes"] = Json::Value(Json::arrayValue);

        if (online)
        {
            const JZCliServerOnlineAgent *o = m_cliLink->agentOf(conn);
            if (o)
            {
                j["busy"] = o->busy;
                j["taskId"] = o->taskId;
                j["round"] = o->round;
                j["lastSeen"] = (Json::Int64)o->lastSeen;
                j["lastEventType"] = o->lastEventType;
                j["nodes"] = hubNodesJson(o->nodes);
            }
        }
        items.push_back(j);
    }

    std::sort(items.begin(), items.end(), [](const Json::Value &x, const Json::Value &y)
    {
        const bool xo = x.get("online", false).asBool();
        const bool yo = y.get("online", false).asBool();
        if (xo != yo)
            return xo;   // 在线的排前面
        return x.get("lastSeen", (Json::Int64)0).asInt64() > y.get("lastSeen", (Json::Int64)0).asInt64();
    });

    Json::Value arr(Json::arrayValue);
    for (const auto &v : items)
        arr.append(v);
    return arr;
}


// ---- SSE 订阅者 ----
void JZAgentHttpServer::removeTaskStream(JZHttpServerClient *client)
{
    m_slimStreams.erase(client);
    for (auto it = m_taskStreams.begin(); it != m_taskStreams.end(); )
    {
        vector<JZHttpServerClient*> &v = it->second;
        v.erase(std::remove(v.begin(), v.end(), client), v.end());
        if (v.empty())
            it = m_taskStreams.erase(it);
        else
            ++it;
    }
}

void JZAgentHttpServer::broadcastTaskEvent(const string &taskId, const string &event,
                                          const string &payload, int seq)
{
    // 网页常连(下行): 所有任务的事件都推一份, 帧里带 taskId/seq, 前端自己筛。
    // 这条连接不随任务结束关闭 —— 关流/重连就是"连接中断"的来源。
    if (!m_pageStreams.empty())
    {
        // 常连对网页只是"这个任务有新数据了"的信号, 但必须带 seq:
        // 前端只对当前显示的任务按 seq 拉增量, 不再反复拉整张任务列表。
        // 不推原始分片: 一条 tool_result 可以到 96KB。
        Json::Value w(Json::objectValue);
        w["taskId"] = taskId;
        w["event"] = event;
        w["seq"] = seq;
        if (JZAgentCliServer::TaskRecord *r = m_cliLink->findTask(taskId))
        {
            w["state"] = r->state;
            w["lastEventType"] = r->lastEventType;
        }
        // 事件按"够小就整条推, 太大就推标题"发下去: 网页收到帧直接落进本地事件表,
        // 不再回拉 /api/tasks/events; 只有被截断的(truncated)才在用户点开时按 seq 取那一条。
        // thinking/reply 是逐 token 的分片, 额外带一份 chunk 给"边生成边显示"用。
        if (event == "status_update" && !payload.empty())
        {
            Json::Value ev;
            if (parseJsonText(payload, ev) && ev.isObject())
            {
                const string tp = ev.get("type", "").asString();
                w["type"] = tp;
                w["at"] = ev.get("at", (Json::Int64)0);
                // 历史 id: 网页按它落位(流式分片也带), 不再靠 seq 猜。
                if (ev.isMember("id"))
                    w["id"] = ev["id"];
                Json::Value d = ev["data"];
                static const size_t kInlineMax = 4096;     // 超过这个字节数就不整条推
                static const size_t kPreviewBytes = 512;   // 推下去的预览长度(utf8 字节)
                const size_t bytes = Json::FastWriter().write(d).size();
                if (bytes > kInlineMax)
                {
                    // 只截"长文本"字段, 保留 name/id/ok/seq 这类结构信息
                    static const char *kLongFields[] = { "text", "result", "output", "args", "content" };
                    for (size_t i = 0; i < sizeof(kLongFields) / sizeof(kLongFields[0]); i++)
                    {
                        if (!d.isMember(kLongFields[i]) || !d[kLongFields[i]].isString())
                            continue;
                        string s = d[kLongFields[i]].asString();
                        if (s.size() > kPreviewBytes)
                        {
                            s.resize(kPreviewBytes);
                            // 别切坏多字节字符: 退到最后一个完整 utf8 起始字节
                            while (!s.empty() && ((unsigned char)s.back() & 0xC0) == 0x80)
                                s.pop_back();
                            d[kLongFields[i]] = s;
                        }
                    }
                    d["truncated"] = true;
                    d["full_bytes"] = (Json::Int64)bytes;
                    w["truncated"] = true;
                }
                w["data"] = d;
                if (tp == "thinking" || tp == "reply")
                {
                    const string text = d.isString() ? d.asString()
                                       : (d.isObject() ? d.get("text", "").asString() : string());
                    if (!text.empty())
                        w["chunk"] = text;
                }
            }
        }
        broadcastPageEvent("task", w);
    }

    auto it = m_taskStreams.find(taskId);
    if (it == m_taskStreams.end())
        return;
    const vector<JZHttpServerClient*> clients = it->second;   // 拷贝: 回调可能改动订阅表

    // 网页订阅(slim)把帧当纯信号, 内容自己 GET detail; 只有 A2A 订阅者需要完整 payload。
    // 一条 tool_result 可到 96KB, 按 150ms 一帧推下去就是 MB/s 量级的无效下行。
    bool needFull = false, needSlim = false;
    for (JZHttpServerClient *c : clients)
    {
        if (m_slimStreams.count(c))
            needSlim = true;
        else
            needFull = true;
    }
    const string full = needFull ? sseChunk(makeSseFrame(event, payload)) : string();
    const string slim = needSlim ? sseChunk(makeSseFrame(event, "{}")) : string();
    for (JZHttpServerClient *c : clients)
    {
        const string &chunk = m_slimStreams.count(c) ? slim : full;
        c->write(chunk.data(), (int)chunk.size(), false);
    }
}

// ---- 网页常连(下行) ----
void JZAgentHttpServer::openPageStream(JZHttpServerClient *client, const JZHttpRequest &req)
{
    JZHttpRespone resp;
    resp.setStatusCode(200);
    resp.setContentType("text/event-stream");
    resp.setHeader("Cache-Control", "no-cache");
    resp.setHeader("Connection", "keep-alive");
    resp.setHeader("X-Accel-Buffering", "no");       // 让 nginx 别缓冲
    resp.setHeader("Transfer-Encoding", "chunked");
    client->write(resp.toHeadByteArray(0, false), false);

    // /api/events 在 httpAuthGuard 里是白名单(首屏还没拿到 /api/auth/me 时也要能建连),
    // 所以必须在这里自己复核会话: 被顶号/改密后 EventSource 会拿旧 cookie 自动重连,
    // 不能让它建一条没身份的常连继续吃 keepalive/hello —— 看起来就是"被踢了还在收消息"。
    const JZChatSession s = sessionOf(req);
    const string token = sessionTokenOf(req);
    if (!s.valid)
    {
        Json::Value v(Json::objectValue);
        v["reason"] = token.empty() ? "none" : "revoked";
        v["message"] = token.empty() ? "未登录" : "账号在别处登录, 当前会话已失效";
        const string chunk = sseChunk(makeSseFrame("session_revoked", toJsonLine(v)));
        client->write(chunk.data(), (int)chunk.size(), false);
        client->deleteLater();     // 析构里 closeConn, 浏览器侧流结束; 前端收到帧会 close()
        return;
    }

    // 记下是谁在听: 群聊帧要按"这条消息所在空间的成员"过滤, 不能推给所有人。
    // tokenHash 用于后续复核会话: 单会话模型下, 账号在别处登录会把这条流踢掉。
    PageStream ps;
    ps.client = client;
    ps.userId = s.userId;
    ps.role = s.role;
    ps.tokenHash = jzAuthHashToken(token);
    m_pageStreams.push_back(ps);
    connect(static_cast<JZSignal<JZObject*>*>(&client->sigDestroyed), this,
            [this, client](JZObject *) { removePageStream(client); });
    // 这个人上线了: 推一份成员在线表(聊天页/控制台开着 = 在群聊里在线)。
    // 记下的"刚失去常连"立刻撤销 —— 同一标签页跳转时新连会在宽限期内补上。
    if (!s.userId.empty())
    {
        m_userGoneMs.erase(s.userId);
        chatPushUserStateToSpaces(s.userId);
    }

    // 握手帧: 连上先给一份当前快照(重连后不必等下一次变化)
    // ⚠ agent 清单(含 rootDir/model)只给管理员: 普通用户只有群聊, 不该看到机器信息。
    Json::Value hello(Json::objectValue);
    hello["kind"] = "hello";
    hello["at"] = (Json::Int64)JZDateTime::currentMSecsSinceEpoch();
    hello["agents"] = s.isAdmin() ? m_cliLink->onlineAgentsJson() : Json::Value(Json::arrayValue);
    const string chunk = sseChunk(makeSseFrame("hello", toJsonLine(hello)));
    client->write(chunk.data(), (int)chunk.size(), false);
}

void JZAgentHttpServer::onApiEvents(JZHttpServerClient *client, const JZHttpRequest &req)
{
    openPageStream(client, req);
}

void JZAgentHttpServer::removePageStream(JZHttpServerClient *client)
{
    // 这个人的所有常连可能不止一条(多标签页/控制台+群聊页), 只有最后一条关了才算离线,
    // 所以先摘干净再按 userId 重算一遍推给各空间。
    std::set<std::string> gone;
    for (auto it = m_pageStreams.begin(); it != m_pageStreams.end();)
    {
        if (it->client == client)
        {
            if (!it->userId.empty())
                gone.insert(it->userId);
            it = m_pageStreams.erase(it);
        }
        else
            ++it;
    }
    // 不在这里立刻推"离线": 关页面/跳转控制台是"旧连先断、新连后建", 立刻推会让群里
    // 看到一次无意义的闪断。先记账, 宽限期过后由 flushUserOfflineStates() 确认。
    for (const std::string &uid : gone)
    {
        bool stillOnline = false;
        for (const PageStream &ps : m_pageStreams)
            if (ps.userId == uid)
            {
                stillOnline = true;
                break;
            }
        if (!stillOnline)
            m_userGoneMs[uid] = (int64_t)JZPlatform::getTickCountMs();
    }
}

// 网页长连不走"每请求鉴权": 连接建立后就一直推。会话失效(重新登录顶号 / 改密 / 删号)后
// 那条流还活着的话, 被顶掉的页面会继续收到所有推送 —— 所以在登录成功处立即复核一次,
// 再由 15s 心跳兜底。失效就推一帧 session_revoked(前端跳登录页)然后关流。
void JZAgentHttpServer::kickStalePageStreams(const string &reasonArg, const string &onlyUserId)
{
    if (m_pageStreams.empty() || !m_chat)
        return;
    const string reason = reasonArg.empty() ? "revoked" : reasonArg;
    const string message = reason == "password_changed"
                               ? "密码已修改，请重新登录"
                               : "账号在别处登录, 当前会话已失效";
    const vector<PageStream> streams = m_pageStreams;   // 拷贝: 关流会改容器
    for (const PageStream &ps : streams)
    {
        if (!ps.client)
            continue;
        if (!onlyUserId.empty() && ps.userId != onlyUserId)
            continue;
        JZChatUser u;
        if (!ps.tokenHash.empty() && m_chat->findSessionUser(ps.tokenHash, u))
            continue;                                    // 会话还有效
        Json::Value v(Json::objectValue);
        v["reason"] = reason;                                        // 机器可读, 前端定文案
        v["message"] = message;
        const string chunk = sseChunk(makeSseFrame("session_revoked", toJsonLine(v)));
        ps.client->write(chunk.data(), (int)chunk.size(), false);
        removePageStream(ps.client);
        ps.client->deleteLater();       // 析构里 closeConn, 浏览器侧看到流结束
        jzInfo().noquote() << "会话失效, 关闭网页长连: user=" << ps.userId << ", reason=" << reason;
    }
}

void JZAgentHttpServer::broadcastPageEvent(const string &name, const Json::Value &v)
{
    if (m_pageStreams.empty())
        return;
    // 这里只走管理面事件(task/deleted/agents): 普通成员页面不消费, 也不能看到
    // 别人的任务状态/事件预览。群聊事件由 chatBroadcast 按 space_members 过滤。
    const string chunk = sseChunk(makeSseFrame(name, toJsonLine(v)));
    const vector<PageStream> streams = m_pageStreams;   // 拷贝: 写失败可能回收
    for (const PageStream &ps : streams)
    {
        if (ps.role == "admin" || ps.role == "superadmin")
            ps.client->write(chunk.data(), (int)chunk.size(), false);
    }
}

void JZAgentHttpServer::broadcastPageEventToUser(const string &userId,
                                                 const string &name, const Json::Value &v)
{
    if (m_pageStreams.empty() || userId.empty())
        return;
    const string chunk = sseChunk(makeSseFrame(name, toJsonLine(v)));
    const vector<PageStream> streams = m_pageStreams;   // 拷贝: 写失败可能回收
    for (const PageStream &ps : streams)
    {
        // 只认这条 SSE 建立时的会话用户, 不认请求参数 —— 防串号/越权看别人的工作区。
        if (ps.userId == userId)
            ps.client->write(chunk.data(), (int)chunk.size(), false);
    }
}

void JZAgentHttpServer::broadcastAgentEvent()
{
    Json::Value v(Json::objectValue);
    v["kind"] = "agents";
    v["agents"] = m_cliLink->onlineAgentsJson();
    // 群聊页不需要, 也不该暴露机器的目录/模型; 与 task/deleted 共用 admin 过滤
    broadcastPageEvent("agents", v);
}

// 记录被删了: 正在跟这条任务的网页收到一帧 deleted 后关流, 免得它们等一个永远不来的终态
void JZAgentHttpServer::dropTaskStreams(const string &taskId)
{
    // 常连那边也要知道这条没了(前端据此从列表移除)
    {
        Json::Value d(Json::objectValue);
        d["taskId"] = taskId;
        broadcastPageEvent("deleted", d);
    }
    auto it = m_taskStreams.find(taskId);
    if (it == m_taskStreams.end())
        return;
    Json::Value d(Json::objectValue);
    d["id"] = taskId;
    const string chunk = sseChunk(makeSseFrame("deleted", toJsonLine(d)));
    const vector<JZHttpServerClient*> clients = it->second;
    for (JZHttpServerClient *c : clients)
    {
        c->write(chunk.data(), (int)chunk.size(), false);
        c->write("0\r\n\r\n", 5, true);
        m_slimStreams.erase(c);
    }
    m_taskStreams.erase(it);
}

void JZAgentHttpServer::finishTaskStreams(const string &taskId)
{
    auto it = m_taskStreams.find(taskId);
    if (it == m_taskStreams.end())
        return;
    JZAgentCliServer::TaskRecord *r = m_cliLink->findTask(taskId);
    const vector<JZHttpServerClient*> clients = it->second;

    // 只在真有非 slim 订阅者时才序列化完整 Task(可能几 MB); 全是网页订阅时省掉这次大拷贝。
    bool needFull = false, needSlim = false;
    for (JZHttpServerClient *c : clients)
    {
        if (m_slimStreams.count(c))
            needSlim = true;
        else
            needFull = true;
    }
    const string full = needFull ? (r ? toJsonLine(m_cliLink->taskJson(*r)) : string("{}")) : string();
    const string slim = needSlim
        ? (r ? toJsonLine(makeSlimTaskSignal(taskId, r->state, (Json::Int64)r->eventSeq))
             : string("{}"))
        : string();

    for (JZHttpServerClient *c : clients)
    {
        const bool isSlim = m_slimStreams.count(c) != 0;
        const string chunk = sseChunk(makeSseFrame("task", isSlim ? slim : full));
        c->write(chunk.data(), (int)chunk.size(), false);
        c->write("0\r\n\r\n", 5, true);   // 终态关流; 前端 EventSource 也要主动 close
        if (isSlim)
            m_slimStreams.erase(c);
    }
    m_taskStreams.erase(it);
}


void JZAgentHttpServer::onApiTaskList(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/tasks(list)");
    const string agentId = req.queryParam("agentId");
    const string state = req.queryParam("state");
    const string contextId = req.queryParam("contextId");
    const string project = req.queryParam("project");   // 控制台当前工作区; 空 = 不过滤
    // origin 留空 = 全部(脚本/调试的既有行为); 管理台显式传 user 只看人下发的任务
    string origin = req.queryParam("origin");
    if (origin != kOriginUser && origin != kOriginAgent)
        origin.clear();
    int limit = atoi(req.queryParam("limit").c_str());
    if (limit <= 0 || limit > 500)
        limit = 50;

    Json::Value j(Json::objectValue);
    j["tasks"] = m_cliLink->tasksJson(agentId, state, limit, contextId, origin, project);
    j["nextPageToken"] = "";
    j["pageSize"] = limit;
    j["totalSize"] = (int)m_cliLink->tasks().size();
    respondJson(client, req, 200, j);
}

void JZAgentHttpServer::onApiTaskDetail(JZHttpServerClient *client, const JZHttpRequest &req)
{
    JZAgentCliServer::TaskRecord *r = m_cliLink->findTask(req.queryParam("id"));
    if (!r)
    {
        Json::Value e(Json::objectValue);
        e["error"] = "没有这个任务";
        respondJson(client, req, 404, e);
        return;
    }
    SlowReqGuard slow("api/tasks/detail");
    m_cliLink->ensureTaskDetail(*r);
    // 历史结束在 error 的任务不能显示"已完成"(老记录在这里一次性纠正并落盘)。
    if (r->state == kStateCompleted)
    {
        const JZAgentCliServer::LastMessage last = m_cliLink->lastHistory(*r);
        string want;
        if (last.role == "error")
            want = (last.error == "cancel") ? kStateCanceled : kStateFailed;
        if (!want.empty())
        {
            r->state = want;
            m_cliLink->saveTaskRecord(*r);
        }
    }
    // 不落段: 正在攒的 thinking/reply 以 metadata.open 的形式带给网页(它按实时缓冲接着显示),
    // 落成事件会让同一段内容出现两个 id, 收尾时反而覆盖。
    respondJson(client, req, 200, m_cliLink->taskJson(*r));
}

// GET /api/admin/debug/task?taskId=...&contextId=...&brief=1
// admin 排障用: 一次拿到 A2A Task + ctx 二进制存档解出来的历史 + 系统提示词存档。
// 只读, 不改任何状态。taskId / contextId 至少给一个。
void JZAgentHttpServer::onApiAdminDebugTask(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;

    const string taskId = req.queryParam("taskId");
    string contextId = req.queryParam("contextId");
    Json::Value out(Json::objectValue);
    JZAgentCliServer::TaskRecord *rec = nullptr;
    if (!taskId.empty())
    {
        rec = m_cliLink->findTask(taskId);
        if (!rec)
        {
            respondJson(client, req, 404, Json::Value("找不到任务: " + taskId));
            return;
        }
        out["task"] = m_cliLink->taskJson(*rec);
        if (contextId.empty())
            contextId = rec->contextId;
    }
    out["contextId"] = contextId;
    if (!contextId.empty())
        out["ctx"] = m_cliLink->debugContextJson(contextId, req.queryParam("brief") == "1");
    if (!taskId.empty() && !contextId.empty())
        out["systemPrompt"] = systemPromptToJson(m_cliLink->systemPromptRecord(contextId, taskId));
    respondJson(client, req, 200, out);
}

void JZAgentHttpServer::noteApiTiming(const string &uri, long long ms)
{
    // query 不能进 key(带 taskId/token 会把同一接口拆成无数条, 还可能泄密)
    const string path = uri.substr(0, uri.find('?'));
    if (path.compare(0, 5, "/api/") != 0)
        return;
    if (ms < 0)
        ms = 0;
    lock_guard<mutex> lock(m_apiTimingMutex);
    JZApiTimingStat &s = m_apiTiming[path];
    ++s.count;
    s.totalMs += ms;
    s.lastMs = ms;
    if (ms > s.maxMs)
        s.maxMs = ms;
}

// GET /api/admin/stats[?reset=1] —— 各 API 响应时间统计(admin)。
// 只读内存计数, reset=1 是唯一副作用(清零后重新累计)。
void JZAgentHttpServer::onApiAdminStats(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;

    map<string, JZApiTimingStat> snap;
    {
        lock_guard<mutex> lock(m_apiTimingMutex);
        snap = m_apiTiming;
        if (req.queryParam("reset") == "1")
            m_apiTiming.clear();
    }
    Json::Value arr(Json::arrayValue);
    for (const auto &kv : snap)
    {
        Json::Value one(Json::objectValue);
        one["api"] = kv.first;
        one["count"] = kv.second.count;
        one["totalMs"] = kv.second.totalMs;
        one["avgMs"] = kv.second.count ? (double)kv.second.totalMs / kv.second.count : 0.0;
        one["maxMs"] = kv.second.maxMs;
        one["lastMs"] = kv.second.lastMs;
        arr.append(one);
    }
    Json::Value out(Json::objectValue);
    out["apis"] = arr;
    respondJson(client, req, 200, out);
}

// 事件分页: before=<offset> 往前翻(加载更多); after=<seq> 往后增量(选中任务实时更新)。
void JZAgentHttpServer::onApiTaskEvents(JZHttpServerClient *client, const JZHttpRequest &req)
{
    JZAgentCliServer::TaskRecord *r = m_cliLink->findTask(req.queryParam("id"));
    if (!r)
    {
        respondJson(client, req, 404, Json::Value("没有这个任务"));
        return;
    }
    SlowReqGuard slow("api/tasks/events");
    m_cliLink->ensureTaskDetail(*r);
    // 正在攒的段不在 r.events 里(见 appendTaskEvent): 网页靠 SSE 分片继续显示, 这里不落段。

    int limit = atoi(req.queryParam("limit").c_str());
    if (limit <= 0 || limit > 2000)
        limit = 100;
    const size_t total = r->events.size();

    // after=<seq>: 增量拉取, 只回 seq 大于该值的新事件(聊天区选中任务用)。
    const int after = atoi(req.queryParam("after").c_str());
    if (after > 0)
    {
        Json::Value arr(Json::arrayValue);
        int lastSeq = after;
        for (const string &line : r->events)
        {
            Json::Value e;
            if (!parseJsonText(line, e))
                continue;
            const int seq = e.get("seq", 0).asInt();
            if (seq <= after)
                continue;
            arr.append(e);
            lastSeq = seq;
            if (arr.size() >= (Json::ArrayIndex)limit)
                break;
        }
        Json::Value out(Json::objectValue);
        out["events"] = arr;
        out["offset"] = after;
        out["end"] = lastSeq;
        out["total"] = (int)total;
        out["hasMore"] = lastSeq < (r->eventSeq ? r->eventSeq : lastSeq);
        respondJson(client, req, 200, out);
        return;
    }

    size_t end = (size_t)atoi(req.queryParam("before").c_str());
    if (end == 0 || end > total)
        end = total;
    const size_t begin = eventPageBegin(r->events, end, (size_t)limit);

    Json::Value out(Json::objectValue);
    out["events"] = jsonStringArrayFrom(r->events, begin, end);
    out["offset"] = (int)begin;
    out["end"] = (int)end;
    out["total"] = (int)total;
    out["hasMore"] = begin > 0;
    respondJson(client, req, 200, out);
}

// A2A SubscribeToTask: 首帧必发当前 Task 快照, 之后逐帧推状态/产物事件, 终态关流。
// 传输用 chunked(与 agent_cli 的 /events 同口径): 不带 Content-Length 的流式响应在非浏览器
// 客户端里要等连接关闭才一次性交付, 那样就看不到过程了。
// ?slim=1 是网页(/tasks 详情页)专用: 它把帧当信号, 数据自己 GET detail, 首帧/终态帧只给
// 瘦信号, 免得长任务的完整 Task 单帧撑爆 send buffer。不带 slim 的 A2A 调用方行为不变。
void JZAgentHttpServer::onApiTaskSubscribe(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const string taskId = req.queryParam("id");
    const bool slim = req.queryParam("slim") == "1";
    if (taskId.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 id"));
        return;
    }
    JZAgentCliServer::TaskRecord *r = m_cliLink->findTask(taskId);
    if (!r)
    {
        respondJson(client, req, 404, Json::Value("没有这个任务: " + taskId));
        return;
    }

    JZHttpRespone resp;
    resp.setStatusCode(200);
    resp.setContentType("text/event-stream");
    resp.setHeader("Cache-Control", "no-cache");
    resp.setHeader("Connection", "keep-alive");
    resp.setHeader("X-Accel-Buffering", "no");
    resp.setHeader("Transfer-Encoding", "chunked");
    client->write(resp.toHeadByteArray(0, false), false);

    m_taskStreams[taskId].push_back(client);
    if (slim)
        m_slimStreams.insert(client);
    connect(static_cast<JZSignal<JZObject*>*>(&client->sigDestroyed), this,
            [this, client](JZObject *) { removeTaskStream(client); });

    const string firstPayload = slim
        ? toJsonLine(makeSlimTaskSignal(taskId, r->state, (Json::Int64)r->eventSeq))
        : toJsonLine(m_cliLink->taskJson(*r));
    const string first = sseChunk(makeSseFrame("task", firstPayload));
    client->write(first.data(), (int)first.size(), false);

    // 订阅的那一刻已经终态: 快照给完就关, 不留悬挂连接
    if (!isWorkingState(r->state))
    {
        client->write("0\r\n\r\n", 5, true);
        removeTaskStream(client);
    }
}

// A2A AgentCard: 管理台首页/详情页回答"这台 agent 是什么、能干什么"。
// 与 hello 上报是同一份数据, 只是换成标准形状; 在线状态由 server 的注册表补全。
Json::Value JZAgentHttpServer::agentCardJson(const string &id) const
{
    Json::Value card(Json::objectValue);
    string name = id, version = "?", rootDir, modelName, description = "JZAgent 远端执行体";
    bool online = false, builtin = false, busy = false;
    long long firstSeen = 0, lastSeen = 0;
    int connects = 0, round = 0;
    string taskId;
    std::vector<jz_hub::NodeInfo> onlineNodes;

    auto ki = m_known.find(id);
    if (ki != m_known.end())
    {
        const KnownAgent &a = ki->second;
        if (!a.name.empty()) name = a.name;
        version = a.version;
        rootDir = a.rootDir;
        modelName = a.modelName;
        firstSeen = a.firstSeen;
        lastSeen = a.lastSeen;
        connects = a.connects;
    }
    const uint64_t conn = m_cliLink->connOf(id);
    if (conn != 0)
    {
        online = true;
        const JZCliServerOnlineAgent *o = m_cliLink->agentOf(conn);
        if (o)
        {
            busy = o->busy;
            taskId = o->taskId;
            round = o->round;
            onlineNodes = o->nodes;
            lastSeen = o->lastSeen;
            if (!o->modelName.empty()) modelName = o->modelName;
            if (!o->rootDir.empty()) rootDir = o->rootDir;
        }
    }
    card["name"] = name;
    card["description"] = description;
    card["version"] = version.empty() ? string("?") : version;
    Json::Value iface(Json::objectValue);
    iface["url"] = "jznet://hub/" + id;      // 我们走自定义 JZNet 绑定, 不是 HTTP+JSON
    iface["protocolBinding"] = "JZNET_CUSTOM";
    iface["protocolVersion"] = "1.0";
    Json::Value ifaces(Json::arrayValue);
    ifaces.append(iface);
    card["supportedInterfaces"] = ifaces;
    card["defaultInputModes"] = Json::Value(Json::arrayValue);
    card["defaultInputModes"].append("text/plain");
    card["defaultOutputModes"] = Json::Value(Json::arrayValue);
    card["defaultOutputModes"].append("text/plain");

    card["capabilities"]["streaming"] = true;       // /api/tasks/subscribe
    card["capabilities"]["pushNotifications"] = false;
    card["capabilities"]["extendedAgentCard"] = false;

    Json::Value skills(Json::arrayValue);
    Json::Value s(Json::objectValue);
    s["id"] = "task";
    s["name"] = "执行任务";
    s["description"] = "接受一条自然语言指令, 在本机工作区里用工具执行并回报结果";
    s["tags"] = Json::Value(Json::arrayValue);
    s["tags"].append("task");
    s["tags"].append(builtin ? "builtin" : "remote");
    skills.append(s);

    for (const auto &node : onlineNodes)
    {
        Json::Value n(Json::objectValue);
        n["id"] = "node:" + node.name;
        n["name"] = node.name.empty() ? string("node") : node.name;
        n["description"] = "远端执行节点: " + node.target;
        n["tags"] = Json::Value(Json::arrayValue);
        n["tags"].append("node");
        skills.append(n);
    }
    card["skills"] = skills;
    // 不声明 securitySchemes: 客户端证书(mTLS)已移除; 会话 token 通过 cookie / Bearer 传递。

    Json::Value meta(Json::objectValue);
    meta["agentId"] = id;
    meta["online"] = online;
    meta["builtin"] = builtin;
    meta["busy"] = busy;
    meta["taskId"] = taskId;
    meta["round"] = round;
    meta["rootDir"] = rootDir;
    meta["modelName"] = modelName;
    meta["firstSeen"] = (Json::Int64)firstSeen;
    meta["lastSeen"] = (Json::Int64)lastSeen;
    meta["connects"] = connects;
    meta["nodes"] = hubNodesJson(onlineNodes);
    card["metadata"] = meta;
    return card;
}

void JZAgentHttpServer::onApiAgentCard(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const string id = req.queryParam("id");
    if (id.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 id"));
        return;
    }
    const bool exists = m_known.find(id) != m_known.end() ||
                        m_cliLink->connOf(id) != 0 ||
                        m_agents.find(id) != m_agents.end();
    if (!exists)
    {
        respondJson(client, req, 404, Json::Value("没有这个 agent: " + id));
        return;
    }
    respondJson(client, req, 200, agentCardJson(id));
}

void JZAgentHttpServer::onApiAgentSystemPrompt(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const string taskId = req.queryParam("taskId");
    if (taskId.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 taskId"));
        return;
    }
    JZAgentCliServer::TaskRecord *rec = m_cliLink->findTask(taskId);
    if (!rec)
    {
        respondJson(client, req, 404, Json::Value("没有这条任务: " + taskId));
        return;
    }
    m_cliLink->ensureTaskDetail(*rec);
    string prompt;
    // skills / tools: cli 随 system_prompt 事件一起上报的当时真实加载/注册的表,
    // server 侧不持有它们, 只能原样透出(老任务没有这两个字段 -> 空数组)。
    Json::Value skills(Json::arrayValue);
    Json::Value tools(Json::arrayValue);
    // 首选: cli 在 runTask 时上报的 system_prompt 事件(真实生效的那份)。
    for (size_t i = 0; i < rec->events.size(); ++i)
    {
        Json::Value e;
        if (!parseJsonText(rec->events[i], e) || !e.isObject() ||
            e.get("type", "").asString() != "system_prompt")
            continue;
        const Json::Value &d = e["data"];
        const string text = d.get("text", "").asString();
        if (text.empty())
            continue;
        prompt = text;
        if (d.isMember("skills") && d["skills"].isArray())
            skills = d["skills"];
        if (d.isMember("tools") && d["tools"].isArray())
            tools = d["tools"];
    }
    // 兜底: Task.events 有上限(1000 条)且会被裁, 长任务的 system_prompt 是第一条很容易被挤掉;
    // ctx 里那份存档是持久的, 事件缺什么就用同一个 taskId 的存档补(取最后一条)。
    if ((prompt.empty() || skills.empty() || tools.empty()) && !rec->contextId.empty())
    {
        const SystemPrompt saved = m_cliLink->systemPromptRecord(rec->contextId, taskId);
        if (!saved.taskId.empty())
        {
            const Json::Value s = systemPromptToJson(saved);
            if (prompt.empty())
                prompt = saved.text;
            if (skills.empty() && s["skills"].isArray())
                skills = s["skills"];
            if (tools.empty() && s["tools"].isArray())
                tools = s["tools"];
        }
    }
    if (prompt.empty())
    {
        respondJson(client, req, 404, Json::Value("这条会话还没有记录到系统提示词"));
        return;
    }
    Json::Value j(Json::objectValue);
    j["taskId"] = taskId;
    j["systemPrompt"] = prompt;
    j["skills"] = skills;
    j["tools"] = tools;
    respondJson(client, req, 200, j);
}

// 目录浏览: GET /api/fs?path=C:/xxx
// 给网页上的"切换目录"用。只列 server 本机的目录 —— 托管模式下 cli 都是本机子进程,
// 文件系统和 server 是同一个, 所以这里看到的就是它们的工作区。
void JZAgentHttpServer::onApiFs(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/fs");

    const string agentId = req.queryParam("agentId");
    const string path = req.queryParam("path");

    // 目标 agent 在别的机器上 => 让那台 cli 自己列(控制面转发)
    {
        Json::Value body(Json::objectValue);
        body["path"] = path;
        body["defaultDir"] = string();
        if (fsRoute(client, req, agentId, "list", body, "json") != 0)
            return;
    }

    // 本机(没指定 agentId / agent 已离线): 直接读盘
    const string def;
    string error;
    JZFileOps::ListResult r;
    if (!JZFileOps::list(path, def, r, error))
    {
        respondJson(client, req, 404, Json::Value(error));
        return;
    }
    // 目录树回包的 JSON 形状(与远端 cli 回包同一份口径)
    Json::Value j(Json::objectValue);
    j["path"] = r.path;
    j["parent"] = r.parent;
    if (!r.home.empty())
        j["home"] = r.home;
    Json::Value dirs(Json::arrayValue);
    for (const auto &d : r.dirs)
    {
        Json::Value one(Json::objectValue);
        one["name"] = d.name;
        one["path"] = d.path;
        dirs.append(one);
    }
    j["dirs"] = dirs;
    Json::Value files(Json::arrayValue);
    for (const auto &f : r.files)
    {
        Json::Value one(Json::objectValue);
        one["name"] = f.name;
        one["path"] = f.path;
        one["size"] = (Json::Int64)f.size;
        one["mtime"] = (Json::Int64)f.mtime;
        files.append(one);
    }
    j["files"] = files;
    Json::Value drives(Json::arrayValue);
    for (const auto &d : r.drives)
        drives.append(d);
    j["drives"] = drives;
    respondJson(client, req, 200, j);
}

void JZAgentHttpServer::onApiFsRaw(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/fs/raw");

    const string agentId = req.queryParam("agentId");
    const string path = req.queryParam("path");

    {
        Json::Value body(Json::objectValue);
        body["path"] = path;
        body["maxBytes"] = (Json::Int64)(160 * 1024);   // 控制面单包 10MB, 这里按网页能用的量留余量
        if (fsRoute(client, req, agentId, "read", body, "raw") != 0)
            return;
    }

    static const int kMax = 1024 * 1024;      // 本机: 最多给前端 1MB
    string data, error;
    int64_t size = 0, mtime = 0;
    bool truncated = false;
    if (!JZFileOps::readFile(path, kMax, data, size, mtime, truncated, error))
    {
        respondJson(client, req, 404, Json::Value(error));
        return;
    }

    JZHttpRespone resp;
    resp.setStatusCode(200);
    resp.setContentType("application/octet-stream");
    resp.setHeader("Cache-Control", "no-store");
    resp.setHeader("X-File-Size", to_string(size));
    resp.setHeader("X-File-Mtime", to_string(mtime));
    if (truncated)
        resp.setHeader("X-File-Truncated", "1");
    resp.setBody(data);
    client->response(resp, req);
}

// 新建: POST /api/fs/create {agentId?, root, dir, name, kind}
//
// 边界 = **工作区内**(与 cli 的区域模型一致: 全盘可读, 工作区可写, 授信目录只读)。
// root 由前端带: 网页上切工作区只写浏览器的 localStorage, server 并不知道"这个人
// 现在看的是哪个目录"。root 只用来做前缀判定, 不参与别的逻辑。
// agentId 有值时转发给那台 cli 在本机执行(文件在它那台机器上); 否则 server 自己执行。
void JZAgentHttpServer::onApiFsCreate(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/fs/create");

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }

    const string agentId = body.get("agentId", "").asString();
    if (fsRoute(client, req, agentId, "create", body, "json") != 0)
        return;

    const bool isDir = body.get("kind", "dir").asString() != "file";
    string outPath, error;
    if (!JZFileOps::create(body.get("root", "").asString(), body.get("dir", "").asString(),
                           body.get("name", "").asString(), isDir, outPath, error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["path"] = outPath;
    out["kind"] = isDir ? "dir" : "file";
    respondJson(client, req, 200, out);
}

void JZAgentHttpServer::onApiFsRename(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/fs/rename");

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }

    const string agentId = body.get("agentId", "").asString();
    if (fsRoute(client, req, agentId, "rename", body, "json") != 0)
        return;

    string outPath, error;
    if (!JZFileOps::renamePath(body.get("root", "").asString(), body.get("path", "").asString(),
                               body.get("name", "").asString(), outPath, error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["path"] = outPath;
    respondJson(client, req, 200, out);
}

void JZAgentHttpServer::onApiFsOp(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/fs/op");

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }
    const string op = body.get("op", "").asString();
    if (op != "rename" && op != "delete" && op != "copy" && op != "move")
    {
        respondJson(client, req, 400, Json::Value("不支持的文件操作: " + op));
        return;
    }

    const string agentId = body.get("agentId", "").asString();
    if (fsRoute(client, req, agentId, op, body, "json") != 0)
        return;

    // 本机(内置 cli / 没指定 agentId): 直接落盘; 远端已由 fsRoute 异步转发。
    const string root = body.get("root", "").asString();
    const string path = body.get("path", "").asString();
    const string dir = body.get("dir", "").asString();
    const string name = body.get("name", "").asString();
    string outPath, error, kind;
    bool ok = false;
    if (op == "rename")
    {
        ok = JZFileOps::renamePath(root, path, name, outPath, error);
        kind = JZFileInfo(outPath).isDir() ? "dir" : "file";
    }
    else if (op == "delete")
    {
        ok = JZFileOps::remove(root, path, error);
        outPath = path;
    }
    else if (op == "copy")
        ok = JZFileOps::copyTo(root, path, dir, name, outPath, error);
    else if (op == "move")
        ok = JZFileOps::moveTo(root, path, dir, name, outPath, error);
    if (!ok)
    {
        respondJson(client, req, 400, Json::Value(error.empty() ? "文件操作失败" : error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["path"] = outPath;
    if (!kind.empty())
        out["kind"] = kind;
    respondJson(client, req, 200, out);
}

void JZAgentHttpServer::onApiFsDelete(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/fs/delete");

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }

    const string agentId = body.get("agentId", "").asString();
    if (fsRoute(client, req, agentId, "delete", body, "json") != 0)
        return;

    string error;
    if (!JZFileOps::remove(body.get("root", "").asString(), body.get("path", "").asString(), error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    respondJson(client, req, 200, out);
}

// ---------------------------------------------------------------------------
// 群文件空间(浏览器侧): 群成员在群聊里看 / 传 / 管文件。
// 复用 JZFileOps(与管理台文件树同一份实现), 区别只在 root 的来源 —— 不是前端给的,
// 而是 <dataDir>/spaces/<channelId>。普通成员没有 /api/fs* 的管理台权限, 也不允许
// 借这几条接口读写本群空间以外的东西。
// 路径约定: 对外一律是**相对路径**("default/report.html"), 与 /space/<channelId>/<rel> 对齐。
//
// 公共空间: channelId 取保留值 "public"(<dataDir>/spaces/public), 不属于任何群,
// **任何登录用户都能读写**。bot 的 file_sync space=public 落在那里, 用来做文件中转
// (一边 push、另一边 pull); 控制台/脚本任务没有群, 也用它。
// ⚠ 这个保留值同时写在 cli 侧(JZAgentCliTask.cpp 的 kCliPublicSpace), 改要一起改。
// ---------------------------------------------------------------------------
const char *kChatPublicSpaceId = "public";

// ---------------------------------------------------------------------------
// 控制台任务文件区: channelId 取 "task/<taskId>"(<dataDir>/spaces/task/<taskId>)。
//   为什么要有它: 控制台没有群, 上传的音频/视频与 bot 的产物以前只能落 public ——
//   public 是"任何任务都能读写"的中转区, 于是①没有归属(谁传的谁都能删/看),
//   ②没有 TTL(语音 wav、截图、录屏只增不减), ③名字骗人(它根本不是"公共"的)。
//   task/<taskId> 让文件挂在**发起它的那条任务**上: 侧栏点开任务就能看到它的文件,
//   过期清理也按任务目录整棵删(见 reapTaskFiles), 与 dm 同一套语义。
// ⚠ 前缀同时写在 cli 侧(JZAgentCliTask.cpp 的 kCliTaskSpacePrefix), 改要一起改。
// ---------------------------------------------------------------------------
const char *kChatTaskSpacePrefix = "task/";

bool JZAgentHttpServer::chatCanSeeSpace(const JZChatSession &s, const string &channelId,
                                        string &spaceId) const
{
    if (channelId == kChatPublicSpaceId)
    {
        // 伪空间: 不在 channels 表里, 也就没有群成员概念 —— 登录即够
        spaceId = kChatPublicSpaceId;
        return s.valid;
    }
    if (channelId.compare(0, strlen(kChatTaskSpacePrefix), kChatTaskSpacePrefix) == 0)
    {
        // 任务文件区: 归属由**任务记录**决定(谁发起的任务, 文件就是谁的)。
        // admin 兜底可见(排障时要能打开任何一条任务的产物)。
        const string taskId = channelId.substr(strlen(kChatTaskSpacePrefix));
        if (taskId.empty())
            return false;
        const JZAgentCliServer::TaskRecord *rec =
            m_cliLink ? m_cliLink->findTask(taskId) : nullptr;
        if (!rec)
            return s.isAdmin();               // 任务记录已删: admin 仍能下载残留文件
        if (s.isAdmin())
        {
            spaceId = channelId;
            return true;
        }
        const bool ok = (!rec->submitterId.empty() && rec->submitterId == s.userId);
        if (ok)
            spaceId = channelId;
        return ok;
    }
    return chatCanSeeChannel(s, channelId, spaceId);
}

string JZAgentHttpServer::chatSpaceRoot(const string &channelId) const
{
    if (!m_cliLink || channelId.empty())
        return string();
    const string base = m_cliLink->spaceRootDir();
    if (base.empty())
        return string();
    string root = codeNormalizePath(base + "/" + channelId);
    while (root.size() > 1 && root.back() == '/')
        root.pop_back();
    return root;
}

string JZAgentHttpServer::chatSpaceAbs(const string &channelId, const string &rel) const
{
    const string root = chatSpaceRoot(channelId);
    if (root.empty())
        return string();
    string sub = str_trimmed(rel);
    while (!sub.empty() && (sub[0] == '/' || sub[0] == '\\'))
        sub = sub.substr(1);
    if (sub.find("..") != string::npos)      // 不解析 ..: 只接受往下的相对路径
        return string();
    for (size_t i = 0; i < sub.size(); ++i)
        if (sub[i] == '\\')
            sub[i] = '/';
    const string abs = codeNormalizePath(sub.empty() ? root : root + "/" + sub);
    if (!JZFileOps::pathInRoot(root, abs))
        return string();
    return abs;
}

// 绝对路径 -> 相对群空间根的路径("" = 根本身)。不在根内返回空。
static string spaceRelOf(const string &root, const string &abs)
{
    if (abs.size() <= root.size())
        return string();
    return abs.substr(root.size() + 1);
}

void JZAgentHttpServer::onApiSpaceFiles(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/space/files");

    const JZChatSession s = sessionOf(req);
    const string cid = req.queryParam("channelId");
    string sid;
    if (!chatCanSeeSpace(s, cid, sid))
    {
        respondJson(client, req, 403, Json::Value("无权查看该群文件(仅群成员或管理员)"));
        return;
    }
    const string root = chatSpaceRoot(cid);
    if (root.empty())
    {
        respondJson(client, req, 500, Json::Value("群文件空间未启用(server 没有数据目录)"));
        return;
    }
    const string abs = chatSpaceAbs(cid, req.queryParam("dir"));
    if (abs.empty())
    {
        respondJson(client, req, 400, Json::Value("dir 非法(只能是群空间内的相对路径)"));
        return;
    }

    Json::Value out(Json::objectValue);
    out["channelId"] = cid;
    out["dir"] = spaceRelOf(root, abs);

    Json::Value dirs(Json::arrayValue);
    Json::Value files(Json::arrayValue);
    string error;
    // 目录还不存在 = 群里还没人传过东西, 当空目录返回(不报错)
    JZFileOps::ListResult r;
    if (JZFileOps::list(abs, abs, r, error))
    {
        for (const auto &d : r.dirs)
        {
            Json::Value one(Json::objectValue);
            one["name"] = d.name;
            one["path"] = spaceRelOf(root, d.path);
            dirs.append(one);
        }
        for (const auto &f : r.files)
        {
            Json::Value one(Json::objectValue);
            one["name"] = f.name;
            one["path"] = spaceRelOf(root, f.path);
            one["size"] = (Json::Int64)f.size;
            one["mtime"] = (Json::Int64)f.mtime;
            files.append(one);
        }
    }
    out["dirs"] = dirs;
    out["files"] = files;
    respondJson(client, req, 200, out);
}

void JZAgentHttpServer::onApiSpaceFileUpload(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/space/files/upload");

    const JZChatSession s = sessionOf(req);
    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }
    const string cid = body.get("channelId", "").asString();
    string sid;
    if (!chatCanSeeSpace(s, cid, sid))
    {
        respondJson(client, req, 403, Json::Value("无权上传到该群文件(仅群成员或管理员)"));
        return;
    }
    const string root = chatSpaceRoot(cid);
    if (root.empty())
    {
        respondJson(client, req, 500, Json::Value("群文件空间未启用(server 没有数据目录)"));
        return;
    }
    const string dirAbs = chatSpaceAbs(cid, body.get("dir", "").asString());
    if (dirAbs.empty())
    {
        respondJson(client, req, 400, Json::Value("dir 非法(只能是群空间内的相对路径)"));
        return;
    }
    const string name = body.get("name", "").asString();
    if (!JZFileOps::validEntryName(name))
    {
        respondJson(client, req, 400, Json::Value("文件名不合法(不能带路径分隔符, 也不能是 . / ..)"));
        return;
    }

    // JSON + base64: 没有 multipart 解析, 大文件走不了流式。24MB 原始数据(≈32MB body)
    // 对"群里传个文档/图片/小压缩包"够用, 再大就该用 file_sync 的目录同步。
    const string data = body.get("data", "").asString();
    if (data.size() > 24u * 1024u * 1024u)
    {
        respondJson(client, req, 413, Json::Value("文件太大(单次上限 24MB)"));
        return;
    }
    JZByteArray bytes = JZByteArray::fromBase64(JZByteArray(data.data(), (int)data.size()));
    if (!data.empty() && bytes.size() == 0)
    {
        respondJson(client, req, 400, Json::Value("data 不是合法的 base64"));
        return;
    }

    // 目录不存在就建(第一次上传时群里还没有 default/)
    if (!JZFileInfo(dirAbs).exists())
    {
        JZDir mk;
        if (!mk.mkpath(dirAbs))
        {
            respondJson(client, req, 400, Json::Value("创建目录失败: " + spaceRelOf(root, dirAbs)));
            return;
        }
    }
    const string target = codeNormalizePath(dirAbs + "/" + name);
    if (!JZFileOps::pathInRoot(root, target))
    {
        respondJson(client, req, 400, Json::Value("目标路径越界"));
        return;
    }
    JZFileInfo ti(target);
    if (ti.exists() && ti.isDir())
    {
        respondJson(client, req, 400, Json::Value("同名目录已存在: " + name));
        return;
    }

    JZFile f;
    if (!f.open(target, "wb"))
    {
        respondJson(client, req, 400, Json::Value("写文件失败(权限?): " + name));
        return;
    }
    const int written = f.write(bytes);
    f.close();
    if (written != bytes.size())
    {
        respondJson(client, req, 400, Json::Value("写入不完整: " + name));
        return;
    }

    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["path"] = spaceRelOf(root, target);
    out["size"] = (Json::Int64)bytes.size();
    respondJson(client, req, 200, out);
}

void JZAgentHttpServer::onApiSpaceFileMkdir(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/space/files/mkdir");

    const JZChatSession s = sessionOf(req);
    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }
    const string cid = body.get("channelId", "").asString();
    string sid;
    if (!chatCanSeeSpace(s, cid, sid))
    {
        respondJson(client, req, 403, Json::Value("无权在该群空间新建目录"));
        return;
    }
    const string root = chatSpaceRoot(cid);
    if (root.empty())
    {
        respondJson(client, req, 500, Json::Value("群文件空间未启用(server 没有数据目录)"));
        return;
    }
    const string dirAbs = chatSpaceAbs(cid, body.get("dir", "").asString());
    if (dirAbs.empty())
    {
        respondJson(client, req, 400, Json::Value("dir 非法(只能是群空间内的相对路径)"));
        return;
    }
    JZDir mk;
    if (!JZFileInfo(dirAbs).exists() && !mk.mkpath(dirAbs))
    {
        respondJson(client, req, 400, Json::Value("打开目录失败: " + spaceRelOf(root, dirAbs)));
        return;
    }
    string outPath, error;
    if (!JZFileOps::create(root, dirAbs, body.get("name", "").asString(), true, outPath, error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["path"] = spaceRelOf(root, outPath);
    respondJson(client, req, 200, out);
}

void JZAgentHttpServer::onApiSpaceFileRename(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/space/files/rename");

    const JZChatSession s = sessionOf(req);
    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }
    const string cid = body.get("channelId", "").asString();
    string sid;
    if (!chatCanSeeSpace(s, cid, sid))
    {
        respondJson(client, req, 403, Json::Value("无权修改该群文件"));
        return;
    }
    const string root = chatSpaceRoot(cid);
    if (root.empty())
    {
        respondJson(client, req, 500, Json::Value("群文件空间未启用(server 没有数据目录)"));
        return;
    }
    const string abs = chatSpaceAbs(cid, body.get("path", "").asString());
    if (abs.empty() || abs == root)
    {
        respondJson(client, req, 400, Json::Value("path 非法(只能是群空间内的相对路径)"));
        return;
    }
    string outPath, error;
    if (!JZFileOps::renamePath(root, abs, body.get("name", "").asString(), outPath, error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["path"] = spaceRelOf(root, outPath);
    respondJson(client, req, 200, out);
}

void JZAgentHttpServer::onApiSpaceFileDelete(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/space/files/delete");

    const JZChatSession s = sessionOf(req);
    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }
    const string cid = body.get("channelId", "").asString();
    string sid;
    if (!chatCanSeeSpace(s, cid, sid))
    {
        respondJson(client, req, 403, Json::Value("无权删除该群文件"));
        return;
    }
    const string root = chatSpaceRoot(cid);
    if (root.empty())
    {
        respondJson(client, req, 500, Json::Value("群文件空间未启用(server 没有数据目录)"));
        return;
    }
    const string abs = chatSpaceAbs(cid, body.get("path", "").asString());
    if (abs.empty() || abs == root)
    {
        respondJson(client, req, 400, Json::Value("path 非法(只能是群空间内的相对路径)"));
        return;
    }
    string error;
    if (!JZFileOps::remove(root, abs, error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    respondJson(client, req, 200, out);
}

Json::Value JZAgentHttpServer::projectsJson() const
{
    struct Agg
    {
        std::string rootDir;
        bool online = false;
        std::map<std::string, std::pair<long long, int>> dirs;   // path -> (最近使用, 次数)
    };
    std::map<std::string, Agg> aggs;

    for (const auto &kv : m_cliLink->onlineByConn())
    {
        const JZCliServerOnlineAgent &a = kv.second;
        Agg &g = aggs[a.agentId];
        g.online = true;
        g.rootDir = a.rootDir.empty() ? a.project : a.rootDir;
    }
    for (const auto &kv : m_cliLink->tasks())
    {
        const JZAgentCliServer::TaskRecord &r = kv.second;
        if (r.project.empty())
            continue;
        Agg &g = aggs[r.agentId];
        auto it = g.dirs.find(r.project);
        if (it == g.dirs.end())
            g.dirs[r.project] = std::make_pair(r.startMs, 1);
        else
        {
            it->second.first = std::max(it->second.first, r.startMs);
            ++it->second.second;
        }
    }

    Json::Value arr(Json::arrayValue);
    for (const auto &kv : aggs)
    {
        Json::Value j(Json::objectValue);
        j["agentId"] = kv.first;
        j["online"] = kv.second.online;
        j["rootDir"] = kv.second.rootDir;
        Json::Value ps(Json::arrayValue);
        for (const auto &d : kv.second.dirs)
        {
            Json::Value p(Json::objectValue);
            p["path"] = d.first;
            p["lastMs"] = (Json::Int64)d.second.first;
            p["count"] = d.second.second;
            ps.append(p);
        }
        j["projects"] = ps;
        arr.append(j);
    }
    return arr;
}

void JZAgentHttpServer::onApiProjects(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/projects");
    respondJson(client, req, 200, projectsJson());
}

void JZAgentHttpServer::broadcastProjectsEvent()
{
    Json::Value v(Json::objectValue);
    v["kind"] = "projects";
    v["projects"] = projectsJson();
    broadcastPageEvent("projects", v);
}

void JZAgentHttpServer::onApiUserSettings(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        Json::Value v(Json::objectValue);
        v["error"] = "未登录";
        v["reason"] = "none";
        respondJson(client, req, 401, v);
        return;
    }

    Json::Value settings(Json::objectValue);
    string text;
    if (m_chat && m_chat->getUserSettings(s.userId, text) && !text.empty())
    {
        Json::Reader reader;
        Json::Value parsed;
        if (reader.parse(text, parsed) && parsed.isObject())
            settings = parsed;
    }

    if (req.methodString() == "GET")
    {
        Json::Value out(Json::objectValue);
        out["ok"] = true;
        out["settings"] = settings;
        const string key = req.queryParam("key");
        if (!key.empty())
        {
            out["key"] = key;
            out["value"] = settings.isMember(key)
                ? settings[key] : Json::Value(Json::nullValue);
        }
        respondJson(client, req, 200, out);
        return;
    }

    if (req.methodString() != "POST")
    {
        Json::Value v(Json::objectValue);
        v["error"] = "只支持 GET / POST";
        respondJson(client, req, 405, v);
        return;
    }

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        Json::Value v(Json::objectValue);
        v["error"] = "请求体必须是 JSON 对象";
        respondJson(client, req, 400, v);
        return;
    }

    const string key = body.get("key", "").asString();
    Json::Value out(Json::objectValue);
    if (!key.empty())
    {
        if (body.get("delete", false).asBool())
            settings.removeMember(key.c_str());
        else
            settings[key] = body.get("value", Json::Value(Json::nullValue));
        out["key"] = key;
        out["value"] = settings.isMember(key)
            ? settings[key] : Json::Value(Json::nullValue);
    }
    else if (body.isMember("settings") && body["settings"].isObject())
    {
        settings = body["settings"];
    }
    else
    {
        Json::Value v(Json::objectValue);
        v["error"] = "需要 key/value 或 settings";
        respondJson(client, req, 400, v);
        return;
    }

    if (!m_chat || !m_chat->setUserSettings(s.userId, Json::FastWriter().write(settings)))
    {
        Json::Value v(Json::objectValue);
        v["error"] = "保存设置失败";
        respondJson(client, req, 500, v);
        return;
    }
    out["ok"] = true;
    out["settings"] = settings;
    respondJson(client, req, 200, out);
}

void JZAgentHttpServer::onApiWorkspace(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        Json::Value v(Json::objectValue);
        v["error"] = "未登录";
        v["reason"] = "none";
        respondJson(client, req, 401, v);
        return;
    }
    if (req.methodString() != "POST" || !m_cliLink)
    {
        Json::Value v(Json::objectValue);
        v["error"] = "只支持 POST";
        respondJson(client, req, req.methodString() == "POST" ? 503 : 405, v);
        return;
    }

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        Json::Value v(Json::objectValue);
        v["error"] = "请求体必须是 JSON 对象";
        respondJson(client, req, 400, v);
        return;
    }
    const string agentId = body.get("agentId", "").asString();
    const string dir = body.get("dir", "").asString();
    if (agentId.empty())
    {
        Json::Value v(Json::objectValue);
        v["error"] = "缺少 agentId";
        respondJson(client, req, 400, v);
        return;
    }

    // userId 只认会话, 不读请求体: 一个用户改不了别人的工作区/监视表。
    m_cliLink->pushWorkspace(s.userId, agentId, dir);   // 离线也记着, 等 cli 下次 hello 再推

    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["agentId"] = agentId;
    out["userId"] = s.userId;
    out["dir"] = dir;
    respondJson(client, req, 200, out);
}

Json::Value JZAgentHttpServer::snapshotTask(const string &taskId) const
{
    auto it = m_cliLink->tasks().find(taskId);
    if (it == m_cliLink->tasks().end())
        return Json::Value(Json::nullValue);
    return m_cliLink->taskJson(it->second);
}

// 单个 agent 的详情: 内置 agent / 在线 cli / 本机子进程, 三选一
void JZAgentHttpServer::onApiAgentDetail(JZHttpServerClient *client, const JZHttpRequest &req)
{

    const string id = req.queryParam("id");
    if (id.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 id"));
        return;
    }

    Json::Value out(Json::objectValue);
    Json::Value all = m_cliLink->onlineAgentsJson();
    for (Json::ArrayIndex i = 0; i < all.size(); ++i)
    {
        if (all[i].get("agentId", "").asString() != id)
            continue;
        out["kind"] = all[i].get("builtin", false).asBool() ? "builtin" : "hub";
        out["info"] = all[i];
        break;
    }

    // 离线但有档案: 仍然给详情(列表页允许点进一台已经掉线的 agent)
    if (!out.isMember("info"))
    {
        auto ki = m_known.find(id);
        if (ki != m_known.end())
        {
            const KnownAgent &a = ki->second;
            Json::Value j(Json::objectValue);
            j["agentId"] = a.agentId;
            j["name"] = a.name;
            j["version"] = a.version;
            j["rootDir"] = a.rootDir;
            j["modelName"] = a.modelName;
            j["online"] = false;
            j["busy"] = false;
            j["taskId"] = "";
            j["round"] = 0;
            j["lastSeen"] = (Json::Int64)a.lastSeen;
            j["firstSeen"] = (Json::Int64)a.firstSeen;
            j["connects"] = a.connects;
            j["lastEventType"] = "";
            j["nodes"] = Json::Value(Json::arrayValue);
            // 模型集合: 控制台的"切换模型"下拉靠 modelList(没有就退回 modelWindows 的键);
            // 离线时也必须给全, 否则只剩默认那一个。
            if (!a.modelWindows.empty())
            {
                Json::Value mw(Json::objectValue);
                Json::Value list(Json::arrayValue);
                for (const auto &m : a.modelWindows)
                {
                    mw[m.first] = m.second;
                    list.append(m.first);
                }
                j["modelWindows"] = mw;
                j["modelList"] = list;
            }
            out["kind"] = "offline";
            out["info"] = j;
        }
    }

    if (!out.isMember("info"))
    {
        auto it = m_agents.find(id);
        if (it == m_agents.end())
        {
            Json::Value e(Json::objectValue);
            e["error"] = "没有这个 agent: " + id + "(既不在线, 也不是本地子进程)";
            Json::Value ids(Json::arrayValue);
            for (Json::ArrayIndex i = 0; i < all.size(); ++i)
                ids.append(all[i].get("agentId", ""));
            for (const auto &kv : m_agents)
                ids.append(kv.first);
            e["known"] = ids;
            respondJson(client, req, 404, e);
            return;
        }
        JZCliServerAgentInstance *inst = it->second;
        Json::Value j(Json::objectValue);
        j["agentId"] = id;
        j["name"] = id;
        j["kind"] = "inproc";
        j["state"] = (int)inst->state;
        j["startTime"] = (Json::Int64)inst->startTime;
        j["nodes"] = Json::Value(Json::arrayValue);
        out["kind"] = "inproc";
        out["info"] = j;
    }

    out["tasks"] = m_cliLink->tasksJson(id, "", 20, "", kOriginUser);   // 台账只列人下发的任务
    out["card"] = agentCardJson(id);      // A2A: 能力自述, 详情页直接渲染

    // 记住"最后打开的是哪台 agent": 单页壳启动时用它决定 /agent 默认看哪台,
    // 不用等 JS 先拉一遍 projects 再猜(首屏也不会闪一下别的 agent)。
    // 只影响"打开哪页", 不是身份凭据 —— 真正的鉴权在 /api/* 的会话 token。
    JZHttpCookie last("jz_agent", id);
    last.path = "/";
    last.httpOnly = true;
    last.sameSite = "Lax";
    last.secure = isClientHttps(req, m_config.http.sslEnabled);
    last.maxAge = 30 * 24 * 3600;         // 30 天
    respondJson(client, req, 200, out, &last);
}

// 这个 id 还值得打开吗: 在线的、内置的、见过的(离线档案)、本地子进程都算
bool JZAgentHttpServer::agentKnown(const string &id) const
{
    if (id.empty())
        return false;
    if (m_cliLink->connOf(id) != 0)
        return true;
    if (m_known.find(id) != m_known.end())
        return true;
    return m_agents.find(id) != m_agents.end();
}

// 删除一台 agent 的档案(只删"曾经连过"的记录; 默认保留历史任务)
void JZAgentHttpServer::onApiAgentForget(JZHttpServerClient *client, const JZHttpRequest &req)
{
    // 删除档案(还可能带 withTasks=1 连任务记录一起删): 不可逆, 必须 POST
    if (!requirePost(client, req))
        return;

    string id = req.queryParam("agentId");
    if (id.empty())
        id = req.queryParam("id");
    if (id.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 agentId"));
        return;
    }
    if (m_cliLink->connOf(id) != 0)
    {
        // 在线就删会导致"列表没了但连接还在", 下一次心跳又冒出来
        Json::Value e(Json::objectValue);
        e["error"] = "这台 agent 还在线, 先停掉它(或等它掉线)再删";
        e["online"] = true;
        respondJson(client, req, 409, e);
        return;
    }

    auto it = m_known.find(id);
    if (it == m_known.end())
    {
        Json::Value e(Json::objectValue);
        e["error"] = "列表里没有这台 agent";
        respondJson(client, req, 404, e);
        return;
    }
    m_known.erase(it);
    saveAgentStore();

    int removedTasks = 0;
    if (req.queryParam("withTasks") == "1")
    {
        // 任务记录的删除/排序/落盘都由 cli 通信类负责
        removedTasks = m_cliLink->deleteTasksOfAgent(id);
    }

    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["agentId"] = id;
    j["removedTasks"] = removedTasks;
    j["note"] = removedTasks ? "已删除 agent 及其任务记录"
                             : "只从列表移除; 任务记录保留(加 withTasks=1 可一并删除)";
    jzInfo().noquote().nospace() << "agent 档案删除: " << id << "  tasks=" << removedTasks;
    respondJson(client, req, 200, j);
}

void JZAgentHttpServer::servePage(JZHttpServerClient *client, const JZHttpRequest &req,
                                 const std::string &name)
{
    // 单页壳: 页面路由统一回 app.html, 具体视图/移动端分支由前端路由决定(spa.js)。
    const string path = dashboardDir() + "/" + name;
    ifstream ifs(path, ios::binary);
    if (!ifs)
    {
        respondText(client, req, 404,
                    "页面不存在: " + path + " (发布时要带上 server_web/)", "text/plain; charset=utf-8");
        return;
    }
    stringstream ss;
    ss << ifs.rdbuf();
    // 登录态页面一律 no-store: 既避免旧 HTML 里的 ?v= 缓存导致前端改完看不到,
    // 也避免退出后浏览器后退直接从缓存/bfcache 恢复出带数据的页面。
    // 不再按 UA 返回不同页面, 所以不需要 Vary: User-Agent。
    respondText(client, req, 200, ss.str(), "text/html; charset=utf-8", "no-store");
}

// 未知路径: 单页只接管自己认识的路由, 其余必须是 404。
//   · /api/*      → JSON 404(回 HTML 的话调用方 parse 失败更难查)
//   · 已知页面路由(容忍尾斜杠) → 200 壳(浏览器/书签写 /chat/ 这种也算对)
//   · 其它        → 404 页面(404.html), 状态码就是 404
void JZAgentHttpServer::onNotFound(JZHttpServerClient *client, const JZHttpRequest &req)
{
    string p = req.path();
    while (p.size() > 1 && p.back() == '/')
        p.pop_back();

    if (p.compare(0, 5, "/api/") == 0)
    {
        Json::Value j(Json::objectValue);
        j["error"] = "接口不存在: " + p;
        respondJson(client, req, 404, j);
        return;
    }

    static const char *kPages[] = {"/", "/chat", "/agent", "/manage", "/login", "/register"};
    for (size_t i = 0; i < sizeof(kPages) / sizeof(kPages[0]); ++i)
    {
        if (p == kPages[i])
        {
            servePage(client, req, "app.html");
            return;
        }
    }

    const string file = dashboardDir() + "/404.html";
    ifstream ifs(file.c_str(), ios::binary);
    if (!ifs)
    {
        respondText(client, req, 404, "页面不存在: " + p, "text/plain; charset=utf-8", "no-store");
        return;
    }
    stringstream ss;
    ss << ifs.rdbuf();
    respondText(client, req, 404, ss.str(), "text/html; charset=utf-8", "no-store");
    // 扫描器/书签会频繁打 404, 用 debug 级别, 别把 Server.log 刷满
    jzDebug().noquote() << "404: " << p;
}

// ---------------------------------------------------------------------------
// 任务下发: 核心(HTTP 与 server 内置 agent 的工具共用)
//   返回 200 = 已登记同步等待(调用方**不要**再回包, 回包在 taskEnd/done 时发出)
//   返回 202 = 已接受(异步)
//   返回 >=400 = 失败(ack 里有 error, 调用方直接回包)
// ---------------------------------------------------------------------------
int JZAgentHttpServer::submitTask(const Json::Value &body, JZHttpServerClient *waiter,
                                 Json::Value &ack, string &error,
                                 const string &origin, const string &parentTaskId,
                                 const string &acceptEncoding)
{
    // A2A SendMessage 是唯一入口。cli 的 /task 载荷在边界转换一次, 对外不再出现 prompt/verify_cmd。
    string prompt = messageText(body);
    // 图片附件(多模态): 网页传来的 data URL 数组, 原样透传给 cli(它的 extractImages 认这个字段)。
    // 允许"只发图不写字" —— 与 cli 侧同一口径。
    const Json::Value &images = body["images"];
    const bool hasImages = images.isArray() ? images.size() > 0 : images.isString();
    // 控制台的多模态附件(音频/视频): [{kind, path, name, size, mime, dur}], 文件已经由网页
    // 传到公共空间(<dataDir>/spaces/public/…), 这里只带**相对路径**。
    // 为什么不和群聊一样传 data URL: 一条 10MB 的视频 base64 后 13MB, 直接撞控制面
    // 10MB 单包上限(JZNetPackManager), 也会把 tasks.db 的 payload 撑爆。
    // 模型吃不进音视频 → 不假装它能看/听, 只把"有什么文件、在哪"如实写进 prompt,
    // 让它自己用工具(file_sync pull / terminal_run)去取。
    Json::Value media = body["media"];
    if (!media.isArray())
        media = Json::Value(Json::arrayValue);
    // 每条附件必须指向**公共空间里确实存在的文件**: 前端把文件传到
    // <dataDir>/spaces/public/<path>, 这里用 chatSpaceAbs 校验(与群聊附件同一套口径:
    // 不解析 `..`、只收相对路径、规范化后必须仍在 root 内)。
    // 不校验的话, 前端塞一个任意盘符路径进来, 就被原样写进 prompt 让 agent 去读。
    {
        Json::Value clean(Json::arrayValue);
        for (Json::ArrayIndex i = 0; i < media.size(); ++i)
        {
            if (!media[i].isObject())
                continue;
            const string rel = media[i].get("path", "").asString();
            const string abs = chatSpaceAbs(kChatPublicSpaceId, rel);
            if (abs.empty())
            {
                error = "media 路径非法(只能是公共空间内的相对路径): " + rel;
                ack["error"] = error;
                return 400;
            }
            JZFileInfo fi(abs);
            if (!fi.exists() || !fi.isFile())
            {
                error = std::string("media 文件不存在，请重新上传: ") + rel;
                ack["error"] = error;
                return 400;
            }
            Json::Value o(media[i]);
            o["size"] = (Json::Int64)fi.size();       // 大小以磁盘为准
            clean.append(o);
        }
        media = clean;
    }
    const bool hasMedia = media.size() > 0;
    if (prompt.empty() && !hasImages && !hasMedia)
    {
        error = "缺少 message.parts[].text（只发图片/音视频时请用 images / media 字段）";
        ack["error"] = error;
        return 400;
    }
    string agentId = body.get("agentId", "").asString();
    if (agentId.empty() && m_cliLink->onlineCount() == 1)
        agentId = m_cliLink->onlineByConn().begin()->second.agentId;   // 只有一台就默认它
    if (agentId.empty())
    {
        error = "缺少 agentId(当前在线 " + to_string(m_cliLink->onlineCount()) + " 台)";
        ack["error"] = error;
        return 400;
    }

    // 网页「模型」选择: 只对这一条任务生效(cli/内置 agent 都只认各自配置里已有的名字)
    string wantModel;
    if (body.isMember("modelName") && body["modelName"].isString())
        wantModel = body["modelName"].asString();

    Json::Value cliBody(Json::objectValue);
    // 媒体附件说明(见下面)。单独留一份: 续聊时 cliBody["prompt"] 会被群聊上下文提示词覆盖,
    // 覆盖后还得把这段拼回去, 否则第二轮之后模型就看不到"有附件"这件事了。
    string mediaBlock;
    // 控制台的多模态附件(音频/视频): 文件已由网页传到公共空间(<dataDir>/spaces/public/…),
    // 这里只带**相对路径**。模型吃不进音视频, 所以不假装它能看/听 —— 把"有什么文件、
    // 在哪"如实写进 prompt, 让它自己用工具(file_sync pull / terminal_run)去取。
    // 放 prompt 而不是新开一个字段: cli 侧的 extractImages 只认图片, 加字段它也不认识;
    // 写进 prompt 是唯一现在就能生效的路子, 而且信息是"人对模型说的话", 本就该在 prompt 里。
    if (hasMedia)
    {
        mediaBlock = "\n\n[本次带了 " + to_string((int)media.size()) +
                     " 个媒体附件(在公共空间, 我看不到画面/听不到声音)]";
        for (Json::ArrayIndex i = 0; i < media.size(); ++i)
        {
            if (!media[i].isObject())
                continue;
            const Json::Value &a = media[i];
            const string kind = a.get("kind", "").asString();
            const string label = kind == "audio" ? "音频" : (kind == "video" ? "视频" : "图片");
            char durBuf[64] = {0};
            const double dur = a.get("dur", 0.0).asDouble();
            if (dur > 0)
                snprintf(durBuf, sizeof(durBuf), ", 时长 %.1f 秒", dur);
            char sizeBuf[64] = {0};
            const long long sz = a.get("size", (Json::Int64)0).asInt64();
            if (sz > 0)
                snprintf(sizeBuf, sizeof(sizeBuf), ", %.1f MB", (double)sz / (1024.0 * 1024.0));
            mediaBlock += "\n  " + to_string((int)i + 1) + ". " + label + ": " +
                          a.get("path", "").asString() +
                          " (" + a.get("mime", "").asString() + durBuf + sizeBuf + ")";
        }
        mediaBlock += "\n需要内容时请自己用工具获取(公共空间 space=public, 例如 file_sync pull 下来再分析),"
                      " 不要凭空猜测里面有什么。";
        prompt += mediaBlock;
    }
    cliBody["prompt"] = prompt;
    // ⚠ 以前这里只搬了 prompt/verify_cmd 等字段, images 被**静默丢掉** —— 网页传了图、cli 也支持,
    //   但中间这一层没转, 模型只看到文字(2026-11-12 实测: 模型跑去 workspace 里找文件猜内容)。
    if (!images.isNull())
        cliBody["images"] = images;
    // 不向 cli 下发 verify_cmd / verify_script / verify_timeout / max_verify_rounds:
    // HTTP 与 server 通信不携带任意执行命令; 本地直接 API(benchmark)仍保留验证能力。
    if (!wantModel.empty())
        cliBody["modelName"] = wantModel;
    cliBody["use_memory"] = false;
    if (body.isMember("maxRetries"))      cliBody["max_retries"] = body["maxRetries"];
    if (body.isMember("maxRounds"))       cliBody["max_rounds"] = body["maxRounds"];
    // LLM 验证(Goal 模式): 网页可指定 verifyMode=llm / verifyPrompt / maxVerifyRounds。
    // 脚本/命令类 verify 字段仍由 stripVerifyFields 屏蔽, 不放行任意命令执行。
    {
        string verifyMode;
        if (body.isMember("verifyMode") && body["verifyMode"].isString())
            verifyMode = str_toLower(str_trimmed(body["verifyMode"].asString()));
        else if (body.isMember("verify_mode") && body["verify_mode"].isString())
            verifyMode = str_toLower(str_trimmed(body["verify_mode"].asString()));
        if (!verifyMode.empty())
        {
            if (verifyMode != "llm")
            {
                error = "verifyMode 只支持 llm(脚本验证命令不通过 HTTP 下发)";
                ack["error"] = error;
                return 400;
            }
            cliBody["verify_mode"] = verifyMode;
        }
        string verifyPrompt;
        if (body.isMember("verifyPrompt") && body["verifyPrompt"].isString())
            verifyPrompt = body["verifyPrompt"].asString();
        else if (body.isMember("verify_prompt") && body["verify_prompt"].isString())
            verifyPrompt = body["verify_prompt"].asString();
        if (!verifyPrompt.empty())
            cliBody["verify_prompt"] = verifyPrompt;
        if (body.isMember("maxVerifyRounds") && body["maxVerifyRounds"].isInt())
            cliBody["max_verify_rounds"] = body["maxVerifyRounds"].asInt();
        else if (body.isMember("max_verify_rounds") && body["max_verify_rounds"].isInt())
            cliBody["max_verify_rounds"] = body["max_verify_rounds"].asInt();
    }
    // 网页上切换目录: 任务自带工作目录, cli 按它选/建任务对象(不改进程配置)
    const string wantRoot = body.get("rootDir", "").asString();
    if (!wantRoot.empty())
        cliBody["rootDir"] = wantRoot;

    // 群聊 bot: cli 按 users.id 认人, 定义随 body.botConfig 一起下发(真源在 chat.db)。
    // 这里只透传 id, 不做校验。
    const string wantBot = body.get("bot", "").asString();
    if (!wantBot.empty())
    {
        cliBody["bot"] = wantBot;
        if (body.isMember("botConfig") && body["botConfig"].isObject())
            cliBody["botConfig"] = body["botConfig"];
        // bot 任务的工作目录**只**由 botConfig.dir 决定(相对 cli rootDir), 请求里带来的
        // rootDir 一律丢掉: 它可能是前端记着的旧目录(工作区选择器的 localStorage),
        // 早被删了就会让整条任务"工作目录不存在"; 而且会把 bot 目录拼到一个别的根下面。
        cliBody.removeMember("rootDir");
    }

    // 群聊位置: 把 channelId 原样透传给 cli —— 工具按它把产物落到对应群的空间。
    if (body.isMember("channelId") && body["channelId"].isString())
        cliBody["channelId"] = body["channelId"];
    // 群背景(群名/简介/文件空间约定): 进 cli 的 system prompt —— 不占对话历史, 每轮都在。
    // 与 channelId 同一条边界: 这里只透传, 没有就不发(控制台/脚本任务没有群)。
    if (body.isMember("groupContext") && body["groupContext"].isString())
        cliBody["groupContext"] = body["groupContext"];

    // 「接着说」: 请求里带 taskId 就复用那条任务 —— 同一个任务号接着写, 前端聊天区天然连续。
    // 不带(或查不到)就照旧新建一条。
    JZAgentCliServer::TaskRecord *contRec = nullptr;
    const string contId = body.get("taskId", "").asString();
    if (!contId.empty())
    {
        contRec = m_cliLink->findTask(contId);
        if (!contRec)
        {
            error = "要接续的任务不存在: " + contId;
            ack["error"] = error;
            return 404;
        }
        if (contRec->agentId != agentId)
        {
            error = "任务 " + contId + " 属于 agent " + contRec->agentId + ", 不能接着它发给 " + agentId;
            ack["error"] = error;
            return 400;
        }
        if (isWorkingState(contRec->state) ||
            m_taskWaiters.find(contId) != m_taskWaiters.end())
        {
            error = "任务 " + contId + " 还在执行, 不能接着说";
            ack["error"] = error;
            return 409;
        }
        // 续聊上下文以 ctx 文件为准: 没有就没法真正接着聊, 不要静默当新会话跑。
        const TaskContext savedCtx = m_cliLink->loadContextFile(contRec->contextId);
        if (savedCtx.history.empty())
        {
            error = "任务 " + contId + " 没有可继续的上下文";
            ack["error"] = error;
            return 409;
        }
    }

    const string taskId = contRec ? contRec->taskId
                                  : ("t" + to_string(JZDateTime::currentMSecsSinceEpoch()) + "-"
                                     + to_string(++m_taskSeq));

    // 「无响应」判定: 距**最后一条事件**超过 timeoutMs 才算超时, 由 5s 巡检(reapStuckTasks)
    // 用 JZPlatform::getTickCountMs() 比较, 不给每个任务单开定时器 —— 慢但一直在推事件的
    // 任务不会被误杀, 真正没动静的(LLM 不响应 / cli 失联)才会被判失败。
    int timeoutMs = body.get("taskTimeoutMs", 900000).asInt();
    if (timeoutMs < 1000) timeoutMs = 1000;
    if (timeoutMs > 24 * 3600 * 1000) timeoutMs = 24 * 3600 * 1000;

    if (waiter)
    {
        // 提交方提前断开: 只丢回包通道, 任务照跑(cli 侧行为与 HTTP /task 一致)
        connect(static_cast<JZSignal<JZObject*>*>(&waiter->sigDestroyed), this, [this](JZObject *obj)
        {
            for (auto &kv : m_taskWaiters)
                if (kv.second.client == static_cast<JZHttpServerClient *>(obj))
                    kv.second.client = nullptr;
        });
    }

    // ---- 远端 cli: 走控制面 ----
    const uint64_t conn = m_cliLink->connOf(agentId);
    if (conn == 0)
    {
        error = "没有在线的 agent: " + agentId;
        ack["error"] = error;
        Json::Value ids(Json::arrayValue);
        for (const auto &kv : m_cliLink->connByAgent())
            ids.append(kv.first);
        ack["online"] = ids;
        return 404;
    }

    JZCliServerOnlineAgent *agent = m_cliLink->agentOf(conn);
    // 注意: 这里**不再**因为 agent.busy 就 409 —— cli 侧有任务队列(task.queues),
    // 忙时它会自己排队, server 拦下来反而把"多队列"能力废掉了。

    // 先落记录: 后面任何一条退出路径都能查到它(接着说 = 往原记录里追加一轮)
    if (contRec)
    {
        // 群聊来源任务: 像群里 @bot 一样给这轮补上"群聊背景 + 说话人身份",
        // 控制台继续说 bot 也知道话是谁说的; cli 收到的文本用同一个。
        const string ctxPrompt = chatContextualPrompt(contRec->taskId, body);
        if (!ctxPrompt.empty())
        {
            Json::Value body2(body);
            if (body2["message"]["parts"].isArray() && body2["message"]["parts"].size())
                body2["message"]["parts"][0]["text"] = ctxPrompt;
            // 群聊上下文提示词把 cliBody["prompt"] 整段换掉了 —— 媒体说明得拼回去
            cliBody["prompt"] = ctxPrompt + mediaBlock;
            m_cliLink->recordContinue(taskId, body2);
        }
        else
            m_cliLink->recordContinue(taskId, body);
    }
    else
        m_cliLink->recordCreate(taskId, agentId, body, origin, parentTaskId);

    // 群聊来源任务链的"接着说"(控制台 / 接口直连): 请求体里没有 bot / botConfig /
    // channelId / groupContext —— 前端并不知道这些。但它们全都进 cli 的 system prompt
    // (bot 人格、工作目录 botConfig.dir、群背景块、group_info 工具行), 少一项这一轮的
    // 提示词就与上一轮不同, cli 重算上下文指纹必然对不上, 直接被判"上下文校验失败"
    // (2026-12-11 实测: 控制台对群聊任务续一句 → 校验失败)。
    // 所以按任务记录把这几项补齐, 保证同一条链每一轮的 system prompt 字节一致。
    if (contRec && contRec->origin == "chat" && contRec->billing.isObject())
    {
        const string chId = contRec->billing.get("channelId", "").asString();
        const string bKey = contRec->billing.get("botKey", "").asString();
        if (!chId.empty() && !bKey.empty())
        {
            Json::Value bot;
            string botAgentId, botId;
            if (findBot(bKey, bot, botAgentId, botId))
            {
                if (!cliBody.isMember("bot"))
                    cliBody["bot"] = bKey;
                if (!cliBody.isMember("botConfig"))
                    cliBody["botConfig"] = bot;      // 与 chatDispatchMentions 同一份 bots 行
            }
            if (!cliBody.isMember("channelId"))
                cliBody["channelId"] = chId;
            if (!cliBody.isMember("groupContext"))
                cliBody["groupContext"] = chatGroupPreamble(chId, bKey);
            // 工作目录: 群聊链的产物目录 = botConfig.dir(chatDispatchMentions 从不发 rootDir)。
            // 控制台续聊会把页面上"工作目录"框里的值带过来 —— 那可能是别的任务留下的、早就
            // 不存在的路径(2026-12-11 实测 rootDir=C:/.../build/tmp/skroot), cli 会因为
            // "工作目录不存在"整条拒跑, 与群聊链的目录口径也不一致。这里直接丢掉, 让 cli
            // 按 botConfig.dir 取。
            cliBody.removeMember("rootDir");
        }
    }

    // 续会话: 这条会话的对话快照(没有 = 新会话)。cli 端一次性任务对象, 必须显式带过去。
    // 读出来先过单包预算: 超限就在应用层裁历史, 不让 formatPacket 撞 FATAL。
    JZAgentCliServer::TaskRecord *recCtx = m_cliLink->findTask(taskId);
    Json::Value submitCtx;
    if (recCtx)
        submitCtx = taskContextToJson(m_cliLink->loadContextFile(recCtx->contextId));
    // 压缩只影响"发给模型的这一段": ctx 文件保留完整历史(聊天记录要用),
    // 取上下文时从最后一条 summary 开始截 —— 摘要在内, 它前面的都是被压缩掉的旧消息。
    trimHistoryToLastSummary(submitCtx);
    // 号池借号: 把这次任务要用的端点/token/能力塞进 cliBody["llm"]。
    // 池没配 = 空操作(沿用 llm 清单的老路径, 兼容测试/独立运行)。
    if (!injectTaskLlm(taskId, cliBody, error))
    {
        error = "任务 " + taskId + ": " + error;
        ack["error"] = error;
        ack["taskId"] = taskId;
        m_cliLink->recordFail(taskId, kStateFailed, error);
        return 503;
    }

    JZHubPackTaskSubmit submit;
    if (!fitTaskSubmitContext(submitCtx, cliBody, taskId, submit, error))
    {
        error = "任务 " + taskId + ": " + error;
        ack["error"] = error;
        ack["taskId"] = taskId;
        m_cliLink->recordFail(taskId, kStateFailed, error);
        releaseTaskAccount(taskId);   // 没发出去: 只退还租约, 不动号的状态
        return 413;
    }
    if (submitCtx.isObject())
        jzInfo() << "续会话: " << taskId << " 带上 " << submitCtx["history"].size() << " 条历史";

    // 执行状态(无响应超时判定)归 cli 通信类; 这里只记 HTTP 挂起回包通道
    m_cliLink->markTaskRunning(taskId, agentId,
                               JZDateTime::currentMSecsSinceEpoch(),
                               JZPlatform::getTickCountMs(), timeoutMs);
    if (waiter)
    {
        TaskWaiter pending;
        pending.taskId = taskId;
        pending.agentId = agentId;
        pending.client = waiter;
        pending.acceptEncoding = acceptEncoding;
        m_taskWaiters[taskId] = pending;
    }

    agent->busy = true;
    agent->taskId = taskId;
    agent->round = 0;

    m_cliLink->sendPack(conn, &submit);
    jzInfo().noquote().nospace() << "任务下发: " << taskId << " -> " << agentId;

    ack = m_cliLink->taskJson(*m_cliLink->findTask(taskId));          // SendMessage 的回包就是一个 Task
    return waiter ? 200 : 202;
}

int JZAgentHttpServer::submitTaskForTool(const Json::Value &body, Json::Value &ack, string &error)
{
    // server_* 工具派出去的活: 记成 agent 来源, 不等回包。
    return submitTask(body, nullptr, ack, error, kOriginAgent);
}

// ---------------------------------------------------------------------------
// A2A SendMessage(POST /api/tasks): 默认阻塞到终态; returnImmediately=true 立即回 Task。
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onApiTasks(JZHttpServerClient *client, const JZHttpRequest &req)
{
    // 下发任务 = 让 agent 在本机跑东西, 是最重的副作用接口: 与其它动作接口同一口径, 只收 POST
    // (文档里本来就写成 POST /api/tasks; 之前只是没强制)。
    if (!requirePost(client, req))
        return;

    SlowReqGuard slow("api/tasks(submit)");

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }
    // HTTP 入口不接受任意执行命令: 记录与下发都不带 verify 字段。
    stripVerifyFields(body);
    // 谁发起的: 会话里的用户(管理台/网页任务也计入统计)
    {
        const JZChatSession sess = sessionOf(req);
        if (sess.valid)
            body["submitter"] = sess.userId;
    }

    JZHttpServerClient *waiter = body.get("returnImmediately", false).asBool() ? nullptr : client;

    Json::Value ack(Json::objectValue);
    string error;
    const int code = submitTask(body, waiter, ack, error, std::string("user"),
                                std::string(), req.header("Accept-Encoding"));
    if (code == 200)
        return;   // 同步模式: 回包在 taskEnd / done 时发出
    respondJson(client, req, code, ack);
}

void JZAgentHttpServer::onApiTaskCancel(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!requirePost(client, req))
        return;

    // A2A CancelTask: 用 Task.id 指定任务(?id= 或 body {"id": "..."})
    string taskId = req.queryParam("id");
    if (taskId.empty())
    {
        Json::Value body;
        if (parseJsonText(string(req.body().data(), req.body().size()), body) && body.isObject())
            taskId = body.get("id", "").asString();
    }
    if (taskId.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 id"));
        return;
    }

    // ⚠ 不能以 m_taskWaiters 为"任务还在跑"的判据: 网页提交一律 returnImmediately=true
    // (waiter=nullptr, 根本不登记), 群聊/工具提交也不登记 —— 只按 waiter 找会让网页的
    // "取消任务"永远 404。真正的判据是任务记录处于 working 且对应 cli 在线。
    JZAgentCliServer::TaskRecord *rec = m_cliLink->findTask(taskId);
    if (!rec || !isWorkingState(rec->state))
    {
        Json::Value e(Json::objectValue);
        e["error"] = "没有这个在跑的任务: " + taskId;
        respondJson(client, req, 404, e);
        return;
    }

    const uint64_t conn = m_cliLink->connOf(rec->agentId);
    if (conn == 0 || !m_cliLink->hasHub())
    {
        Json::Value e(Json::objectValue);
        e["error"] = "任务对应的 cli 不在线, 无法取消: " + taskId;
        respondJson(client, req, 409, e);
        return;
    }

    JZHubPackTaskCancel cancel;
    cancel.taskId = taskId;
    m_cliLink->sendPack(conn, &cancel);

    // A2A CancelTask: 返回更新后的 Task, 且**不保证真的取消成功**(可能刚好已跑完)。
    // 状态仍是非终态是对的, 前端要继续跟到终态, 不能自己把徽标改成 canceled。
    respondJson(client, req, 202, m_cliLink->taskJson(*rec));
}

// 系统提示词弹窗点“忽略上下文指纹”: 直接清掉这条会话 ctx 存档里的 hash。
// body {"taskId": "..."} 或 ?taskId=...
void JZAgentHttpServer::onApiTaskIgnoreContextHash(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }
    string taskId = body.get("taskId", "").asString();
    if (taskId.empty())
        taskId = req.queryParam("taskId");
    if (taskId.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 taskId"));
        return;
    }
    if (!m_cliLink->clearContextHash(taskId))
    {
        respondJson(client, req, 404, Json::Value("任务没有可清理的上下文: " + taskId));
        return;
    }

    Json::Value ack(Json::objectValue);
    ack["ok"] = true;
    ack["taskId"] = taskId;
    respondJson(client, req, 200, ack);
}

// 删除历史任务记录: 只删"已经不在跑"的, 在跑的要先取消(删了取消/收尾都找不到记录)。
// POST /api/tasks/delete
//   body {"id": "..."} 或 {"ids": [...]}; 也接受 ?id=
void JZAgentHttpServer::onApiTaskDelete(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!requirePost(client, req))
        return;

    vector<string> ids;

    const string qid = req.queryParam("id");
    if (!qid.empty())
        ids.push_back(qid);

    Json::Value body;
    if (parseJsonText(string(req.body().data(), req.body().size()), body) && body.isObject())
    {
        const Json::Value &jid = body["id"];
        if (jid.isString() && !jid.asString().empty())
            ids.push_back(jid.asString());
        const Json::Value &list = body["ids"];
        if (list.isArray())
        {
            for (Json::ArrayIndex i = 0; i < list.size(); ++i)
                if (list[i].isString())
                    ids.push_back(list[i].asString());
        }
    }
    if (ids.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 id(或 ids 数组)"));
        return;
    }

    int removed = 0, canceled = 0;
    Json::Value skipped(Json::arrayValue);
    vector<string> goneCtx;      // 删掉的记录属于哪些会话: 会话彻底没了才清 ctx 文件
    for (const auto &tid : ids)
    {
        if (tid.empty())
            continue;
        auto it = m_cliLink->tasks().find(tid);
        if (it == m_cliLink->tasks().end())
            continue;

        // 还在跑: 先让 agent 停手再删。删完这条记录就没了, 后续事件/收尾都会因
        // m_cliLink->findTask() 查不到而自动丢弃(见 recordEvent/recordEnd 的空指针判断)。
        if (isWorkingState(it->second.state) ||
            m_taskWaiters.find(tid) != m_taskWaiters.end())
        {
            dropTaskStreams(tid);   // 先推 deleted 再取消: 取消可能同步收尾并关流
            const string agentId = it->second.agentId;
            const uint64_t conn = m_cliLink->connOf(agentId);
            if (conn != 0 && m_cliLink->hasHub())
            {
                JZHubPackTaskCancel cancel;
                cancel.taskId = tid;
                m_cliLink->sendPack(conn, &cancel);
            }
            ++canceled;
        }
        else
        {
            dropTaskStreams(tid);   // 已结束: 只是有人还挂着看
        }
        goneCtx.push_back(it->second.contextId);
        m_cliLink->deleteTask(tid);   // 删除/排序/SQLite 同步由 cli 通信类负责
        ++removed;
    }

    if (removed > 0)
    {
        for (const auto &cid : goneCtx)
            m_cliLink->dropContextIfUnused(cid);   // 这条会话一条任务都不剩了: 上下文文件也删掉
        jzInfo().noquote().nospace() << "任务记录删除: " << removed << " 条"
                                     << (canceled ? "(其中在跑的已请求取消)" : "");
    }

    Json::Value j(Json::objectValue);
    j["ok"] = removed > 0;
    j["removed"] = removed;
    j["canceled"] = canceled;
    j["skipped"] = skipped;
    if (removed == 0)
        j["error"] = "没有这条任务记录";
    respondJson(client, req, removed > 0 ? 200 : 404, j);
}

// ---------------------------------------------------------------------------
// 后台网页 + 管理 API
// ---------------------------------------------------------------------------
// 会话: cookie jz_user / X-JZ-Token / Authorization: Bearer 里带的是**随机会话 token**。
// 服务端只按 sha256(token) 查 sessions 表, 校验过期时间 + 用户状态; 改密/退出即删行。
JZAgentHttpServer::JZChatSession JZAgentHttpServer::sessionOf(const JZHttpRequest &req) const
{
    JZChatSession s;
    const string tk = tokenFromRequest(req);
    if (tk.empty() || !m_chat)
        return s;
    JZChatUser u;
    if (!m_chat->findSessionUser(jzAuthHashToken(tk), u))
        return s;
    s.userId = u.id;
    s.name = u.name;
    s.role = u.role;
    s.valid = true;
    return s;
}

// /api/* 的鉴权总闸。
// 白名单放行的只有群聊那几个接口: 普通用户登录后就该看到自己的群聊, 不该因为
// "没有管理台权限"连消息都发不出去。其余一律按角色判 —— 默认拒绝比"漏一条"安全。
static bool isMemberApi(const string &path)
{
    if (path.compare(0, 10, "/api/auth/") == 0)
        return true;
    if (path == "/api/user/settings") return true;   // 每个登录用户自己的设置
    if (path == "/api/channels") return true;
    if (path == "/api/channels/read") return true;   // 只改自己的读游标, handler 复核群可见性
    if (path == "/api/messages" || path == "/api/messages/delete") return true;
    // 联系人(能聊的人) / 单聊 / 找人: 普通用户的日常操作(不是后台管理), handler 自己复核权限
    if (path == "/api/contacts" || path == "/api/users/search") return true;
    if (path == "/api/space/members") return true;
    // 停止群里某个 bot 的执行: 群成员都能按(群里 bot 是公共资源), 群范围由 handler 复核
    if (path == "/api/chat/bots/interrupt") return true;
    // 群文件: 成员在自己的群里看/传/改名/删。root 由 server 定死在群空间内(见 chatSpaceRoot),
    // 与管理台 /api/fs* 的"任意 root"不同, 所以可以放给普通成员。
    if (path == "/api/space/files" || path == "/api/space/files/upload" ||
        path == "/api/space/files/mkdir" || path == "/api/space/files/rename" ||
        path == "/api/space/files/delete")
        return true;
    if (path == "/api/events") return true;        // 群聊也用这条常连(任务帧只有 admin 页面消费)
    if (path == "/api/site/link") return true;     // 群聊里解析体验页链接
    // 页面数据 API: 不按登录判(页面 JS 没有 cookie), 由 handler 卡 loopback 来源 + token
    if (path.compare(0, 15, "/api/site/data/") == 0)
        return true;
    return false;
}

bool JZAgentHttpServer::httpAuthGuard(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const string &path = req.path();
    if (path.compare(0, 5, "/api/") != 0)
        return true;                     // 静态页/JS/CSS 放行(内容不含数据)

    // 页面数据 API: 页面在 CSP sandbox 的不透明源里, 发不出 cookie(Sec-Fetch-Site 也是
    // cross-site)。它的凭证是 URL 里的 per-app token(渲染 HTML 时由 ctx.api 下发), 由
    // handler 校验; 没有 cookie 可用 ⇒ 不存在 CSRF, 所以这条前缀整体放行。
    if (path.compare(0, 15, "/api/site/data/") == 0)
        return true;

    // ⓪ CSRF: 跨站请求直接拒。cookie 即凭据的模型下, 这是最重要的一道。
    if (isCrossSiteRequest(req))
    {
        jzWarning() << ("跨站请求已拒绝: " + path).c_str();
        Json::Value body(Json::objectValue);
        body["error"] = "跨站请求已拒绝(只接受本站页面的 /api 调用)";
        body["banned"] = false;
        respondJson(client, req, 403, body);
        return false;
    }

    // 登录/注册自己处理失败计数, 这里只做 CSRF
    if (path == "/api/auth/login" || path == "/api/auth/register")
        return true;

    // /api/events 由 openPageStream 自己复核会话: 失效时推一帧 session_revoked 再关流,
    // EventSource 才能收到事件并 close()。若在这里回 401, EventSource 读不到 body,
    // 只会不停重连 —— 表现就是"被踢了还在收消息"。CSRF 上面已经查过, 这里可以放行。
    if (path == "/api/events")
        return true;

    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        Json::Value body(Json::objectValue);
        body["error"] = "未登录或会话已失效, 请重新登录";
        body["needLogin"] = true;
        // 带过 token 但查不到 = 会话被删(顶号/改密/删号) -> revoked; 完全没带 = 没登录 -> none。
        // 前端据此决定弹「账号已在别处登录」遮罩, 还是直接去登录页。
        body["reason"] = tokenFromRequest(req).empty() ? "none" : "revoked";
        respondJson(client, req, 401, body);
        return false;
    }

    if (!isMemberApi(path) && !s.isAdmin())
    {
        Json::Value body(Json::objectValue);
        body["error"] = "需要管理员权限";
        body["forbidden"] = true;
        respondJson(client, req, 403, body);
        return false;
    }
    return true;
}

bool JZAgentHttpServer::adminGuard(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        Json::Value body(Json::objectValue);
        body["error"] = "未登录或会话已失效, 请重新登录";
        body["needLogin"] = true;
        body["reason"] = tokenFromRequest(req).empty() ? "none" : "revoked";
        respondJson(client, req, 401, body);
        return false;
    }
    if (!s.isAdmin())
    {
        Json::Value body(Json::objectValue);
        body["error"] = "需要管理员权限";
        body["forbidden"] = true;
        respondJson(client, req, 403, body);
        return false;
    }
    return true;
}

// 登录失败封禁: 只作用于登录接口。命中返回 true 并已回包。
bool JZAgentHttpServer::loginBanned(JZHttpServerClient *client, const JZHttpRequest &req,
                                   int &retryAfterSec)
{
    retryAfterSec = 0;
    const string ip = clientIpOf(req, client ? client->peerIp() : string(), m_config.http.trustProxy);
    const int64_t now = JZPlatform::getTickCountMs();
    JZMutexLocker lock(&m_authMutex);
    auto it = m_authFails.find(ip);
    if (it == m_authFails.end() || it->second.banUntil <= now)
        return false;
    retryAfterSec = (int)((it->second.banUntil - now + 999) / 1000);
    return true;
}

void JZAgentHttpServer::noteLoginFail(const string &ip)
{
    const int64_t now = JZPlatform::getTickCountMs();
    JZMutexLocker lock(&m_authMutex);
    AuthFailRecord &r = m_authFails[ip];
    const int64_t windowMs = 5 * 60 * 1000;
    if (r.windowStart == 0 || now - r.windowStart > windowMs)
    {
        r.windowStart = now;
        r.fails = 0;
    }
    r.fails++;
    if (r.fails >= m_config.http.authMaxFails && m_config.http.authBanSeconds > 0)
    {
        r.banUntil = now + (int64_t)m_config.http.authBanSeconds * 1000;
        r.fails = 0;
        r.windowStart = now;
        jzWarning().noquote().nospace() << "登录连续失败, 临时封禁 " << ip << " "
                                        << m_config.http.authBanSeconds << " 秒";
    }
}

void JZAgentHttpServer::noteLoginOk(const string &ip)
{
    JZMutexLocker lock(&m_authMutex);
    m_authFails.erase(ip);
}

// 定期丢过期记录: 否则被扫过的 IP 会一直留在 map 里(内网端口被公网扫是常态)
void JZAgentHttpServer::pruneAuthFails()
{
    const int64_t now = JZPlatform::getTickCountMs();
    const int64_t windowMs = 5 * 60 * 1000;

    JZMutexLocker lock(&m_authMutex);
    for (auto it = m_authFails.begin(); it != m_authFails.end();)
    {
        const AuthFailRecord &r = it->second;
        const bool banExpired = (r.banUntil == 0 || r.banUntil <= now);
        const bool windowExpired = (r.windowStart == 0 || now - r.windowStart > windowMs);
        if (banExpired && windowExpired)
            it = m_authFails.erase(it);
        else
            ++it;
    }
}

bool JZAgentHttpServer::startHttp(std::string &error)
{
    m_http = new JZHttpServer(this);
    // 统一计时: 框架 hook 覆盖所有路由(含鉴权拦截/404), 这里只聚合 /api/*。
    m_http->setRequestTimingHook([this](const std::string &uri, long long ms) {
        noteApiTiming(uri, ms);
    });

    // 页面级 server-side JS(体验页动态后端): 只有 site.enabled 时才建运行时;
    // 引擎是**按需**起的(见 JZSiteRuntime), 这里只准备空表 + 限额。
    if (m_config.site.enabled)
    {
        JZSiteLimits lim;
        lim.maxApps = m_config.site.maxApps > 0 ? m_config.site.maxApps : 8;
        lim.requestTimeoutMs = m_config.site.requestTimeoutMs > 0 ? m_config.site.requestTimeoutMs : 2000;
        lim.idleMs = (m_config.site.idleSeconds > 0 ? m_config.site.idleSeconds : 120) * 1000;
        m_siteRuntime = new JZSiteRuntime();
        m_siteRuntime->setLimits(lim);
        // 随包编译器: 固定 <exeDir>/ts_compiler/tsc(Windows tsc.exe / Linux tsc);
        // 页面目录里有 server.ts 且比产物新时, 首次访问会用它异步编译。
        string tsc = m_config.site.tscPath;
        if (tsc.empty())
        {
#ifdef _WIN32
            tsc = JZPlatform::applicationDirPath() + "/ts_compiler/tsc/tsc.exe";
#else
            tsc = JZPlatform::applicationDirPath() + "/ts_compiler/tsc/tsc";
#endif
        }
        m_siteRuntime->setTscPath(tsc);
        // 数据 API 就走本进程这个 http server(同端口), 不另起服务。
        // 引擎里的 fetch 是进程内落点, 这个 URL 只是"前缀/标识"; curl 调试走真实 HTTP,
        // 但 handler 只认 loopback 来源。
        m_siteRuntime->setApiBase("http://127.0.0.1:" + std::to_string(m_config.http.port) +
                                  "/api/site/data");
        jzInfo().noquote() << "[site] 页面 JS 后端已启用: 上限 " << lim.maxApps
                           << " 个应用, 单请求 " << lim.requestTimeoutMs << "ms, 空闲 "
                           << (lim.idleMs / 1000) << "s 释放";
    }
    else
    {
        jzInfo() << "[site] 页面 JS 后端已关闭(site.enabled=false): /site-app 不可用, /site/ 静态照旧";
    }

    // HTTPS: 证书在 init() 里已读进内存(读不到就不会走到这里)。
    //   只给 cert/key、不给 sslCa ⇒ 单向 TLS(仅加密, 不验客户端)。
    //   客户端证书(mTLS)已于 2026-11-14 移除, 应用层鉴权(登录/token)后续补。
    if (m_config.http.sslEnabled)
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
    if (m_config.http.trustProxy)
        jzWarning() << "http.trustProxy=true: 客户端 IP 取自 X-Forwarded-For, "
                       "请确认端口只对反向代理可达(否则按 IP 的失败封禁可被伪造绕过)";
    // 应用层鉴权: 只护 /api/*(静态页/JS 不护, 否则连登录页都打不开)。
    // TLS 只保证"路上没人看", 不保证"对面是谁", 所以这两层必须同时开。
    m_http->setAuthFilter([this](JZHttpServerClient *client, const JZHttpRequest &req)
    {
        return httpAuthGuard(client, req);
    });

    // 任务记录: 先载盘, 否则重启后历史全丢
    // 任务库归 cli 通信类所有, 由它打开并只载入摘要; 本类只经接口查询。
    // (cli 注册表 agents.json 在 startServerLink 里、开控制面之前已经载过)
    m_cliLink->loadTaskStore(dataDir());

    // SSE 订阅保活: 长任务没有事件时, 代理/浏览器可能把空闲连接掐掉
    m_streamTimer = new JZTimer(this);
    connect(&m_streamTimer->sigTimeout, this, [this]()
    {
        const string chunk = sseChunk(": keepalive\n\n");
        for (auto &kv : m_taskStreams)
            for (JZHttpServerClient *c : kv.second)
                c->write(chunk.data(), (int)chunk.size(), false);
        // 常连也要保活: 空转 15s 一个注释帧, 代理/浏览器不会把空闲连接掐掉
        for (const PageStream &ps : m_pageStreams)
            ps.client->write(chunk.data(), (int)chunk.size(), false);
        // agent 状态每 15s 兜一次快照(上线/下线本来有即时推送, 这里防丢帧)
        broadcastAgentEvent();
        broadcastProjectsEvent();   // 主机列表同样兜底推, 前端不再轮询
        // 顺便复核网页长连的会话(改密/删号/被顶号都会让 token 失效)
        kickStalePageStreams();
    });
    m_streamTimer->start(15000);

    // 管理 API(精确路由, 优先于兜底)
    m_http->addRoute("/api/status", new ApiStatusHandler(this));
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
    m_http->addRoute("/api/fs/create", new ApiFsCreateHandler(this));
    m_http->addRoute("/api/fs/rename", new ApiFsRenameHandler(this));
    m_http->addRoute("/api/fs/delete", new ApiFsDeleteHandler(this));
    m_http->addRoute("/api/fs/op", new ApiFsOpHandler(this));
    m_http->addRoute("/api/projects", new ApiProjectsHandler(this));
    m_http->addRoute("/api/agent/forget", new ApiAgentForgetHandler(this));
    m_http->addRoute("/api/agents", new ApiAgentsHandler(this));
    m_http->addRoute("/api/agents/logs", new ApiAgentLogsHandler(this));
    m_http->addRoute("/api/agents/start", new ApiAgentActionHandler(this, "start"));
    m_http->addRoute("/api/agents/stop", new ApiAgentActionHandler(this, "stop"));
    m_http->addRoute("/api/agents/restart", new ApiAgentActionHandler(this, "restart"));

    // ---- 账号 / 群聊 / 协作空间(2026-12-06) ----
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
    // 群聊 bot 打断: 右栏成员列表右键「停止执行」(mode=stop; mode=steer 语义打断先占位)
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
    // (server.ts 在首次访问时异步编译, 见 JZSiteRuntime)
    m_http->addRoute("/site-app/<path:path>", new SiteAppHandler(this));
    // 页面数据 API: 页面里的浏览器 JS 调它读写自己的数据(见 onApiSiteData)
    m_http->addRoute("/api/site/data/<path:path>", new ApiSiteDataHandler(this));
    // 群文件空间下载: /space/<channelId>/<space>/<name>(仅群成员/admin)
    m_http->addRoute("/space/<path:path>", new SpaceFileHandler(this));

    // 管理台页面资源: 全部来自 <exeDir>/server_web/
    //   CMake 从 binary/agent_cli/server/webui + web/ui 拷过来
    //   /app.css /app.js   页面自己的样式与脚本
    //   /ui/*              共享视觉层(tokens/base/components/jz-ui.js)
    // 目录缺失时 `/` 会回 500 并说明"缺 server_web/", 不会静默给出空白页。
    JZHttpStaticFiles *webFiles = new JZHttpStaticFiles(dashboardDir());
    // 管理台的页面每次构建都可能变: 让浏览器回源校验(ETag), 不要吃 1 小时缓存
    webFiles->setCacheMaxAge(0);
    m_http->addRoute("/app.css", webFiles);
    m_http->addRoute("/app.js", webFiles);
    // 单页化后不再有 boot.js: 鉴权门禁挪到 spa.js(先问 /api/auth/me 再决定渲染哪个视图)。
    m_http->addRoute("/mobile.css", webFiles);   // 手机页专属样式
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

    // 页面: 全部回同一个单页壳 app.html(2026-12-10 SPA 化)。
    //   · 具体走哪个视图由客户端路由(spa.js)按 pathname 决定, 服务端不再按 UA 分流;
    //   · 旧入口(/chat /agent /manage /login /register /mobile.html)照旧可用, 只是都落到壳;
    //   · 首页 / 与未知路径兜底也回壳(深链由前端解析, 鉴权仍只认 /api/* 的会话 token)。
    m_http->addRoute("/agent", new PageHandler(this, "app.html"));
    m_http->addRoute("/login", new PageHandler(this, "app.html"));
    m_http->addRoute("/register", new PageHandler(this, "app.html"));
    m_http->addRoute("/chat", new PageHandler(this, "app.html"));
    m_http->addRoute("/manage", new PageHandler(this, "app.html"));
    m_http->addRoute("/", new PageHandler(this, "app.html"));
    // 未知路径不回壳: 真 404(/api/* 回 JSON)。否则写错地址/静态资源丢失都变成静默 200。
    m_http->addRoute("/<path:path>", new NotFoundHandler(this));

    if (!m_http->listen(m_config.http.bind, m_config.http.port))
    {
        // HTTPS 下"端口没起来"和"浏览器握手失败"在外部看起来一样, 所以这里必须说清楚是监听失败,
        // 而不是让运维去怀疑证书。
        error = string("管理网页监听失败: ") + (m_config.http.sslEnabled ? "https://" : "http://")
                + m_config.http.bind + ":" + to_string(m_config.http.port)
                + " (端口被占用, 或 bind 地址不属于本机网卡)";
        jzWarning() << error.c_str();
        return false;
    }
    jzInfo() << "管理网页已启动: " << (m_config.http.sslEnabled ? "https://" : "http://")
             << m_config.http.bind << ":" << m_config.http.port
             << (m_config.http.sslEnabled ? "  (单向 TLS, 无客户端认证)" : "  (明文!)");
    return true;
}

// ---------------------------------------------------------------------------
// agent 管理
// ---------------------------------------------------------------------------

// inproc 模式: 从 args 里取配置文件(-c/--config), 相对路径按 dir(或 exeDir)展开。
// 为什么要自己解析: inproc 的 cli 没有独立进程的 cwd(它就跑在 server 进程里),
// 直接拿相对路径会按 server 的 cwd 找, 与 process 模式的语义不一致。
static string resolveAgentConfigPath(const JZCliServerAgentConfig &cfg)
{
    string path;
    for (size_t i = 0; i < cfg.args.size(); i++)
    {
        if ((cfg.args[i] == "-c" || cfg.args[i] == "--config") && i + 1 < cfg.args.size())
        {
            path = cfg.args[i + 1];
            break;
        }
    }
    if (path.empty())
        path = "cli.json";

    const bool isAbs = path[0] == '/' || path[0] == '\\' ||
                       (path.size() > 1 && path[1] == ':');
    if (isAbs)
        return path;
    const string base = cfg.dir.empty() ? JZPlatform::applicationDirPath() : cfg.dir;
    return base + "/" + path;
}

bool JZAgentHttpServer::spawnAgent(const string &name)
{
    auto it = m_agents.find(name);
    if (it == m_agents.end())
        return false;
    JZCliServerAgentInstance *inst = it->second;
    if (inst->state == JZCliAgent_Running || inst->state == JZCliAgent_Starting)
        return false;   // 已在跑

    // 配置文件: args 里的 -c <path>(与独立 exe 同一套); 缺省 = <dir 或 exeDir>/config.json
    const string cfgPath = resolveAgentConfigPath(inst->cfg);

    // 每次启动用新对象: JZThread 跑过一轮就 join 掉了, 复用容易踩状态残留
    if (inst->inproc)
    {
        inst->inproc->stop();
        delete inst->inproc;
        inst->inproc = nullptr;
    }
    inst->inproc = new JZInprocCli();

    inst->state = JZCliAgent_Starting;
    string err;
    // 进程内的 cli 由**本机配置** agents[] 声明 = 视为已注册: 注册表里没有就现补一条
    // (远端 cli 必须人工在管理台注册, 这条只管 server 自己拉起来的)。
    auto tokenFor = [this](const std::string &agentId) -> std::string
    {
        std::string token = cliTokenFor(agentId);
        if (!token.empty())
            return token;
        std::string regErr;
        token = registerCli(agentId, agentId, newCliToken(), regErr);
        if (token.empty())
            jzWarning() << "inproc cli 上线失败(注册表里没有可用 token):" << regErr.c_str();
        else
            jzInfo().noquote().nospace() << "inproc cli 自动注册: " << agentId
                                         << " (配置里 agents[] 声明的本机 cli)";
        return token;
    };
    if (!inst->inproc->startCli(cfgPath, inst->cfg.name,
                                "127.0.0.1", m_config.hub.port, m_config.hub.token, tokenFor,
                                inst->cfg.tools, err))
    {
        inst->state = JZCliAgent_Stopped;
        appendLog(inst, "[error] 启动失败: " + err);
        jzWarning() << "agent 启动失败:" << name.c_str() << err.c_str();
        return false;
    }

    // 线程起来 = Running(它自己会去连控制面, 连上后才会出现在 hub 的在线列表里)
    inst->state = JZCliAgent_Running;
    inst->startTime = JZDateTime::currentMSecsSinceEpoch();
    inst->stopTime = 0;
    jzInfo() << "agent 启动:" << name.c_str() << "  cfg=" << cfgPath.c_str();
    return true;
}

bool JZAgentHttpServer::stopAgent(const string &name)
{
    auto it = m_agents.find(name);
    if (it == m_agents.end())
        return false;
    JZCliServerAgentInstance *inst = it->second;
    if (inst->state != JZCliAgent_Running && inst->state != JZCliAgent_Starting)
        return false;

    // 退出 cli 的事件循环并 join: 内部会析构 JZAgentCli, 控制面连接随之断开
    if (inst->inproc)
        inst->inproc->stop();
    {
        JZMutexLocker lock(&inst->mutex);
        inst->state = JZCliAgent_Stopped;
        inst->stopTime = JZDateTime::currentMSecsSinceEpoch();
    }
    jzInfo() << "agent 停止:" << name;
    return true;
}

bool JZAgentHttpServer::restartAgent(const string &name)
{
    auto it = m_agents.find(name);
    if (it == m_agents.end())
        return false;
    JZCliServerAgentInstance *inst = it->second;
    if (inst->state == JZCliAgent_Running || inst->state == JZCliAgent_Starting)
    {
        if (inst->inproc)
            inst->inproc->stop();
    }
    {
        JZMutexLocker lock(&inst->mutex);
        inst->state = JZCliAgent_Stopped;
    }
    return spawnAgent(name);
}

// ---------------------------------------------------------------------------
// 日志收集(读线程调用): 拆行入环形缓冲
// ---------------------------------------------------------------------------
void JZAgentHttpServer::appendLog(JZCliServerAgentInstance *inst, const string &chunk)
{
    // 只用于启停阶段的少量记录(运行日志走 JZLog 的 Agent 模块 -> Agent.log)
    size_t pos = 0;
    while (pos <= chunk.size())
    {
        size_t nl = chunk.find('\n', pos);
        string line = (nl == string::npos) ? chunk.substr(pos) : chunk.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty())
        {
            JZMutexLocker lock(&inst->mutex);
            inst->logs.push_back(line);
            while (inst->logs.size() > inst->logMax)
                inst->logs.pop_front();
        }
        if (nl == string::npos)
            break;
        pos = nl + 1;
    }
}

// ---------------------------------------------------------------------------
// 路由实现
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onApiStatus(JZHttpServerClient *client, const JZHttpRequest &req)
{
    Json::Value j;
    j["http"]["bind"] = m_config.http.bind;
    j["http"]["port"] = m_config.http.port;
    j["hub"]["bind"] = m_config.hub.bind;
    j["hub"]["port"] = m_config.hub.port;
    j["hub"]["listening"] = m_cliLink->isListening();
    j["uptimeMs"] = (int)(JZDateTime::currentMSecsSinceEpoch() - m_startTime);
    Json::Value arr = Json::arrayValue;
    for (auto &kv : m_agents)
        arr.append(agentToJson(kv.second));
    j["agents"] = arr;
    // 控制面已上线的 cli(托管模式): 与"本机子进程"是两个来源, 分开列
    j["online"] = m_cliLink->onlineAgentsJson();
    // 曾经连过的全部(含离线): 列表页要能回答"这台以前在不在"
    j["known"] = knownAgentsJson();
    respondJson(client, req, 200, j);
}

void JZAgentHttpServer::onApiAgents(JZHttpServerClient *client, const JZHttpRequest &req)
{
    Json::Value j;
    Json::Value arr = Json::arrayValue;
    for (auto &kv : m_agents)
        arr.append(agentToJson(kv.second));
    j["agents"] = arr;
    j["online"] = m_cliLink->onlineAgentsJson();
    respondJson(client, req, 200, j);
}

void JZAgentHttpServer::onApiAgentLogs(JZHttpServerClient *client, const JZHttpRequest &req)
{
    string name = req.queryParam("name");
    auto it = m_agents.find(name);
    if (it == m_agents.end())
    {
        respondJson(client, req, 404, Json::Value("no such agent"));
        return;
    }
    int lines = atoi(req.queryParam("lines").c_str());
    if (lines <= 0) lines = 200;
    if (lines > 5000) lines = 5000;

    string out;
    {
        // 启停阶段的少量记录(启动失败原因等)
        JZMutexLocker lock(&it->second->mutex);
        auto &logs = it->second->logs;
        size_t start = logs.size() > (size_t)lines ? logs.size() - lines : 0;
        for (size_t i = start; i < logs.size(); ++i)
        {
            out += logs[i];
            out += "\n";
        }
    }

    // 运行日志: cli 跑在本进程里, 回合诊断走 JZLog 的 Agent 模块(Agent-<日期>.log)。
    // 子进程时代的 stdout 整流已经不在了, 这里直接给文件末尾。
    {
        const string logDir = jzLogDirOf(m_config.logFile,
                                         JZPlatform::applicationDirPath() + "/data/logs");
        const string today = JZDateTime::currentDateTime().toString("yyyyMMdd");
        string text;
        if (!readTextFile(logDir + "/Agent-" + today + ".log", text))
            readTextFile(logDir + "/Agent.log", text);

        if (!text.empty())
        {
            // 只取末尾 lines 行
            std::vector<size_t> starts;
            size_t p = 0;
            while (p < text.size() && starts.size() <= (size_t)lines)
            {
                starts.push_back(p);
                size_t nl = text.find('\n', p);
                if (nl == string::npos)
                    break;
                p = nl + 1;
            }
            size_t from = starts.size() > (size_t)lines ? starts[starts.size() - lines] : 0;
            out += text.substr(from);
            if (!out.empty() && out.back() != '\n')
                out += "\n";
        }
    }
    respondText(client, req, 200, out);   // text/plain 直接给前端展示
}

void JZAgentHttpServer::onApiAgentAction(JZHttpServerClient *client, const JZHttpRequest &req,
                                         const string &action)
{
    if (!requirePost(client, req))
        return;

    string name = req.queryParam("name");
    bool ok = false;
    string msg;
    if (name.empty())
        msg = "缺少 name";
    else if (action == "start")
    {
        ok = spawnAgent(name);
        msg = ok ? "已启动" : "启动失败/已在运行";
    }
    else if (action == "stop")
    {
        ok = stopAgent(name);
        msg = ok ? "已停止" : "未在运行";
    }
    else if (action == "restart")
    {
        ok = restartAgent(name);
        msg = ok ? "已重启" : "重启失败";
    }
    else
        msg = "未知动作: " + action;

    Json::Value j;
    j["ok"] = ok;
    j["msg"] = msg;
    respondJson(client, req, ok ? 200 : 400, j);
}

// 页面不再由服务端按角色/UA 分流: 所有入口都回单页壳(app.html), 由前端路由决定视图。
// 这里保留 servePage 的读盘/no-cache/Vary 语义; 鉴权仍只认 /api/* 的会话 token。

// ---------------------------------------------------------------------------
// 管理台网页: 从磁盘读, 不再内嵌 HTML/CSS/JS 字符串
//   web/(src) --CMake--> <exeDir>/server_web/ , 这里按 dashboardDir() 去读
//   好处: 改样式/脚本不用重编译; 现场能直接改文件排查(改坏了从包里重拷一份)。
// ---------------------------------------------------------------------------
string JZAgentHttpServer::dashboardDir() const
{
    return JZPlatform::applicationDirPath() + "/server_web";
}

// 数据目录: 配置里的 dataDir(相对路径按 exeDir 展开) 或 <exeDir>/data
string JZAgentHttpServer::dataDir() const
{
    if (m_config.dataDir.empty())
        return JZPlatform::applicationDirPath() + "/data";
    const string &d = m_config.dataDir;
    const bool isAbs = d[0] == '/' || d[0] == '\\' || (d.size() > 1 && d[1] == ':');
    return isAbs ? d : JZPlatform::applicationDirPath() + "/" + d;
}

// 体验页根目录: 配置里的 sitesDir 或 <dataDir>/sites
string JZAgentHttpServer::sitesDir() const
{
    if (m_config.sitesDir.empty())
        return dataDir() + "/sites";
    const string &d = m_config.sitesDir;
    const bool isAbs = d[0] == '/' || d[0] == '\\' || (d.size() > 1 && d[1] == ':');
    return isAbs ? d : dataDir() + "/" + d;
}

