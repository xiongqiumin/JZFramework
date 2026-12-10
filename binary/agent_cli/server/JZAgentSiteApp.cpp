// ===========================================================================
// 体验页的动态后端(页面级 server-side JS)的 HTTP 面:
//   GET/POST /site-app/<botUserId>/<页面目录>/  → 执行该目录的 server.js/server.ts,
//                                                返回它产出的 HTML
//   GET/POST /api/site/data/<token>            → 页面里的浏览器 JS 读写自己的数据
//
// 编译不在这里: server.ts 比产物新时, 由运行时(JZSiteRuntime)在首次访问那一刻异步编译。
// 本文件只管"HTTP 进 / HTTP 出"与目录解析, 运行时本体见 JZSiteRuntime.h。
// ===========================================================================
#include "JZAgentHttpServer.h"

#include <fstream>
#include <sstream>

#include "JZAgentCliServer.h"
#include "JZCodeTools.h"     // codeNormalizePath
#include "JZDebug.h"
#include "JZDir.h"
#include "JZFile.h"
#include "JZHttpServer.h"

using namespace std;

namespace
{

// 与 /site/ 同一套 CSP: 页面跑在**不透明源**里, 读不到 cookie, 也调不动 /api/*。
// SSR 方案不需要页面发 fetch —— 数据是 server 端 JS 渲染进 HTML 的, 所以这条硬门不用放开。
const char *kSiteCsp =
    "sandbox allow-scripts allow-forms allow-popups; "
    "default-src 'self' data: blob: 'unsafe-inline' 'unsafe-eval'; "
    "img-src 'self' data: blob: https: http:; "
    "style-src 'self' data: 'unsafe-inline'; "
    "font-src 'self' data: https: http:;";

// 页面是 sandbox 的不透明源: 'self' 不匹配任何地址, 所以数据 API 必须显式写进 connect-src。
string siteCspWithApi(const string &publicBase)
{
    string csp = kSiteCsp;
    if (!publicBase.empty())
    {
        csp += " connect-src " + publicBase;
        if (publicBase.compare(0, 5, "https") == 0)
            csp += " wss:";   // 同源 ws(目前没用, 但列上免得以后加推送时被卡)
    }
    return csp;
}

void siteRespondText(JZHttpServerClient *client, const JZHttpRequest &req, int code,
                     const string &text, const string &ctype = "text/plain; charset=utf-8",
                     bool withCsp = false)
{
    JZHttpRespone resp;
    resp.setStatusCode(code);
    resp.setContentType(ctype);
    resp.setHeader("Cache-Control", "no-cache");
    if (withCsp)
        resp.setHeader("Content-Security-Policy", kSiteCsp);
    resp.setHeader("X-Content-Type-Options", "nosniff");
    resp.setBody(text);
    client->response(resp, req);
}

void siteRespondJson(JZHttpServerClient *client, const JZHttpRequest &req, int code,
                     const Json::Value &body)
{
    siteRespondText(client, req, code, Json::FastWriter().write(body),
                    "application/json; charset=utf-8");
}

void siteRedirectLogin(JZHttpServerClient *client, const JZHttpRequest &req)
{
    JZHttpRespone resp;
    resp.setStatusCode(302);
    resp.setHeader("Location", "/login");
    resp.setHeader("Cache-Control", "no-cache");
    resp.setBody("");
    client->response(resp, req);
}

} // namespace

// ---------------------------------------------------------------------------
// /site-app/<botUserId>/<页面目录>/
// ---------------------------------------------------------------------------
bool JZAgentHttpServer::siteDirOf(const string &botUserId, const string &pageRel,
                                  string &dir, string &error)
{
    Json::Value bot;
    string agentId, bid;
    if (!findBot(botUserId, bot, agentId, bid))
    {
        error = "bot 不存在";
        return false;
    }

    // bot 目录 = agent 的运行根 + bots[].dir(与 /site/ 同一套解析)
    string agentRoot;
    const uint64_t conn = m_cliLink->connOf(agentId);
    const JZCliServerOnlineAgent *o = conn ? m_cliLink->agentOf(conn) : nullptr;
    if (o)
        agentRoot = o->rootDir;
    if (agentRoot.empty())
    {
        auto ki = m_known.find(agentId);
        if (ki != m_known.end())
            agentRoot = ki->second.rootDir;
    }
    if (agentRoot.empty())
    {
        error = "agent 不在线且没有历史目录记录";
        return false;
    }

    string base = agentRoot;
    const string bdir = bot.get("dir", "").asString();
    if (!bdir.empty())
        base += "/" + bdir;

    const string full = codeNormalizePath(base + "/" + pageRel);
    const string normalizedBase = codeNormalizePath(base);
    if (full.size() <= normalizedBase.size() ||
        full.compare(0, normalizedBase.size(), normalizedBase) != 0)
    {
        error = "路径越界";
        return false;
    }
    if (!JZDir().exists(full))
    {
        error = "页面目录不存在: " + pageRel;
        return false;
    }
    dir = full;
    return true;
}

