#include "JZWebSearchTool.h"

#include <string>
#include <vector>

#include "JZByteArray.h"
#include "JZDebug.h"
#include "JZNetworkAccessManager.h"
#include "JZNetworkRequest.h"
#include "JZStd.h"

using namespace std;

// ==================== JZWebSearchTool ====================
// 把收集到的条目拼成最终返回文本（0 条时给出友好提示）
static string formatSearchResults(const vector<string> &results, int num)
{
    if (results.empty())
        return "未从搜索服务获取到结果（可能无匹配，或服务返回了空列表）。";

    int n = min(num, (int)results.size());
    string text = "网络搜索结果（共 " + to_string(results.size()) + " 条，以下展示前 " +
                  to_string(n) + " 条）:\n";
    for (int i = 0; i < n; i++)
        text += to_string(i + 1) + ". " + results[i] + "\n";
    return text;
}

// 从 {"error": "..."} 或 {"error": {"message": "..."}} 提取错误原因（DeepSeek 用嵌套对象）
static string searchErrorText(const string &body)
{
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(body, root) || !root.isObject() || !root.isMember("error"))
        return string();
    const Json::Value &e = root["error"];
    if (e.isString())
        return e.asString();
    if (e.isObject() && e.isMember("message") && e["message"].isString())
        return e["message"].asString();
    return string();
}

JZWebSearchTool::JZWebSearchTool(int maxUses)
    : m_maxUses(maxUses)
{
    ToolDefine def;
    def.name = "web_search";
    def.description = "联网搜索，返回若干条结果（标题、链接、摘要）。" \
                      "query 用**短关键词**，不要写完整问句（搜索引擎只按第一个实体返回）。";
    // 额度写进描述: 模型看得见"这次能搜几次"，才会一次把关键词想好、少撞墙。
    //   <=0(不限流) 不写这句 —— 免得凭空给它一个不存在的约束。
    if (m_maxUses > 0)
        def.description += "每次用户请求最多搜 " + to_string(m_maxUses) +
                           " 次；额度用尽后要换关键词重搜，就改用 web_fetch 抓已找到的链接。";
    def.parameters.push_back(makeParam("query", ParamType::String, "搜索关键词"));
    def.parameters.push_back(makeParam("num_results", ParamType::Number, "返回几条结果，默认 5，最多 20"));
    def.required_parameters.push_back("query");
    setToolDefine(def);
}

void JZWebSearchTool::setConfigs(const vector<Json::Value> &configs)
{
    m_strategies.clear();
    for (const auto &cfg : configs)
    {
        if (!cfg.isObject())
            continue;
        const string type = cfg.isMember("type") && cfg["type"].isString() ? cfg["type"].asString() : string();
        auto strategy = makeSearchStrategy(type);
        if (!strategy)
        {
            jzWarning() << "web_search 未知后端类型, 已跳过: " << type;
            continue;
        }
        string error;
        if (!strategy->parseConfig(cfg, error))
        {
            jzWarning() << "web_search 源配置无效, 已跳过: " << strategy->type() << ": " << error;
            continue;
        }
        m_strategies.push_back(strategy);
    }
}

void JZWebSearchTool::setSearchUrlTemplate(const string &urlTemplate)
{
    m_singleCfg = Json::Value(Json::objectValue);
    m_singleCfg["type"] = "selfhosted";
    m_singleCfg["url"] = urlTemplate;
    setConfigs({ m_singleCfg });
}

void JZWebSearchTool::setBasicAuth(const string &user, const string &password)
{
    if (!m_singleCfg.isObject())
        return;
    m_singleCfg["user"] = user;
    m_singleCfg["password"] = password;
    setConfigs({ m_singleCfg });
}

void JZWebSearchTool::setDeepSeekBackend(const string &url, const string &token)
{
    m_singleCfg = Json::Value(Json::objectValue);
    m_singleCfg["type"] = "deepseek";
    m_singleCfg["url"] = url;
    m_singleCfg["token"] = token;
    setConfigs({ m_singleCfg });
}

void JZWebSearchTool::setNetworkAccessManager(JZNetworkAccessManager *net)
{
    m_net = net;
}

void JZWebSearchTool::call(const ToolCall &params)
{
    string query = str_trimmed(params.params.get("query", "").asString());
    if (query.empty())
    {
        finish(params, false, "参数 query 不能为空");
        return;
    }
    int num = params.params.get("num_results", 5).asInt();
    if (num < 1)
        num = 5;
    if (num > 20)
        num = 20;

    if (m_strategies.empty())
    {
        finish(params, false, "未配置 web_search 搜索源：请在 server 的 config.json 配 search.sources"
               "（独立运行时配 cli 的 network.searchUrl）");
        return;
    }
    // 额度限流: 一次用户请求最多 m_maxUses 次搜索(<=0 = 不限)。用尽后**不再发请求**,
    // 直接回文案告诉模型还剩什么路(换词重搜 / web_fetch 已有链接 / 凭已有信息作答)。
    // ⚠ 被拒那次**不计数** —— 它没发出请求, 扣了就是白扣额度(而且模型再试还是被拒,
    //   used 会一直涨, 日志里看不出"真正搜了几次")。
    if (m_maxUses > 0 && m_used >= m_maxUses)
    {
        finish(params, false, "本次请求的搜索额度已用尽（已搜 " + to_string(m_used) + "/" +
               to_string(m_maxUses) + " 次）。请改用别的关键词继续，或直接 web_fetch 已找到的链接，"
               "也可以基于现有结果作答。");
        return;
    }
    ++m_used;   // 计一次调用: 多源回退算**一次**(回退是额度内的重试, 不该多扣)
    // ⚠ 这些状态放在**本次调用的 ctx** 里，不放成员变量 —— 同一工具会被并行调用
    auto ctx = std::make_shared<SearchCall>();
    ctx->ctxId = ++m_ctxIdGen;
    ctx->call = params;
    ctx->query = query;
    ctx->num = num;
    ctx->queue = m_strategies;   // 按配置顺序尝试：前面的失败才回退到后面
    m_calls[ctx->ctxId] = ctx;

    runNextSearch(ctx);
}

