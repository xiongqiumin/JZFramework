// JZTaskService 实现 —— 见 JZTaskService.h。
//
// 这里只有一个"业务核心"(submitTask)加它的配套: 号池借还、终态收尾、SSE 推流。
// 其余 onApi* 都是"取参数 -> 调 cliLink -> 回包"的薄壳。
#include "JZTaskService.h"

#include "JZAgentHttpServer.h"  // m_srv->chat()/fs(): 跨模块调用
#include "JZFsModule.h"

#include "JZAgentCliServer.h"     // 任务记录 / 在线表 / ctx 存档(cli 域)
#include "JZAgentHubPacket.h"     // JZHubPackTaskSubmit / TaskCancel / TaskInterrupt
#include "JZHttpUtil.h"
#include "JZHubJson.h"
#include "JZHttpServer.h"
#include "JZDateTime.h"
#include "JZTimer.h"
#include "JZPlatform.h"
#include "JZFileInfo.h"
#include "JZDebug.h"

#include <algorithm>
#include <cstdio>       // snprintf(SSE chunked 长度前缀)
#include <mutex>

using namespace std;

// ---- A2A v1.0 在管理台侧的落地辅助 ----
//   内部状态词(running/success/...)一个不改, 只在输出时映射成 TaskState;
//   events / artifacts / history 在内存里存的是"一行 JSON 字符串", 落盘时组装成数组。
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

// ⚠ 这份 isoTime 与 JZAgentCliServer.cpp 里那份**逐字相同**, 但本文件里
//   一处都没调用(死代码) —— 留着的唯一理由是"哪天 TaskService 要自己出时间戳
//   就不用再写一遍"。收口时没删它, 只是把实现换成走 JZDateTime 的 UTC 档。
static string isoTime(int64_t ms)
{
    if (ms <= 0)
        return string();
    return JZDateTime::fromMSecsSinceEpoch(ms, JZTimeZone::utc())
               .toString("yyyy-MM-ddTHH:mm:ss") + "Z";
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

// 网页专用的"瘦"Task 帧: /tasks 详情页把 SSE 当纯信号, 收到帧自己 GET /api/tasks/detail。
// 完整 Task 快照随 events 累积能到几 MB, 单帧会撑爆 3MB send buffer 被 net 层关连,
// 而 EventSource 自动重连后的首帧又是同一个大帧 —— 于是变成反复拉大包的重连风暴。
static Json::Value makeSlimTaskSignal(const string &taskId, const string &state, Json::Int64 eventSeq)
{
    Json::Value j(Json::objectValue);
    j["id"] = taskId;
    j["state"] = state;
    j["eventSeq"] = eventSeq;
    return j;
}

// ---------------------------------------------------------------------------
// 控制面发包预检/上下文裁剪(只动 application 层, JZNet 不碰)
// ---------------------------------------------------------------------------
static string stripJsonNewline(string s)
{
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
}

// HTTP / server 下发不携带任意执行命令(verify 脚本/命令/超时)。benchmark 走本地直接 API, 不受影响。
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
        js.readMemberDefault("contextId", submit.body.contextId, string());
        js.readMemberDefault("contextIncremental", submit.body.contextIncremental, false);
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
            ls.readMemberDefault("body", lm.body, string());
            submit.body.llm = JZOptional<jz_hub::LlmModel>::Some(lm);
        }
        // 任务附件(随任务下发, cli 在启动 agent 前同步落盘)
        if (body.isMember("uploads") && body["uploads"].isArray())
        {
            JZJsonStream us(&body["uploads"]);
            us >> submit.body.uploads;
        }
    }
    return hubPackSendable(&submit);
}

// 上下文压缩只影响"发给模型的这一段": ctx 文件保留完整历史(聊天记录要用),
// 真正交给 cli 之前从**最后一条 summary** 开始截(摘要在内, 它前面的是被压掉的旧消息)。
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
// JZTaskService
// ===========================================================================
JZTaskService::JZTaskService(JZServerContext *ctx, JZAgentHttpServer *srv, JZObject *parent)
    : JZServerModule(ctx, srv, parent)
{
}

JZTaskService::~JZTaskService()
{
    delete m_streamTimer;
    m_streamTimer = nullptr;
}