void JZAgentHttpServer::onSiteApp(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        // 与 /site/ 一致: 页面不是 API, 直接跳登录(带不回跳也无所谓, 登录后进群聊)
        siteRedirectLogin(client, req);
        return;
    }
    if (!m_siteRuntime)
    {
        siteRespondText(client, req, 503, "页面 JS 后端未启用(site.enabled=false)", "text/plain; charset=utf-8", true);
        return;
    }

    string rest = req.path();
    if (rest.compare(0, 10, "/site-app/") == 0)
        rest = rest.substr(10);
    else if (rest.compare(0, 9, "/site-app") == 0)
        rest = rest.substr(9);
    while (!rest.empty() && rest[0] == '/')
        rest.erase(rest.begin());
    while (!rest.empty() && rest[rest.size() - 1] == '/')
        rest.pop_back();

    const size_t p1 = rest.find('/');
    if (p1 == string::npos)
    {
        siteRespondText(client, req, 404,
                        "路径不完整: 需要 /site-app/<botUserId>/<页面目录>/",
                        "text/plain; charset=utf-8", true);
        return;
    }
    const string botUserId = rest.substr(0, p1);
    const string pageRel = rest.substr(p1 + 1);
    if (pageRel.empty())
    {
        siteRespondText(client, req, 404, "要带页面目录: /site-app/<botUserId>/<页面目录>/",
                        "text/plain; charset=utf-8", true);
        return;
    }

    string dir, err;
    if (!siteDirOf(botUserId, pageRel, dir, err))
    {
        const int code = (err == "路径越界") ? 403 : 404;
        siteRespondText(client, req, code, err, "text/plain; charset=utf-8", true);
        return;
    }

    // ⚠ JZDir::exists(path) 判的是目录; 判文件必须用 JZFile::exists。
    //   server.ts 也算动态页: 首次访问时运行时会把编译成 dist/server.js(异步 tsc)。
    const bool hasDist = JZFile::exists(dir + "/dist/server.js");
    const bool hasPlain = JZFile::exists(dir + "/server.js");
    const bool hasTs = JZFile::exists(dir + "/server.ts");
    if (!hasDist && !hasPlain && !hasTs)
    {
        siteRespondText(client, req, 404,
                        "这个目录还不是动态页: 没有 server.ts / server.js。\n"
                        "静态页请继续用 /site/" + botUserId + "/" + pageRel + "/index.html",
                        "text/plain; charset=utf-8", true);
        return;
    }

    const string appKey = botUserId + "|" + pageRel;

    // ctx 数据: 只给页面真正需要的东西(不传 cookie / headers 原文 / 绝对路径)
    //   api = 本地数据 API 基址(带本 app 的 token): 页面 JS 用 fetch 读写自己的数据
    Json::Value jr;
    jr["method"] = req.methodString();
    jr["path"] = req.path();
    jr["page"] = pageRel;
    jr["api"] = m_siteRuntime->apiUrlFor(appKey, dir, chatPublicBase(req));
    Json::Value jq(Json::objectValue);
    const auto &q = req.queryParams();
    for (auto it = q.begin(); it != q.end(); ++it)
        jq[it->first] = it->second;
    jr["query"] = jq;
    const JZByteArray &raw = req.body();
    jr["body"] = string(raw.data() ? raw.data() : "", raw.size());
    jr["user"]["id"] = s.userId;
    jr["user"]["name"] = s.name;
    jr["user"]["role"] = s.role;

    const JZSiteResponse r = m_siteRuntime->run(appKey, dir, jr);

    JZHttpRespone resp;
    resp.setStatusCode(r.status);
    resp.setContentType(r.contentType.empty() ? "text/html; charset=utf-8" : r.contentType);
    resp.setHeader("Cache-Control", "no-cache");
    // 页面里的 JS 要 fetch 数据 API(见 onApiSiteData): 不透明源必须显式放行这个源
    resp.setHeader("Content-Security-Policy", siteCspWithApi(chatPublicBase(req)));
    resp.setHeader("X-Content-Type-Options", "nosniff");
    resp.setBody(r.body);
    client->response(resp, req);

    if (!r.ok)
        jzWarning().noquote() << "[site] " << appKey << " 执行失败: " << r.error;
}