// 取消某次调用：只关掉它自己的在途请求（别的调用/别的源不受影响）
void JZWebSearchTool::cancel(const std::string &id)
{
    for (auto it = m_calls.begin(); it != m_calls.end(); ++it)
    {
        if (it->second->call.id != id)
            continue;
        auto ctx = it->second;
        m_calls.erase(it);
        if (ctx->reply)
        {
            auto reply = ctx->reply;
            ctx->reply = nullptr;
            reply->close();
        }
        return;
    }
    JZCodeTool::cancel(id);
}

void JZWebSearchTool::finishSearch(const std::shared_ptr<SearchCall> &ctx, bool ok, const std::string &text)
{
    finish(ctx->call, ok, text);
    m_calls.erase(ctx->ctxId);   // 本次调用结束, 摘掉上下文
}

void JZWebSearchTool::runNextSearch(const std::shared_ptr<SearchCall> &ctx)
{
    if (ctx->queue.empty())
    {
        string detail = ctx->errors.empty() ? string() : ("\n各源失败详情:\n" + ctx->errors);
        finishSearch(ctx, false, "网络搜索失败: 候选搜索源均不可用。"
               "请在 server 的 config.json 配 search.sources（独立运行时配 cli 的 network.searchUrl）。" + detail);
        return;
    }

    ctx->current = ctx->queue.front();
    ctx->queue.erase(ctx->queue.begin());
    ctx->currentLabel = ctx->current->type();

    // 共享管理器必须由调用方注入（setNetworkAccessManager），未注入属于非法使用
    JZ_ASSERT(m_net);

    SearchHttpRequest spec = ctx->current->buildRequest(ctx->query, ctx->num);
    JZNetworkRequest req(spec.url);
    for (const auto &kv : spec.headers)
        req.setRawHeader(kv.first, kv.second);

    JZNetworkReply *reply = spec.method == "POST"
        ? m_net->post(req, spec.body)
        : m_net->get(req);
    if (!reply)
    {
        failOverSearch(ctx, ctx->currentLabel + ": 创建网络请求失败");
        return;
    }
    // 本调用独占这条请求：并行调用各有各的 ctx->reply，谁也不取消谁
    ctx->reply = reply;

    // 单源超时：超时按失败处理，自动切到下一个候选源。
    // 重定向策略必须显式放宽：必应对 www.bing.com 的搜索请求会 302 到 cn.bing.com(跨主机)，
    // 百度无 cookie 会 302；默认 SameOrigin 不会跟随 ⇒ 拿到 302 占位页 ⇒ 解析失败。
    reply->setFollowRedirects(true);
    reply->setRedirectPolicy(JZNetworkReply::AllAllowed);
    reply->setMaxRedirects(5);
    reply->setTimeOut(spec.timeoutMs);
    connect(&reply->sigFinished, this, [this, ctx, reply]()
    {
        if (ctx->reply != reply)   // 本次调用已被取消 / 已换到下一个源：忽略这条旧回调
            return;
        ctx->reply = nullptr;
        handleReply(ctx, reply);
    });
}

void JZWebSearchTool::failOverSearch(const std::shared_ptr<SearchCall> &ctx, const string &reason)
{
    if (!ctx->errors.empty())
        ctx->errors += "\n";
    ctx->errors += reason;
    runNextSearch(ctx);
}

void JZWebSearchTool::handleReply(const std::shared_ptr<SearchCall> &ctx, JZNetworkReply *reply)
{
    JZNetworkReply::NetworkError err = reply->error();
    const int code = reply->httpStatusCode();
    if (err != JZNetworkReply::NoError && err != JZNetworkReply::None)
    {
        string detail = reply->errorString();
        if (code >= 400)
        {
            const string errText = searchErrorText(str_fromUtf8(reply->readAll()));
            if (!errText.empty())
                detail += " " + errText;
        }
        failOverSearch(ctx, ctx->currentLabel + ": " + detail);
        return;
    }
    if (code < 200 || code >= 300)
    {
        string extra = (code == 0) ? "（无法连接，请检查网络/代理设置）" : string();
        if (code != 0)
        {
            const string errText = searchErrorText(str_fromUtf8(reply->readAll()));
            if (!errText.empty())
                extra = " " + errText;
        }
        failOverSearch(ctx, ctx->currentLabel + ": HTTP " + to_string(code) + extra);
        return;
    }

    string body = str_fromUtf8(reply->readAll());
    parseSearch(ctx, body);
}

void JZWebSearchTool::parseSearch(const std::shared_ptr<SearchCall> &ctx, const string &body)
{
    vector<string> results;
    string error;
    // 由当前策略解析响应；⚠ 不做查询词相关性启发式判断（误判两头挨骂，见 docs/web-search-design.md §7），
    // 真正的失败信号是策略判定的硬错误（验证页 / 反爬降级 / 解析不出条目）→ 回退到下一个源。
    if (!ctx->current->parseResponse(body, ctx->num, results, error))
    {
        failOverSearch(ctx, ctx->currentLabel + ": " + error);
        return;
    }
    finishSearch(ctx, true, formatSearchResults(results, ctx->num));
}