// ---------------------------------------------------------------------------
// 号池接线: 借号(下发端点) / 结算(回填成本与成败) / 退租(没发出去)
// ---------------------------------------------------------------------------
bool JZTaskService::injectTaskLlm(const std::string &taskId, Json::Value &cliBody,
                                  string &error)
{
    if (m_ctx->pool.empty())
        return true;   // 没配号池: 沿用 llm 清单(老路径)

    // 模型名: 任务指定 > bot 固定模型 > 号池默认(bot 只要声明模型名, 端点在这里选)
    std::string model = cliBody.get("modelName", "").asString();
    if (model.empty() && cliBody.isMember("botConfig") && cliBody["botConfig"].isObject())
        model = cliBody["botConfig"].get("model", "").asString();
    if (model.empty())
        model = m_ctx->pool.defaultModel();
    if (model.empty())
    {
        error = "号池里没有可用模型(给 pool.accounts[].models 配一条)";
        return false;
    }

    // 粘性键 = 会话(contextId): 多轮对话落在同一个号上才吃得到 prompt cache。
    std::string sessionKey;
    if (JZAgentCliServer::TaskRecord *rec = m_ctx->cliLink->findTask(taskId))
        sessionKey = rec->contextId;
    if (sessionKey.empty())
        sessionKey = taskId;

    const std::string botId = cliBody.get("bot", "").asString();
    std::string borrowError;
    const JZAccountLease lease = m_ctx->pool.borrow(botId, sessionKey, model,
                                                    m_ctx->config.poolMaxInflight, borrowError);
    if (!lease.valid)
    {
        error = borrowError;
        return false;
    }
    if (lease.modelInfo.contextWindow <= 0)
    {
        m_ctx->pool.release(lease.accountName);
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
    llm["body"] = lease.modelInfo.body;
    cliBody["llm"] = llm;
    cliBody["modelName"] = model;          // 让 cli 的 selectedModel 与借到的号一致
    m_taskAccount[taskId] = lease.accountName;
    if (JZAgentCliServer::TaskRecord *rec = m_ctx->cliLink->findTask(taskId))
        rec->accountName = lease.accountName;   // 任务记录里能看到"这条跑在哪个号"
    return true;
}

void JZTaskService::settleTaskAccount(const std::string &taskId)
{
    auto it = m_taskAccount.find(taskId);
    if (it == m_taskAccount.end())
        return;   // 这条任务没借号(号池没启用 / 早期就拒了)
    const std::string accName = it->second;
    m_taskAccount.erase(it);

    JZAgentCliServer::TaskRecord *rec = m_ctx->cliLink->findTask(taskId);
    // 取消 / 被拒 / 结果未知: 任务根本没拿模型跑起来(用户点了停、参数不对、cli 早期拒绝),
    // 都不是号的错 —— 只退租, 不冷却。只有真的跑过并失败才计入号的健康度。
    const std::string state = rec ? rec->state : std::string();
    if (state == "TASK_STATE_CANCELED" || state == "TASK_STATE_REJECTED" ||
        state == "TASK_STATE_UNSPECIFIED")
    {
        m_ctx->pool.release(accName);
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
    const JZResult<bool> r = m_ctx->pool.settle(accName, usage);
    if (r.isError())
        jzWarning() << "号池结算失败:" << r.errorMessage().c_str() << " task=" << taskId.c_str();
}

void JZTaskService::releaseTaskAccount(const std::string &taskId)
{
    auto it = m_taskAccount.find(taskId);
    if (it == m_taskAccount.end())
        return;
    m_ctx->pool.release(it->second);
    m_taskAccount.erase(it);
}

// ---------------------------------------------------------------------------
// 任务下发核心(HTTP 与 server 内置 agent 的工具共用)
// ---------------------------------------------------------------------------
int JZTaskService::submitTask(const Json::Value &body, JZHttpServerClient *waiter,
                              Json::Value &ack, string &error, const string &origin,
                              const string &parentTaskId, const string &acceptEncoding)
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
    Json::Value media = body["media"];
    if (!media.isArray())
        media = Json::Value(Json::arrayValue);
    // 每条附件必须指向**公共空间里确实存在的文件**: 前端把文件传到
    // <dataDir>/spaces/public/<path>, 这里用 chatSpaceAbs 校验(与群聊附件同一套口径:
    // 不解析 `..`、只收相对路径、规范化后必须仍在 root 内)。
    {
        Json::Value clean(Json::arrayValue);
        for (Json::ArrayIndex i = 0; i < media.size(); ++i)
        {
            if (!media[i].isObject())
                continue;
            const string rel = media[i].get("path", "").asString();
            const string abs = m_srv->fs()->chatSpaceAbs(kChatPublicSpaceId, rel);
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
    if (agentId.empty() && m_ctx->cliLink->onlineCount() == 1)
        agentId = m_ctx->cliLink->onlineByConn().begin()->second.agentId;   // 只有一台就默认它
    if (agentId.empty())
    {
        error = "缺少 agentId(当前在线 " + to_string(m_ctx->cliLink->onlineCount()) + " 台)";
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
            const int64_t sz = a.get("size", (Json::Int64)0).asInt64();
            if (sz > 0)
                snprintf(sizeBuf, sizeof(sizeBuf), ", %.1f MB", (double)sz / (1024.0 * 1024.0));
            mediaBlock += "\n  " + to_string((int)i + 1) + ". " + label + ": " +
                          a.get("path", "").asString() +
                          " (" + a.get("mime", "").asString() + durBuf + sizeBuf + ")";
        }
        mediaBlock += "\n需要内容时请自己用工具获取(公共空间: file_sync pull 下来再分析),"
                      " 不要凭空猜测里面有什么。";
        prompt += mediaBlock;
    }
    cliBody["prompt"] = prompt;
    // ⚠ 以前这里只搬了 prompt/verify_cmd 等字段, images 被**静默丢掉** —— 网页传了图、cli 也支持,
    //   但中间这一层没转, 模型只看到文字(2026-11-12 实测: 模型跑去 workspace 里找文件猜内容)。
    if (!images.isNull())
        cliBody["images"] = images;
    // 控制台对话附件([{name, data}]): 随任务下发, 由 server 分配 taskId 后
    // cli 在启动 agent 前同步落到 <工作区>/.jzagent/upload/<taskId>/。
    if (body.isMember("uploads") && body["uploads"].isArray())
    {
        const Json::Value &uploads = body["uploads"];
        for (Json::ArrayIndex i = 0; i < uploads.size(); ++i)
        {
            const string b64 = uploads[i].get("data", "").asString();
            if (b64.size() > 10 * 1024 * 1024 ||
                JZByteArray::fromBase64(JZByteArray(b64.data(), (int)b64.size())).size()
                    > 7 * 1024 * 1024)
            {
                error = "附件 " + uploads[i].get("name", "").asString() + " 超过 7MB，不能上传";
                ack["error"] = error;
                return 413;
            }
        }
        cliBody["uploads"] = uploads;
    }
    // 不向 cli 下发 verify_cmd / verify_script / verify_timeout / max_verify_rounds:
    // HTTP 与 server 通信不携带任意执行命令; 本地直接 API(benchmark)仍保留验证能力。
    if (!wantModel.empty())
        cliBody["modelName"] = wantModel;
    cliBody["use_memory"] = false;
    if (body.isMember("maxRetries"))      cliBody["max_retries"] = body["maxRetries"];
    if (body.isMember("maxRounds"))       cliBody["max_rounds"] = body["maxRounds"];
    // LLM 验证(Goal 模式): 网页可指定 verifyMode=llm / verifyPrompt / maxVerifyRounds。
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
    const string wantBot = body.get("bot", "").asString();
    if (!wantBot.empty())
    {
        cliBody["bot"] = wantBot;
        if (body.isMember("botConfig") && body["botConfig"].isObject())
            cliBody["botConfig"] = body["botConfig"];
        // bot 任务的工作目录**只**由 botConfig.dir 决定(相对 cli rootDir), 请求里带来的
        // rootDir 一律丢掉: 它可能是前端记着的旧目录, 早被删了就会让整条任务"工作目录不存在"。
        cliBody.removeMember("rootDir");
    }

    // 群聊位置: 把 channelId 原样透传给 cli —— 工具按它把产物落到对应群的空间。
    if (body.isMember("channelId") && body["channelId"].isString())
        cliBody["channelId"] = body["channelId"];
    // 群背景(群名/简介/文件空间约定): 进 cli 的 system prompt —— 不占对话历史, 每轮都在。
    if (body.isMember("groupContext") && body["groupContext"].isString())
        cliBody["groupContext"] = body["groupContext"];

    // 「接着说」: 请求里带 taskId 就复用那条任务 —— 同一个任务号接着写, 前端聊天区天然连续。
    JZAgentCliServer::TaskRecord *contRec = nullptr;
    const string contId = body.get("taskId", "").asString();
    if (!contId.empty())
    {
        contRec = m_ctx->cliLink->findTask(contId);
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
            m_ctx->taskWaiters.find(contId) != m_ctx->taskWaiters.end())
        {
            error = "任务 " + contId + " 还在执行, 不能接着说";
            ack["error"] = error;
            return 409;
        }
        // 续聊上下文以 ctx 文件为准: 没有就没法真正接着聊, 不要静默当新会话跑。
        const TaskContext savedCtx = m_ctx->cliLink->loadContextFile(contRec->contextId);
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

    if (waiter)
    {
        // 提交方提前断开: 只丢回包通道, 任务照跑(cli 侧行为与 HTTP /task 一致)
        connect(static_cast<JZSignal<JZObject*>*>(&waiter->sigDestroyed), this, [this](JZObject *obj)
        {
            for (auto &kv : m_ctx->taskWaiters)
                if (kv.second.client == static_cast<JZHttpServerClient *>(obj))
                    kv.second.client = nullptr;
        });
    }

    // ---- 远端 cli: 走控制面 ----
    const uint64_t conn = m_ctx->cliLink->connOf(agentId);
    if (conn == 0)
    {
        error = "没有在线的 agent: " + agentId;
        ack["error"] = error;
        Json::Value ids(Json::arrayValue);
        for (const auto &kv : m_ctx->cliLink->connByAgent())
            ids.append(kv.first);
        ack["online"] = ids;
        return 404;
    }

    JZCliServerOnlineAgent *agent = m_ctx->cliLink->agentOf(conn);
    // 注意: 这里**不再**因为 agent.busy 就 409 —— cli 侧有任务队列(task.queues),
    // 忙时它会自己排队, server 拦下来反而把"多队列"能力废掉了。

    // 先落记录: 后面任何一条退出路径都能查到它(接着说 = 往原记录里追加一轮)
    if (contRec)
    {
        // 群聊来源任务: 像群里 @bot 一样给这轮补上"群聊背景 + 说话人身份"
        const string ctxPrompt = m_srv->chat()->chatContextualPrompt(contRec->taskId, body);
        if (!ctxPrompt.empty())
        {
            Json::Value body2(body);
            if (body2["message"]["parts"].isArray() && body2["message"]["parts"].size())
                body2["message"]["parts"][0]["text"] = ctxPrompt;
            // 群聊上下文提示词把 cliBody["prompt"] 整段换掉了 —— 媒体说明得拼回去
            cliBody["prompt"] = ctxPrompt + mediaBlock;
            m_ctx->cliLink->recordContinue(taskId, body2);
        }
        else
            m_ctx->cliLink->recordContinue(taskId, body);
    }
    else
        m_ctx->cliLink->recordCreate(taskId, agentId, body, origin, parentTaskId);

    // 群聊来源任务链的"接着说"(控制台 / 接口直连): 请求体里没有 bot / botConfig /
    // channelId / groupContext —— 前端并不知道这些。但它们全都进 cli 的 system prompt,
    // 少一项这一轮的提示词就与上一轮不同, cli 重算上下文指纹必然对不上, 直接被判"校验失败"。
    // 所以按任务记录把这几项补齐, 保证同一条链每一轮的 system prompt 字节一致。
    if (contRec && contRec->origin == "chat" && contRec->billing.isObject())
    {
        const string chId = contRec->billing.get("channelId", "").asString();
        const string bKey = contRec->billing.get("botKey", "").asString();
        if (!chId.empty() && !bKey.empty())
        {
            Json::Value bot;
            string botAgentId, botId;
            if (m_srv->chat()->findBot(bKey, bot, botAgentId, botId))
            {
                if (!cliBody.isMember("bot"))
                    cliBody["bot"] = bKey;
                if (!cliBody.isMember("botConfig"))
                    cliBody["botConfig"] = bot;      // 与 chatDispatchMentions 同一份 bots 行
            }
            if (!cliBody.isMember("channelId"))
                cliBody["channelId"] = chId;
            if (!cliBody.isMember("groupContext"))
                cliBody["groupContext"] = m_srv->chat()->chatGroupPreamble(chId, bKey);
            // 工作目录: 群聊链的产物目录 = botConfig.dir。控制台续聊会把页面上"工作目录"框里的
            // 值带过来 —— 那可能是别的任务留下的、早就不存在的路径, cli 会整条拒跑。丢掉。
            cliBody.removeMember("rootDir");
        }
    }

    // 续会话: 增量优先 —— 有 contextId 且有指纹时先只下发指纹, cli 查本地缓存,
    // 命中就省掉 server 读全量 bin + 序列化 + 大包下发; 未命中/校验不过由 cli 回
    // contextMiss, server 再全量推一次(onHubContextMiss)。
    // 读出来先过单包预算: 超限就在应用层裁历史, 不让 formatPacket 撞 FATAL。
    JZAgentCliServer::TaskRecord *recCtx = m_ctx->cliLink->findTask(taskId);
    const string ctxId = recCtx ? recCtx->contextId : string();
    const string expectedHash = ctxId.empty() ? string() : m_ctx->cliLink->loadContextHash(ctxId);
    const bool incremental = !ctxId.empty() && !expectedHash.empty();
    cliBody["contextId"] = ctxId;
    cliBody["contextHash"] = expectedHash;
    cliBody["contextIncremental"] = incremental;
    Json::Value submitCtx;
    if (recCtx && !incremental)
        submitCtx = taskContextToJson(m_ctx->cliLink->loadContextFile(ctxId));
    // 压缩只影响"发给模型的这一段": 取上下文时从最后一条 summary 开始截。
    trimHistoryToLastSummary(submitCtx);
    // 号池借号: 把这次任务要用的端点/token/能力塞进 cliBody["llm"]。
    if (!injectTaskLlm(taskId, cliBody, error))
    {
        error = "任务 " + taskId + ": " + error;
        ack["error"] = error;
        ack["taskId"] = taskId;
        m_ctx->cliLink->recordFail(taskId, kStateFailed, error);
        return 503;
    }

    JZHubPackTaskSubmit submit;
    if (!fitTaskSubmitContext(submitCtx, cliBody, taskId, submit, error))
    {
        error = "任务 " + taskId + ": " + error;
        ack["error"] = error;
        ack["taskId"] = taskId;
        m_ctx->cliLink->recordFail(taskId, kStateFailed, error);
        releaseTaskAccount(taskId);   // 没发出去: 只退还租约, 不动号的状态
        return 413;
    }
    if (submitCtx.isObject())
        jzInfo() << "续会话: " << taskId << " 带上 " << submitCtx["history"].size() << " 条历史";

    if (waiter)
    {
        JZTaskWaiter pending;
        pending.taskId = taskId;
        pending.agentId = agentId;
        pending.client = waiter;
        pending.acceptEncoding = acceptEncoding;
        m_ctx->taskWaiters[taskId] = pending;
    }

    // 评审子任务(origin=verify)**不派发**: 它的执行体是 cli 进程内的 goal agent
    // (JZAgentCliTask::m_verifyAgent), server 这边只负责"给个 taskId + 落记录 + 回 ack"。
    // 派下去会让 cli 把它当成一条普通任务(建任务对象 + setTaskId), 于是 m_taskId 变成子任务 id,
    // 下一轮 requestVerifyTask 就把上一条子任务当父任务传上来 —— ctx 永远复用不上。
    // 在线表的 busy/taskId 同理不能改(那台 cli 正在跑的是主任务, 不是这条子任务)。
    if (origin == "verify")
    {
        ack = m_ctx->cliLink->taskJson(*m_ctx->cliLink->findTask(taskId));
        return 202;
    }

    agent->busy = true;
    agent->taskId = taskId;
    agent->round = 0;

    // 增量提交暂存 cliBody(含借号结果): cli 回 contextMiss 时补齐全量 context 重发,
    // 不重复借号/落记录。全量提交不需要暂存。
    if (incremental)
        m_pendingIncremental[taskId] = cliBody;

    m_ctx->cliLink->sendPack(conn, &submit);
    jzInfo().noquote().nospace() << "任务下发" << (incremental ? "(增量)" : "") << ": "
                                 << taskId << " -> " << agentId;

    ack = m_ctx->cliLink->taskJson(*m_ctx->cliLink->findTask(taskId));   // SendMessage 的回包就是一个 Task
    return waiter ? 200 : 202;
}

int JZTaskService::submitTaskForTool(const Json::Value &body, Json::Value &ack, string &error)
{
    // server_* 工具派出去的活: 记成 agent 来源, 不等回包。
    return submitTask(body, nullptr, ack, error, kOriginAgent);
}

// ---------------------------------------------------------------------------
// 子任务(唯一入口): 把一条任务交给**另一条任务链**去做, 结果异步回收。
//
// 两种子任务走同一条路(差别只在 spec 的几个字段):
//   · 评审子任务(Goal/LLM 验证): origin="verify", reusable=true, verifyMode="llm"
//       —— cli 的 goal agent 用它自己的上下文评测, 结论回喂主任务;
//   · bot 互派(call_bot):       origin="chat",  wakeup=true, botKey=目标 bot
//       —— 子任务终态后把回复回喂父 bot, 由它再走一轮。
// 共同点: 独立工作区(project) + 独立上下文(contextId) + 独立任务记录 + 终态回收。
// 这里只负责"组 body + 下发"; 群聊留痕 / typing / 健康状态这些**群专属**的收尾
// 仍留在 JZChatModule(见 onCliBotCallReq), 它们不属于任务链路本身。
// ---------------------------------------------------------------------------
int JZTaskService::submitChild(const JZChildSpec &spec, const Json::Value &extraBody,
                               Json::Value &ack, string &error)
{
    if (spec.parentTaskId.empty())
    {
        error = "缺少父任务";
        return 400;
    }
    JZAgentCliServer::TaskRecord *parent = m_ctx->cliLink->findTask(spec.parentTaskId);
    if (!parent)
    {
        error = "父任务不存在或已过期";
        return 404;
    }

    // 目标 cli: 没指定就跟着父任务(跨 cli 本来就支持 —— agentId 不同而已)
    string agentId = spec.agentId.empty() ? parent->agentId : spec.agentId;
    if (agentId.empty())
    {
        error = "缺少 agentId(父任务也没登记)";
        return 400;
    }
    const uint64_t conn = m_ctx->cliLink->connOf(agentId);
    if (conn == 0)
    {
        error = "没有在线的 agent: " + agentId;
        ack["online"] = Json::Value(Json::arrayValue);
        return 404;
    }

    // "接着说": 调用方复用某条已有记录(群聊链: 同一个 bot 的 taskId 链接着说)时给
    // contTaskId —— submitTask 会走 recordContinue 分支, 它自己校验状态/上下文。
    const string contTaskId = spec.contTaskId;

    // 组 submitTask 的 body(A2A 形状), 然后走同一个 submitTask。
    Json::Value body(Json::objectValue);
    body["agentId"] = agentId;
    body["message"] = Json::Value(Json::objectValue);
    body["message"]["parts"] = Json::Value(Json::arrayValue);
    {
        Json::Value part(Json::objectValue);
        part["text"] = spec.prompt;
        body["message"]["parts"].append(part);
    }
    // 上下文: 子任务有**自己**的上下文(不污染父任务的会话)。
    //   · verify: 同一个父任务的评审子任务**复用同一个 ctx** —— goal agent 是跨轮保留的
    //     (它的历史一轮一轮往上长), 每轮新建 ctx 会让上一轮的评测依据丢掉。
    //     首次为空时先按 ctx-<子任务id> 占位, 真 id 在 submitTask 之后回填到父任务上
    //     (见下面 verifyContextId 那段), 之后每轮都显式带它。
    //   · 派活(call_bot): 上下文由调用方给(群聊链的 chatContextIdFor)。
    //   · 都没给: 留空, submitTask 按 ctx-<taskId> 兜底(一条记录一个上下文)。
    if (!spec.contextId.empty())
        body["contextId"] = spec.contextId;
    else if (spec.origin == "verify" && !parent->verifyContextId.empty())
        body["contextId"] = parent->verifyContextId;
    body["submitter"] = spec.submitter.empty() ? parent->submitterId : spec.submitter;
    // 工作区: 子任务有**自己**的目录(spec.rootDir / bot.dir); 没给就用父任务那份。
    body["project"] = spec.rootDir.empty() ? parent->project : spec.rootDir;
    if (!spec.botKey.empty())
        body["botKey"] = spec.botKey;
    if (!spec.verifyMode.empty())
        body["verifyMode"] = spec.verifyMode;
    if (spec.lastMsgSeq > 0)
        body["lastMsgSeq"] = (Json::Int64)spec.lastMsgSeq;
    // 复用一条已有记录(群聊链: 同一个 bot 的 taskId 链接着说): 交给 submitTask 的
    // "接着说"分支, 它自己校验状态/上下文。
    if (!contTaskId.empty())
        body["taskId"] = contTaskId;
    // 群聊来源的子任务要带群位置/背景(channelId / groupContext)与 bot 定义(bot / botConfig):
    // 这些由 chat 域塞进 extraBody —— 子任务链路本身不该认识"群"这个概念。
    if (extraBody.isObject())
    {
        const Json::Value::Members keys = extraBody.getMemberNames();
        for (size_t i = 0; i < keys.size(); ++i)
            body[keys[i]] = extraBody[keys[i]];
    }

    // ---- 下发 ----
    // 新建时 submitTask 自己分配 taskId(见它里面 m_taskSeq/m_childSeq 那段);
    // 接着说(contTaskId 非空)时它走 recordContinue 分支。两种都由它负责。
    const int code = submitTask(body, nullptr, ack, error,
                                spec.origin.empty() ? string(kOriginAgent) : spec.origin,
                                spec.parentTaskId);
    if (code < 400 && spec.origin == "verify")
    {
        // 评审子任务: 主任务记下它, 前端「验证中」据此跳转到 goal 的独立上下文。
        // taskId 由 ack 带回(submitTask 分配的那个); 直接进执行态(不经过 cli 派发)。
        const string childTaskId = ack.get("id", "").asString();
        // ⚠ 重新查一次父任务: submitTask 里 recordCreate 是 `m_tasks[id] = r` 整条赋值,
        //   拿着旧指针写进去的字段可能已经被冲掉 —— 写之前重查一次更稳。
        JZAgentCliServer::TaskRecord *p = m_ctx->cliLink->findTask(spec.parentTaskId);
        if (JZAgentCliServer::TaskRecord *rec = m_ctx->cliLink->findTask(childTaskId))
        {
            rec->state = kStateWorking;   // 不经过 cli 派发, 直接进执行态
            m_ctx->cliLink->saveTaskRecord(*rec);
            // 首次评审: 把这条子任务的 ctx 记在父任务上, 之后每轮都用它 ——
            // goal agent 跨轮保留历史, 换 ctx 就等于把上一轮的评测依据丢了。
            if (p && p->verifyContextId.empty() && !rec->contextId.empty())
            {
                p->verifyContextId = rec->contextId;
                m_ctx->cliLink->saveTaskRecord(*p);
            }
        }
        if (p)
        {
            p->verifyTaskId = childTaskId;
            m_ctx->cliLink->saveTaskRecord(*p);
        }
    }
    return code;
}

// ---------------------------------------------------------------------------
// 子任务终态回收(统一表): 把子任务的结果回喂父任务。
//
// 现在只有 bot 互派(origin=chat)会回喂 —— 评审子任务(origin=verify)的结论走
// 另一条路(goal agent 的 evaluate 回调), 这里只处理"派出去的活"。
// 幂等: 同一个子任务只回喂一次(它可能先后收到 end/fail 两条终态);
// 父 bot 还在收尾(秒级子任务常见)时进重试队列, 5s 巡检再试(见 retryChildWakes)。
// 原先这段在 JZChatModule::chatWakeParent —— 搬过来是因为"回收"属于任务链路,
// 不该只认群聊; 群专属的收尾(ChatRun / typing)在这里照样做, 走 m_srv->chat()。
// ---------------------------------------------------------------------------
void JZTaskService::wakeParentOf(const string &childTaskId)
{
    if (childTaskId.empty())
        return;
    if (m_childWoken.count(childTaskId))
    {
        m_childWakes.erase(childTaskId);
        return;
    }
    JZAgentCliServer::TaskRecord *child = m_ctx->cliLink->findTask(childTaskId);
    if (!child || child->parentTaskId.empty())
        return;   // 不是子任务
    if (isWorkingState(child->state))
    {
        m_childWakes.erase(childTaskId);
        return;   // 还没跑完
    }

    JZAgentCliServer::TaskRecord *parent = m_ctx->cliLink->findTask(child->parentTaskId);
    if (!parent || !parent->billing.isObject())
    {
        m_childWoken.insert(childTaskId);
        m_childWakes.erase(childTaskId);
        return;
    }
    if (parent->state != kStateCompleted)
    {
        // 父任务被取消/失败/超时: 没有"接着干"的人了, 回执丢掉(任务记录里仍能追溯到)。
        m_childWoken.insert(childTaskId);
        m_childWakes.erase(childTaskId);
        jzInfo().noquote() << "子任务回执丢弃(父任务未正常完成):" << childTaskId;
        return;
    }
    const string channelId = parent->billing.get("channelId", "").asString();
    const string parentBotKey = parent->billing.get("botKey", "").asString();
    const string spaceId = m_srv->chat()->chatSpaceOfChannel(channelId);
    if (channelId.empty() || parentBotKey.empty() || spaceId.empty())
    {
        m_childWoken.insert(childTaskId);
        m_childWakes.erase(childTaskId);
        return;
    }
    Json::Value bot;
    string aid, bid;
    if (!m_srv->chat()->findBot(parentBotKey, bot, aid, bid))
    {
        m_childWoken.insert(childTaskId);
        m_childWakes.erase(childTaskId);
        return;
    }

    const bool ok = (child->state == kStateCompleted);
    string text = m_srv->chat()->chatTaskReplyText(childTaskId);
    if (text.empty())
        text = ok ? "(它没有给出文字回复)"
                  : ("失败: " + (child->error.empty() ? string("未知原因") : child->error));
    if (text.size() > 8000)
        text = text.substr(0, 8000) + "\n…(已截断)";
    string childBotName = child->billing.isObject()
                              ? child->billing.get("botKey", "").asString()
                              : string();
    {
        Json::Value cbot;
        string caid, cbid;
        if (m_srv->chat()->findBot(childBotName, cbot, caid, cbid))
            childBotName = cbot.get("name", childBotName).asString();
    }

    string prompt;
    prompt += "你交给「" + childBotName + "」的事已经结束（子任务 " + childTaskId + "，";
    prompt += ok ? "成功）。\n" : "失败）。\n";
    prompt += ok ? "它的回复是:\n" : "它的错误信息是:\n";
    prompt += text + "\n";
    prompt += "这是子任务的回执（不是用户在说话）。请据此继续：需要就在群里给用户一个交代，"
              "不要在群里整段复述它的回复，摘要即可；已经完成就正常收尾。";

    JZChildSpec spec;
    spec.parentTaskId = child->parentTaskId;
    spec.agentId = aid;
    spec.origin = "chat";
    spec.prompt = prompt;
    spec.submitter = parent->submitterId;
    spec.contextId = parent->contextId;
    spec.rootDir = m_srv->chat()->botWorkspaceOf(aid, bot.get("dir", "").asString());
    spec.botKey = parentBotKey;
    spec.contTaskId = child->parentTaskId;   // 回喂 = 父任务那一轮(接着说)
    Json::Value extra(Json::objectValue);
    extra["channelId"] = channelId;
    extra["groupContext"] = m_srv->chat()->chatGroupPreamble(channelId, bid);
    extra["origin"] = "chat";
    extra["wakeup"] = true;

    Json::Value childAck;
    string error;
    const int code = submitChild(spec, extra, childAck, error);
    if (code >= 400)
    {
        // 父 bot 可能还在收尾(子任务秒级完成): 5s 巡检重试, 最多约 1 分钟
        ChildWakeup &w = m_childWakes[childTaskId];
        if (++w.tries <= 20)
        {
            w.nextMs = (int64_t)JZDateTime::currentMSecsSinceEpoch() + 3000;
            return;
        }
        m_childWakes.erase(childTaskId);
        m_childWoken.insert(childTaskId);
        jzWarning().noquote() << "子任务回执送不回父 bot:" << childTaskId
                              << " " << error.c_str();
        return;
    }
    m_childWakes.erase(childTaskId);
    m_childWoken.insert(childTaskId);

    // 父 bot 这一轮回复同样要回显到群聊: 和派活时一样开一个 ChatRun
    m_srv->chat()->chatOpenRun(child->parentTaskId, channelId, spaceId, parentBotKey,
                               aid, bot.get("name", parentBotKey).asString());

    m_srv->chat()->chatTyping(spaceId, channelId, parentBotKey,
                              bot.get("name", parentBotKey).asString(), true);
    m_srv->chat()->chatPushBotStates(spaceId);
    jzInfo().noquote().nospace() << "子任务回执 -> 父 bot: " << childTaskId << " -> "
                                 << child->parentTaskId;
}

void JZTaskService::retryChildWakes()
{
    if (m_childWakes.empty())
        return;
    const int64_t now = (int64_t)JZDateTime::currentMSecsSinceEpoch();
    vector<string> due;
    for (auto &kv : m_childWakes)
        if (kv.second.nextMs <= now)
            due.push_back(kv.first);
    for (size_t i = 0; i < due.size(); ++i)
        wakeParentOf(due[i]);   // 内部再判状态/重建 body, 失败自己续期
}

void JZTaskService::onHubContextMiss(const std::string &taskId)
{
    // cli 增量上下文未命中(本地缓存缺失/指纹不符): 用暂存的 cliBody 补齐全量 context 重发一次。
    // 不重复借号、不重复落记录、不动 taskWaiters —— 这些在首次增量提交时已就绪。
    auto it = m_pendingIncremental.find(taskId);
    if (it == m_pendingIncremental.end())
        return;   // 没有暂存(非增量提交 / 已重发过 / 任务已结束)
    Json::Value cliBody = it->second;
    m_pendingIncremental.erase(it);

    JZAgentCliServer::TaskRecord *rec = m_ctx->cliLink->findTask(taskId);
    if (!rec)
        return;
    const uint64_t conn = m_ctx->cliLink->connOf(rec->agentId);
    if (!conn)
        return;   // agent 已掉线: 任务会由掉线收尾判死

    Json::Value submitCtx = taskContextToJson(m_ctx->cliLink->loadContextFile(rec->contextId));
    trimHistoryToLastSummary(submitCtx);
    cliBody["contextIncremental"] = false;
    string error;
    JZHubPackTaskSubmit submit;
    if (!fitTaskSubmitContext(submitCtx, cliBody, taskId, submit, error))
    {
        error = "任务 " + taskId + ": " + error;
        m_ctx->cliLink->recordFail(taskId, kStateFailed, error);
        releaseTaskAccount(taskId);
        jzWarning().noquote() << "增量回退全量失败: " << error.c_str();
        return;
    }
    m_ctx->cliLink->sendPack(conn, &submit);
    jzInfo().noquote().nospace() << "增量未命中, 全量重发: " << taskId << " -> " << rec->agentId;
}

Json::Value JZTaskService::snapshotTask(const string &taskId) const
{
    auto it = m_ctx->cliLink->tasks().find(taskId);
    if (it == m_ctx->cliLink->tasks().end())
        return Json::Value(Json::nullValue);
    return m_ctx->cliLink->taskJson(it->second);
}

// ---------------------------------------------------------------------------
// 终态收尾(cli 域信号接进来)
// ---------------------------------------------------------------------------
void JZTaskService::onCliTaskEnd(const std::string &taskId, const Json::Value &result)
{
    // 记录/计费/终态已由 cli 通信类落好; 这里做 SSE 终态 + 群聊回帖 + 挂起请求回包。
    m_pendingIncremental.erase(taskId);
    settleTaskAccount(taskId);   // 号池: 成本/成败回填(要在 billing 算完之后)
    JZAgentCliServer::TaskRecord *rec = m_ctx->cliLink->findTask(taskId);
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
    m_srv->chat()->chatFinishRun(taskId);
    // 子任务(评审 / bot 互派)到终态 -> 把结果回喂父任务(统一回收端)
    wakeParentOf(taskId);

    // 先把同步等待方摘下来, 并抓一份"这一轮终态"的快照 —— 下面的补录会把同一个 taskId
    // 接着开成新一轮(recordContinue), 再拿 rec 现算就把回包状态写成 SUBMITTED 了。
    auto pit = m_ctx->taskWaiters.find(taskId);
    const bool hasWaiter = (pit != m_ctx->taskWaiters.end());
    JZTaskWaiter pt;
    Json::Value doneJson;
    if (hasWaiter)
    {
        pt = pit->second;
        m_ctx->taskWaiters.erase(pit);
        doneJson = rec ? m_ctx->cliLink->taskJson(*rec) : Json::Value(Json::objectValue);
    }

    // 竞态窗口漏掉的插队消息: 任务已终态, 补 recordContinue。
    if (!hasWaiter)
    {
        jzInfo().noquote().nospace() << "任务结束(无提交方在等): " << taskId;
        return;
    }

    // 同步等待方拿到的也是 A2A Task, 与 GetTask / SubscribeToTask 同一形状
    if (pt.client && pt.client->reqTimer())
        pt.client->reqTimer()->mark("wait_cli");
    respondJsonAsync(pt.client, 200, doneJson, pt.acceptEncoding);
    jzInfo().noquote().nospace() << "任务完成: " << taskId << "  agent=" << pt.agentId
                                 << "  state=" << (rec ? rec->state : string(kStateUnknown));
}

void JZTaskService::onCliTaskFailed(const std::string &taskId, const std::string &state,
                                    const std::string &error)
{
    // 失败记录已由 cli 通信类落好; 这里只推 SSE 终态 + 补竞态窗口漏掉的插队消息。
    m_pendingIncremental.erase(taskId);
    settleTaskAccount(taskId);   // 号池: 失败/超时也要结算(该冷却的冷却)
    JZAgentCliServer::TaskRecord *rec = m_ctx->cliLink->findTask(taskId);
    if (rec)
    {
        Json::Value tail(Json::objectValue);
        tail["state"] = state;
        tail["error"] = error;
        broadcastTaskEvent(taskId, "task_end", toJsonLine(tail), rec->eventSeq);
        finishTaskStreams(taskId);
    }
    m_srv->chat()->flushTaskMissInputs(taskId);
    // 子任务失败/超时同样要回执给父 bot(否则父 bot 会永远等一个它不知道的死活)
    wakeParentOf(taskId);
}

void JZTaskService::onCliTaskEvent(const std::string &taskId, const std::string &type,
                                   const std::string &data, const Json::Value &evData)
{
    // 任务记录(含 ctx 增量/reply 合并)已由 cli 通信类落好; 这里只做 HTTP 域收尾:
    // SSE 推这一条原始分片 + 群聊按字段取值(reply.text / error.text)。
    JZAgentCliServer::TaskRecord *r = m_ctx->cliLink->findTask(taskId);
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
    m_srv->chat()->chatOnTaskEvent(taskId, type, evData);
}

void JZTaskService::failPendingTasksOf(const std::string &agentId, const std::string &error)
{
    // 掉线 agent 名下暂存的增量提交一并清掉, 避免泄漏
    for (auto it = m_pendingIncremental.begin(); it != m_pendingIncremental.end(); )
    {
        JZAgentCliServer::TaskRecord *rec = m_ctx->cliLink->findTask(it->first);
        if (!rec || rec->agentId == agentId)
            it = m_pendingIncremental.erase(it);
        else
            ++it;
    }
    for (auto it = m_ctx->taskWaiters.begin(); it != m_ctx->taskWaiters.end(); )
    {
        if (it->second.agentId != agentId)
        {
            ++it;
            continue;
        }
        JZTaskWaiter pt = it->second;
        it = m_ctx->taskWaiters.erase(it);

        // 对提交方是 502; 历史必须保留"结果未知"
        m_ctx->cliLink->recordFail(pt.taskId, kStateUnknown, error);
        JZAgentCliServer::TaskRecord *rec = m_ctx->cliLink->findTask(pt.taskId);
        if (pt.client && pt.client->reqTimer())
            pt.client->reqTimer()->mark("wait_cli");
        respondJsonAsync(pt.client, 502,
                         rec ? m_ctx->cliLink->taskJson(*rec) : Json::Value(Json::objectValue),
                         pt.acceptEncoding);
    }
}

// 5s 巡检: 群聊单轮超时提示(cli 侧各层超时 + 20s 心跳已兜底任务卡死/掉线)。
void JZTaskService::reapStuckTasks()
{
    if (m_ctx->config.http.chatTurnTimeoutMs > 0)
    {
        const int64_t nowEpoch = (int64_t)JZDateTime::currentMSecsSinceEpoch();
        for (auto it = m_ctx->cliLink->tasks().begin(); it != m_ctx->cliLink->tasks().end(); ++it)
        {
            const JZAgentCliServer::TaskRecord &rec = it->second;
            if (rec.origin != "chat" || !isWorkingState(rec.state))
                continue;
            if (m_turnTimeoutNotified.count(rec.taskId))
                continue;
            if (nowEpoch - rec.startMs < m_ctx->config.http.chatTurnTimeoutMs)
                continue;
            m_turnTimeoutNotified.insert(rec.taskId);
            // 收尾时标记: bot 被强制收尾后回的那个"总结"不是正常答复, 落库消息带 status=timeout
            m_chatInterruptStatus[rec.taskId] = "timeout";
            const uint64_t conn = m_ctx->cliLink->connOf(rec.agentId);
            if (conn != 0 && m_ctx->cliLink->hasHub())
            {
                // 与语义打断同一个包, 只是提示词不同: cli 侧 abortRun + 禁工具 + 起收尾轮
                JZHubPackTaskInterrupt tt;
                tt.taskId = rec.taskId;
                tt.text = "执行时间过长，是否遇到困难？请简单总结当前任务状态、遇到的困难以及下一步计划，不要调用工具。";
                m_ctx->cliLink->sendPack(conn, &tt);
            }
        }
    }

    // bot 互派: 子任务结束时父 bot 还在收尾(常见于秒级子任务)的重试队列
    retryChildWakes();
}

// ---------------------------------------------------------------------------
// A2A AgentCard: 管理台首页/详情页回答"这台 agent 是什么、能干什么"
// ---------------------------------------------------------------------------

// A2A AgentCard: 管理台首页/详情页回答"这台 agent 是什么、能干什么"。
// 与 hello 上报是同一份数据, 只是换成标准形状; 在线状态由 server 的注册表补全。
Json::Value JZTaskService::agentCardJson(const string &id) const
{
    Json::Value card(Json::objectValue);
    string name = id, version = "?", rootDir, modelName, description = "JZAgent 远端执行体";
    bool online = false, builtin = false, busy = false;
    int64_t firstSeen = 0, lastSeen = 0;
    int connects = 0, round = 0;
    string taskId;
    std::vector<jz_hub::NodeInfo> onlineNodes;

    auto ki = m_ctx->known.find(id);
    if (ki != m_ctx->known.end())
    {
        const JZKnownAgent &a = ki->second;
        if (!a.name.empty()) name = a.name;
        version = a.version;
        rootDir = a.rootDir;
        modelName = a.modelName;
        firstSeen = a.firstSeen;
        lastSeen = a.lastSeen;
        connects = a.connects;
    }
    const uint64_t conn = m_ctx->cliLink->connOf(id);
    if (conn != 0)
    {
        online = true;
        const JZCliServerOnlineAgent *o = m_ctx->cliLink->agentOf(conn);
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

void JZTaskService::onApiAgentCard(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const string id = req.queryParam("id");
    if (id.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 id"));
        return;
    }
    const bool exists = m_ctx->known.find(id) != m_ctx->known.end() ||
                        m_ctx->cliLink->connOf(id) != 0 ||
                        m_srv->agent()->agentKnown(id);
    if (!exists)
    {
        respondJson(client, req, 404, Json::Value("没有这个 agent: " + id));
        return;
    }
    respondJson(client, req, 200, agentCardJson(id));
}

// ---------------------------------------------------------------------------
// SSE 推流: 任务订阅 / 事件广播 / 终态关流 / 保活
// ---------------------------------------------------------------------------
void JZTaskService::removeTaskStream(JZHttpServerClient *client)
{
    m_slimStreams.erase(client);
    for (auto it = m_taskStreams.begin(); it != m_taskStreams.end(); )
    {
        vector<JZHttpServerClient *> &v = it->second;
        v.erase(std::remove(v.begin(), v.end(), client), v.end());
        if (v.empty())
            it = m_taskStreams.erase(it);
        else
            ++it;
    }
}

void JZTaskService::broadcastTaskEvent(const string &taskId, const string &event,
                                       const string &payload, int seq)
{
    // 网页常连(下行): 所有任务的事件都推一份, 帧里带 taskId/seq, 前端自己筛。
    // 这条连接不随任务结束关闭 —— 关流/重连就是"连接中断"的来源。
    const vector<JZPageStream> streams = m_srv->stream()->pageStreams();
    if (!streams.empty())
    {
        // 常连对网页只是"这个任务有新数据了"的信号, 但必须带 seq:
        // 前端只对当前显示的任务按 seq 拉增量, 不再反复拉整张任务列表。
        Json::Value w(Json::objectValue);
        w["taskId"] = taskId;
        w["event"] = event;
        w["seq"] = seq;
        if (JZAgentCliServer::TaskRecord *r = m_ctx->cliLink->findTask(taskId))
        {
            w["state"] = r->state;
            w["lastEventType"] = r->lastEventType;
        }
        // 事件按"够小就整条推, 太大就推标题"发下去: 网页收到帧直接落进本地事件表,
        // 不再回拉 /api/tasks/events; 只有被截断的(truncated)才在用户点开时按 seq 取那一条。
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
        m_srv->stream()->broadcastPageEvent("task", w);
    }

    auto it = m_taskStreams.find(taskId);
    if (it == m_taskStreams.end())
        return;
    const vector<JZHttpServerClient *> clients = it->second;   // 拷贝: 回调可能改动订阅表

    // 网页订阅(slim)把帧当纯信号, 内容自己 GET detail; 只有 A2A 订阅者需要完整 payload。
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

// 记录被删了: 正在跟这条任务的网页收到一帧 deleted 后关流, 免得它们等一个永远不来的终态
void JZTaskService::dropTaskStreams(const string &taskId)
{
    // 常连那边也要知道这条没了(前端据此从列表移除)
    {
        Json::Value d(Json::objectValue);
        d["taskId"] = taskId;
        m_srv->stream()->broadcastPageEvent("deleted", d);
    }
    auto it = m_taskStreams.find(taskId);
    if (it == m_taskStreams.end())
        return;
    Json::Value d(Json::objectValue);
    d["id"] = taskId;
    const string chunk = sseChunk(makeSseFrame("deleted", toJsonLine(d)));
    const vector<JZHttpServerClient *> clients = it->second;
    for (JZHttpServerClient *c : clients)
    {
        c->write(chunk.data(), (int)chunk.size(), false);
        c->write("0\r\n\r\n", 5, true);
        m_slimStreams.erase(c);
    }
    m_taskStreams.erase(it);
}

void JZTaskService::finishTaskStreams(const string &taskId)
{
    auto it = m_taskStreams.find(taskId);
    if (it == m_taskStreams.end())
        return;
    JZAgentCliServer::TaskRecord *r = m_ctx->cliLink->findTask(taskId);
    const vector<JZHttpServerClient *> clients = it->second;

    // 只在真有非 slim 订阅者时才序列化完整 Task(可能几 MB); 全是网页订阅时省掉这次大拷贝。
    bool needFull = false, needSlim = false;
    for (JZHttpServerClient *c : clients)
    {
        if (m_slimStreams.count(c))
            needSlim = true;
        else
            needFull = true;
    }
    const string full = needFull ? (r ? toJsonLine(m_ctx->cliLink->taskJson(*r)) : string("{}")) : string();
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

void JZTaskService::sendStreamKeepalive()
{
    if (m_taskStreams.empty())
        return;
    const string chunk = sseChunk(": keepalive\n\n");
    for (const auto &kv : m_taskStreams)
        for (JZHttpServerClient *c : kv.second)
            c->write(chunk.data(), (int)chunk.size(), false);
}

// ---------------------------------------------------------------------------
// 路由处理器
// ---------------------------------------------------------------------------
void JZTaskService::onApiTasks(JZHttpServerClient *client, const JZHttpRequest &req)
{
    // 下发任务 = 让 agent 在本机跑东西, 是最重的副作用接口: 与其它动作接口同一口径, 只收 POST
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
        const JZChatSession sess = m_srv->auth()->sessionOf(req);
        if (sess.valid)
            body["submitter"] = sess.userId;
    }

    JZHttpServerClient *waiter = body.get("returnImmediately", false).asBool() ? nullptr : client;

    Json::Value ack(Json::objectValue);
    string error;
    const int code = submitTask(body, waiter, ack, error, string("user"),
                                string(), req.header("Accept-Encoding"));
    if (code == 200)
        return;   // 同步模式: 回包在 taskEnd / done 时发出
    respondJson(client, req, code, ack);
}

// 控制台队列「插话」: 与 POST /api/tasks 同参数(需 taskId/agentId/text 或 message.parts[0].text),
// 但在任务还在跑时直接发 HubPack_taskInput -> cli 的 JZAgent::addPendingRequest(不打断当前轮、
// 不等当前任务结束再开一轮)。若刚好 cli 已结束/掉线, 不报错, 降级成同一 taskId 的普通「接着说」。
// 还有一种竞态: 包发出后 cli 才发现任务已结束 -> cli 回 taskInputMiss, 由 chat 的
// onHubTaskInputMiss / flushTaskMissInputs 补一次 recordContinue, 同样不报错。
void JZTaskService::onApiTaskInterject(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }
    stripVerifyFields(body);
    {
        const JZChatSession sess = m_srv->auth()->sessionOf(req);
        if (sess.valid)
            body["submitter"] = sess.userId;
    }
    const string taskId = body.get("taskId", "").asString();
    const string agentId = body.get("agentId", "").asString();
    string text = body.get("text", "").asString();
    if (text.empty() && body["message"]["parts"].isArray() && body["message"]["parts"].size())
        text = body["message"]["parts"][0].get("text", "").asString();
    if (taskId.empty() || agentId.empty() || text.empty())
    {
        respondJson(client, req, 400, Json::Value("插话需要 agentId / taskId / text"));
        return;
    }

    JZAgentCliServer::TaskRecord *r = m_ctx->cliLink->findTask(taskId);
    const uint64_t conn = m_ctx->cliLink->connOf(agentId);
    if (r && conn != 0 && r->agentId == agentId && isWorkingState(r->state))
    {
        JZHubPackTaskInput input;
        input.taskId = taskId;
        input.text = text;
        if (m_ctx->cliLink->sendPack(conn, &input))
        {
            Json::Value ack(Json::objectValue);
            ack["ok"] = true;
            ack["id"] = taskId;
            ack["interjected"] = true;
            respondJson(client, req, 200, ack);
            return;
        }
    }

    // cli 刚好结束(或尚未接单/已掉线): 不把这句丢掉, 也不给前端报错, 转普通「接着说」补上。
    body.removeMember("text");
    body["message"] = Json::Value(Json::objectValue);
    body["message"]["role"] = "ROLE_USER";
    Json::Value parts(Json::arrayValue);
    Json::Value part(Json::objectValue);
    part["text"] = text;
    parts.append(part);
    body["message"]["parts"] = parts;
    Json::Value ack(Json::objectValue);
    string error;
    const int code = submitTask(body, nullptr, ack, error, "user");
    if (code >= 400)
    {
        Json::Value e(Json::objectValue);
        e["ok"] = false;
        e["error"] = error;
        respondJson(client, req, 200, e);   // 交给前端走普通提交兜底, 不弹插话失败
        return;
    }
    ack["ok"] = true;
    ack["interjected"] = false;
    respondJson(client, req, 200, ack);
}

void JZTaskService::onApiTaskList(JZHttpServerClient *client, const JZHttpRequest &req)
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
    j["tasks"] = m_ctx->cliLink->tasksJson(agentId, state, limit, contextId, origin, project);
    j["nextPageToken"] = "";
    j["pageSize"] = limit;
    j["totalSize"] = (int)m_ctx->cliLink->tasks().size();
    respondJson(client, req, 200, j);
}

void JZTaskService::onApiTaskDetail(JZHttpServerClient *client, const JZHttpRequest &req)
{
    JZAgentCliServer::TaskRecord *r = m_ctx->cliLink->findTask(req.queryParam("id"));
    if (!r)
    {
        Json::Value e(Json::objectValue);
        e["error"] = "没有这个任务";
        respondJson(client, req, 404, e);
        return;
    }
    SlowReqGuard slow("api/tasks/detail");
    JZHttpReqTimer *tm = client->reqTimer();
    m_ctx->cliLink->ensureTaskDetail(*r);
    if (tm) tm->mark("ensureDetail");
    // 历史结束在 error 的任务不能显示"已完成"(老记录在这里一次性纠正并落盘)。
    if (r->state == kStateCompleted)
    {
        const JZAgentCliServer::LastMessage last = m_ctx->cliLink->lastHistory(*r);
        string want;
        if (last.role == "error")
            want = (last.error == "cancel") ? kStateCanceled : kStateFailed;
        if (!want.empty())
        {
            r->state = want;
            m_ctx->cliLink->saveTaskRecord(*r);
        }
    }
    // 不落段: 正在攒的 thinking/reply 以 metadata.open 的形式带给网页(它按实时缓冲接着显示),
    // 落成事件会让同一段内容出现两个 id, 收尾时反而覆盖。
    const Json::Value j = m_ctx->cliLink->taskJson(*r);
    if (tm) tm->mark("taskJson");
    respondJsonPooled(m_ctx->threadPool, client, req.header("Accept-Encoding"), 200, j);
}

void JZTaskService::onApiTaskCancel(JZHttpServerClient *client, const JZHttpRequest &req)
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

    // ⚠ 不能以 taskWaiters 为"任务还在跑"的判据: 网页提交一律 returnImmediately=true
    // (waiter=nullptr, 根本不登记), 群聊/工具提交也不登记 —— 只按 waiter 找会让网页的
    // "取消任务"永远 404。真正的判据是任务记录处于 working 且对应 cli 在线。
    JZAgentCliServer::TaskRecord *rec = m_ctx->cliLink->findTask(taskId);
    if (!rec || !isWorkingState(rec->state))
    {
        Json::Value e(Json::objectValue);
        e["error"] = "没有这个在跑的任务: " + taskId;
        respondJson(client, req, 404, e);
        return;
    }

    const uint64_t conn = m_ctx->cliLink->connOf(rec->agentId);
    if (conn == 0 || !m_ctx->cliLink->hasHub())
    {
        Json::Value e(Json::objectValue);
        e["error"] = "任务对应的 cli 不在线, 无法取消: " + taskId;
        respondJson(client, req, 409, e);
        return;
    }

    JZHubPackTaskCancel cancel;
    cancel.taskId = taskId;
    m_ctx->cliLink->sendPack(conn, &cancel);

    // A2A CancelTask: 返回更新后的 Task, 且**不保证真的取消成功**(可能刚好已跑完)。
    respondJson(client, req, 202, m_ctx->cliLink->taskJson(*rec));
}

void JZTaskService::onApiTaskIgnoreContextHash(JZHttpServerClient *client, const JZHttpRequest &req)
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
    if (!m_ctx->cliLink->clearContextHash(taskId))
    {
        respondJson(client, req, 404, Json::Value("任务没有可清理的上下文: " + taskId));
        return;
    }

    Json::Value ack(Json::objectValue);
    ack["ok"] = true;
    ack["taskId"] = taskId;
    respondJson(client, req, 200, ack);
}

void JZTaskService::onApiTaskDelete(JZHttpServerClient *client, const JZHttpRequest &req)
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
    vector<string> goneCtx;      // 删掉的记录属于哪些会话: 会话彻底没了才清 ctx 文件
    for (const auto &tid : ids)
    {
        if (tid.empty())
            continue;
        auto it = m_ctx->cliLink->tasks().find(tid);
        if (it == m_ctx->cliLink->tasks().end())
            continue;

        // 还在跑: 先让 agent 停手再删。
        if (isWorkingState(it->second.state) ||
            m_ctx->taskWaiters.find(tid) != m_ctx->taskWaiters.end())
        {
            dropTaskStreams(tid);   // 先推 deleted 再取消: 取消可能同步收尾并关流
            const string agentId = it->second.agentId;
            const uint64_t conn = m_ctx->cliLink->connOf(agentId);
            if (conn != 0 && m_ctx->cliLink->hasHub())
            {
                JZHubPackTaskCancel cancel;
                cancel.taskId = tid;
                m_ctx->cliLink->sendPack(conn, &cancel);
            }
            ++canceled;
        }
        else
        {
            dropTaskStreams(tid);   // 已结束: 只是有人还挂着看
        }
        goneCtx.push_back(it->second.contextId);
        m_ctx->cliLink->deleteTask(tid);   // 删除/排序/SQLite 同步由 cli 通信类负责
        ++removed;
    }

    if (removed > 0)
    {
        for (const auto &cid : goneCtx)
            m_ctx->cliLink->dropContextIfUnused(cid);   // 这条会话一条任务都不剩了: 上下文文件也删掉
        jzInfo().noquote().nospace() << "任务记录删除: " << removed << " 条"
                                     << (canceled ? "(其中在跑的已请求取消)" : "");
    }

    Json::Value j(Json::objectValue);
    j["ok"] = removed > 0;
    j["removed"] = removed;
    j["canceled"] = canceled;
    j["skipped"] = Json::Value(Json::arrayValue);
    if (removed == 0)
        j["error"] = "没有这条任务记录";
    respondJson(client, req, removed > 0 ? 200 : 404, j);
}