// ---------------------------------------------------------------------------
// 数据 API: /api/site/data/<token>
//   GET  ?key=k        -> {"ok":true,"value":<json|null>}
//   POST {key, value}  -> {"ok":true}          // value 缺省/null = 删除
//
// 就用 cli server 自己这个 JZHttpServer(同端口/同路由表/同鉴权), 不另起服务。
// 调用方是**网页里的页面 JS**(不是引擎: server.js 不提供 fetch), 所以:
//   · 页面在 CSP sandbox 的不透明源里 ⇒ 必须给 CORS(`*`, 不带 cookie);
//   · 鉴权靠 URL 里的 per-app token(渲染 HTML 时由 ctx.api 下发), 不按 IP 判;
//   · token 与 app 绑定(见 JZSiteRuntime::apiUrlFor), 一个页面只能读写自己的库。
// ---------------------------------------------------------------------------
static void siteRespondData(JZHttpServerClient *client, const JZHttpRequest &req, int code,
                            const string &body)
{
    JZHttpRespone resp;
    resp.setStatusCode(code);
    resp.setContentType("application/json; charset=utf-8");
    resp.setHeader("Cache-Control", "no-cache");
    // 不透明源(Origin: null) + 无凭据: 只能 `*`, 不能带 Allow-Credentials
    resp.setHeader("Access-Control-Allow-Origin", "*");
    resp.setHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    resp.setHeader("Access-Control-Allow-Headers", "Content-Type");
    resp.setHeader("Access-Control-Max-Age", "600");
    resp.setBody(body);
    client->response(resp, req);
}

void JZAgentHttpServer::onApiSiteData(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!m_siteRuntime)
    {
        siteRespondData(client, req, 503, "{\"ok\":false,\"error\":\"页面 JS 后端未启用\"}");
        return;
    }
    if (req.method() == JZHttpRequest::OPTIONS)
    {
        siteRespondData(client, req, 204, string());
        return;
    }

    string rest = req.path();
    const string prefix = "/api/site/data/";
    if (rest.compare(0, prefix.size(), prefix) == 0)
        rest = rest.substr(prefix.size());
    while (!rest.empty() && rest[rest.size() - 1] == '/')
        rest.pop_back();
    if (rest.empty())
    {
        siteRespondData(client, req, 404, "{\"ok\":false,\"error\":\"缺少 token\"}");
        return;
    }
    const string token = rest;

    if (req.method() == JZHttpRequest::GET || req.method() == JZHttpRequest::HEAD)
    {
        const string key = req.queryParam("key");
        if (key.empty())
        {
            siteRespondData(client, req, 400, "{\"ok\":false,\"error\":\"缺少 key\"}");
            return;
        }
        const JZSiteDataResult r = m_siteRuntime->dataRead(token, key);
        if (!r.ok)
        {
            Json::Value e(Json::objectValue);
            e["ok"] = false;
            e["error"] = r.error;
            siteRespondData(client, req, 400, Json::FastWriter().write(e));
            return;
        }
        // value 是原始 JSON(不存在 = null): 直接拼, 避免再解析一次把类型改掉
        siteRespondData(client, req, 200, "{\"ok\":true,\"value\":" + r.json + "}");
        return;
    }

    if (req.method() == JZHttpRequest::POST)
    {
        Json::Value body;
        Json::Reader reader;
        const string text(req.body().data() ? req.body().data() : "", req.body().size());
        if (!reader.parse(text, body) || !body.isObject())
        {
            siteRespondData(client, req, 400,
                            "{\"ok\":false,\"error\":\"body 需要 JSON: {key, value}\"}");
            return;
        }
        const string key = body.get("key", "").asString();
        string value;
        if (body.isMember("value") && !body["value"].isNull())
            value = Json::FastWriter().write(body["value"]);
        const JZSiteDataResult r = m_siteRuntime->dataWrite(token, key, value);
        if (!r.ok)
        {
            Json::Value e(Json::objectValue);
            e["ok"] = false;
            e["error"] = r.error;
            siteRespondData(client, req, 400, Json::FastWriter().write(e));
            return;
        }
        siteRespondData(client, req, 200, "{\"ok\":true}");
        return;
    }

    siteRespondData(client, req, 405, "{\"ok\":false,\"error\":\"只接受 GET / POST\"}");
}