// 事件分页: before=<offset> 往前翻(加载更多); after=<seq> 往后增量(选中任务实时更新)。
void JZTaskService::onApiTaskEvents(JZHttpServerClient *client, const JZHttpRequest &req)
{
    JZAgentCliServer::TaskRecord *r = m_ctx->cliLink->findTask(req.queryParam("id"));
    if (!r)
    {
        respondJson(client, req, 404, Json::Value("没有这个任务"));
        return;
    }
    SlowReqGuard slow("api/tasks/events");
    m_ctx->cliLink->ensureTaskDetail(*r);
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
        respondJsonPooled(m_ctx->threadPool, client, req.header("Accept-Encoding"), 200, out);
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
    respondJsonPooled(m_ctx->threadPool, client, req.header("Accept-Encoding"), 200, out);
}

// A2A SubscribeToTask: 首帧必发当前 Task 快照, 之后逐帧推状态/产物事件, 终态关流。
// ?slim=1 是网页(/tasks 详情页)专用: 它把帧当信号, 数据自己 GET detail。
void JZTaskService::onApiTaskSubscribe(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const string taskId = req.queryParam("id");
    const bool slim = req.queryParam("slim") == "1";
    if (taskId.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 id"));
        return;
    }
    JZAgentCliServer::TaskRecord *r = m_ctx->cliLink->findTask(taskId);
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
        : toJsonLine(m_ctx->cliLink->taskJson(*r));
    const string first = sseChunk(makeSseFrame("task", firstPayload));
    client->write(first.data(), (int)first.size(), false);

    // 订阅的那一刻已经终态: 快照给完就关, 不留悬挂连接
    if (!isWorkingState(r->state))
    {
        client->write("0\r\n\r\n", 5, true);
        removeTaskStream(client);
    }
}

// GET /api/admin/debug/task?taskId=...&contextId=...&brief=1
// admin 排障用: 一次拿到 A2A Task + ctx 二进制存档解出来的历史 + 系统提示词存档。
void JZTaskService::onApiAdminDebugTask(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!m_srv->auth()->adminGuard(client, req))
        return;

    const string taskId = req.queryParam("taskId");
    string contextId = req.queryParam("contextId");
    Json::Value out(Json::objectValue);
    JZAgentCliServer::TaskRecord *rec = nullptr;
    if (!taskId.empty())
    {
        rec = m_ctx->cliLink->findTask(taskId);
        if (!rec)
        {
            respondJson(client, req, 404, Json::Value("找不到任务: " + taskId));
            return;
        }
        out["task"] = m_ctx->cliLink->taskJson(*rec);
        if (contextId.empty())
            contextId = rec->contextId;
    }
    out["contextId"] = contextId;
    if (!contextId.empty())
        out["ctx"] = m_ctx->cliLink->debugContextJson(contextId, req.queryParam("brief") == "1");
    if (!taskId.empty() && !contextId.empty())
        out["systemPrompt"] = systemPromptToJson(m_ctx->cliLink->systemPromptRecord(contextId, taskId));
    respondJson(client, req, 200, out);
}

void JZTaskService::onApiAgentSystemPrompt(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const string taskId = req.queryParam("taskId");
    if (taskId.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 taskId"));
        return;
    }
    JZAgentCliServer::TaskRecord *rec = m_ctx->cliLink->findTask(taskId);
    if (!rec)
    {
        respondJson(client, req, 404, Json::Value("没有这条任务: " + taskId));
        return;
    }
    m_ctx->cliLink->ensureTaskDetail(*rec);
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
        const SystemPrompt saved = m_ctx->cliLink->systemPromptRecord(rec->contextId, taskId);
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
