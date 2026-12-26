// JZSiteModule 实现 —— 见 JZSiteModule.h。
#include "JZSiteModule.h"

#include "JZAgentHttpServer.h"
#include "JZAgentCliServer.h"     // connOf / agentOf(解析 bot 目录时要在线信息)
#include "JZAuthModule.h"         // sessionOf
#include "JZChatModule.h"         // findBot
#include "JZHttpUtil.h"
#include "JZHttpServer.h"
#include "JZSiteRuntime.h"        // 页面级 server-side JS 运行时
#include "JZCodeTools.h"          // codeNormalizePath(路径边界)
#include "JZDir.h"
#include "JZFile.h"
#include "JZPlatform.h"
#include "JZDebug.h"

#include <fstream>
#include <sstream>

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

// 数据 API 的回包: 不透明源(Origin: null) + 无凭据 ⇒ 只能 CORS `*`, 不能带 Allow-Credentials。
void siteRespondData(JZHttpServerClient *client, const JZHttpRequest &req, int code,
                     const string &body)
{
    JZHttpRespone resp;
    resp.setStatusCode(code);
    resp.setContentType("application/json; charset=utf-8");
    resp.setHeader("Cache-Control", "no-cache");
    resp.setHeader("Access-Control-Allow-Origin", "*");
    resp.setHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    resp.setHeader("Access-Control-Allow-Headers", "Content-Type");
    resp.setHeader("Access-Control-Max-Age", "600");
    resp.setBody(body);
    client->response(resp, req);
}

} // namespace

JZSiteModule::JZSiteModule(JZServerContext *ctx, JZAgentHttpServer *srv, JZObject *parent)
    : JZServerModule(ctx, srv, parent)
{
}

JZSiteModule::~JZSiteModule()
{
    // 先停引擎线程(每个 app 一条线程), 再删对象
    delete m_ctx->siteRuntime;
    m_ctx->siteRuntime = nullptr;
}

bool JZSiteModule::startRuntime(string &note)
{
    // 页面级 server-side JS(体验页动态后端): 只有 site.enabled 时才建运行时;
    // 引擎是**按需**起的(见 JZSiteRuntime), 这里只准备空表 + 限额。
    if (!m_ctx->config.site.enabled)
    {
        note = "页面 JS 后端已关闭(site.enabled=false): /site-app 不可用, /site/ 静态照旧";
        return true;
    }

    JZSiteLimits lim;
    lim.maxApps = m_ctx->config.site.maxApps > 0 ? m_ctx->config.site.maxApps : 8;
    lim.requestTimeoutMs = m_ctx->config.site.requestTimeoutMs > 0
                              ? m_ctx->config.site.requestTimeoutMs : 2000;
    lim.idleMs = (m_ctx->config.site.idleSeconds > 0 ? m_ctx->config.site.idleSeconds : 120) * 1000;
    m_ctx->siteRuntime = new JZSiteRuntime();
    m_ctx->siteRuntime->setLimits(lim);
    // 随包编译器: 固定 <exeDir>/ts_compiler/tsc(Windows tsc.exe / Linux tsc);
    // 页面目录里有 server.ts 且比产物新时, 首次访问会用它异步编译。
    string tsc = m_ctx->config.site.tscPath;
    if (tsc.empty())
    {
#ifdef _WIN32
        tsc = JZPlatform::applicationDirPath() + "/ts_compiler/tsc/tsc.exe";
#else
        tsc = JZPlatform::applicationDirPath() + "/ts_compiler/tsc/tsc";
#endif
    }
    m_ctx->siteRuntime->setTscPath(tsc);
    // 数据 API 就走本进程这个 http server(同端口), 不另起服务。
    m_ctx->siteRuntime->setApiBase("http://127.0.0.1:" + to_string(m_ctx->config.http.port) +
                                   "/api/site/data");
    note = "[site] 页面 JS 后端已启用: 上限 " + to_string(lim.maxApps) +
           " 个应用, 单请求 " + to_string(lim.requestTimeoutMs) + "ms, 空闲 " +
           to_string(lim.idleMs / 1000) + "s 释放";
    return true;
}

// ---------------------------------------------------------------------------
// 管理台页面: 从磁盘读, 不再内嵌 HTML/CSS/JS 字符串
//   web/(src) --CMake--> <exeDir>/server_web/ , 这里按 dashboardDir() 去读。
//   好处: 改样式/脚本不用重编译; 现场能直接改文件排查(改坏了从包里重拷一份)。
// ---------------------------------------------------------------------------
void JZSiteModule::servePage(JZHttpServerClient *client, const JZHttpRequest &req,
                             const string &name)
{
    // 单页壳: 页面路由统一回 app.html, 具体视图/移动端分支由前端路由决定(spa.js)。
    const string path = m_ctx->dashboardDir() + "/" + name;
    ifstream ifs(path, ios::binary);
    if (!ifs)
    {
        respondText(client, req, 404,
                    "页面不存在: " + path + " (发布时要带上 server_web/)",
                    "text/plain; charset=utf-8");
        return;
    }
    stringstream ss;
    ss << ifs.rdbuf();
    // 登录态页面一律 no-store: 既避免旧 HTML 里的 ?v= 缓存导致前端改完看不到,
    // 也避免退出后浏览器后退直接从缓存/bfcache 恢复出带数据的页面。
    respondText(client, req, 200, ss.str(), "text/html; charset=utf-8", "no-store");
}

void JZSiteModule::onNotFound(JZHttpServerClient *client, const JZHttpRequest &req)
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

    // SPA 已知路由回单页壳(app.html, 由 spa.js 按 pathname 渲染), 让用户直接访问/刷新/
    // 复制链接(如 /login)也能打开; 未知路径仍走下面真 404, 不把写错地址变成静默 200。
    // 白名单需与 spa.js 的 VIEWS 保持一致。
    static const char *kPages[] = {"/", "/chat", "/agent", "/manage", "/login", "/register"};
    for (size_t i = 0; i < sizeof(kPages) / sizeof(kPages[0]); ++i)
    {
        if (p == kPages[i])
        {
            servePage(client, req, "app.html");
            return;
        }
    }

    const string file = m_ctx->dashboardDir() + "/404.html";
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
// 体验页静态文件: /site/<botUserId>/<rel>
// ---------------------------------------------------------------------------
void JZSiteModule::onSiteFile(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = m_srv->auth()->sessionOf(req);
    if (!s.valid)
    {
        // 体验页本身也要求登录: 它可能包含内部产品设计稿。
        // 这是页面不是 API, 直接 302 到 /login(带 next 回跳), 不扔一个 401 纯文本给用户。
        redirectToLogin(client, req);
        return;
    }

    string rest = req.path();
    if (rest.compare(0, 6, "/site/") == 0)
        rest = rest.substr(6);
    // 路径: /site/<botUserId>/<rel>。bot 就是 users 一行, 换 cli 不用改链接。
    const size_t p1 = rest.find('/');
    if (p1 == string::npos)
    {
        respondText(client, req, 404, "路径不完整");
        return;
    }
    const string botUserId = rest.substr(0, p1);
    string rel = rest.substr(p1 + 1);
    if (rel.empty())
        rel = "index.html";

    // bot 的目录 = agent rootDir + bots[].dir
    Json::Value bot;
    string agentId, bid;
    if (!m_srv->chat()->findBot(botUserId, bot, agentId, bid))
    {
        respondText(client, req, 404, "bot 不存在");
        return;
    }
    string agentRoot;
    const uint64_t conn = m_ctx->cliLink->connOf(agentId);
    const JZCliServerOnlineAgent *o = conn ? m_ctx->cliLink->agentOf(conn) : nullptr;
    if (o)
        agentRoot = o->rootDir;
    if (agentRoot.empty())
    {
        auto ki = m_ctx->known.find(agentId);
        if (ki != m_ctx->known.end())
            agentRoot = ki->second.rootDir;
    }
    if (agentRoot.empty())
    {
        respondText(client, req, 503, "agent 不在线且没有历史目录记录");
        return;
    }

    string base = agentRoot;
    const string bdir = bot.get("dir", "").asString();
    if (!bdir.empty())
        base += "/" + bdir;
    const string full = codeNormalizePath(base + "/" + rel);
    const string normalizedBase = codeNormalizePath(base);

    // 目录穿越/符号链接: 规范化之后必须仍在 bot 目录之内
    if (full.size() <= normalizedBase.size() ||
        full.compare(0, normalizedBase.size(), normalizedBase) != 0)
    {
        respondText(client, req, 403, "路径越界");
        return;
    }

    ifstream ifs(full.c_str(), ios::binary);
    if (!ifs)
    {
        respondText(client, req, 404, "文件不存在: " + rel);
        return;
    }
    stringstream ss;
    ss << ifs.rdbuf();
    const string data = ss.str();

    string ctype = "text/html; charset=utf-8";
    auto endsWith = [](const string &v, const char *suffix)
    {
        const size_t n = strlen(suffix);
        return v.size() >= n && v.compare(v.size() - n, n, suffix) == 0;
    };
    if (endsWith(full, ".js")) ctype = "text/javascript; charset=utf-8";
    else if (endsWith(full, ".css")) ctype = "text/css; charset=utf-8";
    else if (endsWith(full, ".json")) ctype = "application/json; charset=utf-8";
    else if (endsWith(full, ".png")) ctype = "image/png";
    else if (endsWith(full, ".jpg") || endsWith(full, ".jpeg")) ctype = "image/jpeg";
    else if (endsWith(full, ".svg")) ctype = "image/svg+xml";
    else if (endsWith(full, ".gif")) ctype = "image/gif";
    else if (endsWith(full, ".webp")) ctype = "image/webp";

    JZHttpRespone resp;
    resp.setStatusCode(200);
    resp.setContentType(ctype);
    resp.setBody(data);
    resp.setHeader("Cache-Control", "no-cache");
    // ⚠ 硬门: 没有这一行, agent 产出的任意 HTML 就能以同源身份调 /api/*,
    //   等于把管理接口交给一个模型生成的文件。allow-scripts 保留以便交互稿能跑。
    resp.setHeader("Content-Security-Policy", kSiteCsp);
    resp.setHeader("X-Content-Type-Options", "nosniff");
    client->response(resp, req);
}

// ---------------------------------------------------------------------------
// 体验页的动态后端: /site-app/<botUserId>/<页面目录>/
// ---------------------------------------------------------------------------
bool JZSiteModule::siteDirOf(const string &botUserId, const string &pageRel,
                             string &dir, string &error)
{
    Json::Value bot;
    string agentId, bid;
    if (!m_srv->chat()->findBot(botUserId, bot, agentId, bid))
    {
        error = "bot 不存在";
        return false;
    }

    // bot 目录 = agent 的运行根 + bots[].dir(与 /site/ 同一套解析)
    string agentRoot;
    const uint64_t conn = m_ctx->cliLink->connOf(agentId);
    const JZCliServerOnlineAgent *o = conn ? m_ctx->cliLink->agentOf(conn) : nullptr;
    if (o)
        agentRoot = o->rootDir;
    if (agentRoot.empty())
    {
        auto ki = m_ctx->known.find(agentId);
        if (ki != m_ctx->known.end())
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

void JZSiteModule::onSiteApp(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = m_srv->auth()->sessionOf(req);
    if (!s.valid)
    {
        // 与 /site/ 一致: 页面不是 API, 直接跳登录
        siteRedirectLogin(client, req);
        return;
    }
    if (!m_ctx->siteRuntime)
    {
        siteRespondText(client, req, 503, "页面 JS 后端未启用(site.enabled=false)");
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
    const string publicBase = m_srv->fs()->chatPublicBase(req);
    jr["api"] = m_ctx->siteRuntime->apiUrlFor(appKey, dir, publicBase);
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

    const JZSiteResponse r = m_ctx->siteRuntime->run(appKey, dir, jr);

    JZHttpRespone resp;
    resp.setStatusCode(r.status);
    resp.setContentType(r.contentType.empty() ? "text/html; charset=utf-8" : r.contentType);
    resp.setHeader("Cache-Control", "no-cache");
    // 页面里的 JS 要 fetch 数据 API(见 onApiSiteData): 不透明源必须显式放行这个源
    resp.setHeader("Content-Security-Policy", siteCspWithApi(publicBase));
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
// 调用方是**网页里的页面 JS**(不是引擎: server.js 不提供 fetch), 所以:
//   · 页面在 CSP sandbox 的不透明源里 ⇒ 必须给 CORS(`*`, 不带 cookie);
//   · 鉴权靠 URL 里的 per-app token(渲染 HTML 时由 ctx.api 下发), 不按 IP 判;
//   · token 与 app 绑定(见 JZSiteRuntime::apiUrlFor), 一个页面只能读写自己的库。
// ---------------------------------------------------------------------------
void JZSiteModule::onApiSiteData(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!m_ctx->siteRuntime)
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
        const JZSiteDataResult r = m_ctx->siteRuntime->dataRead(token, key);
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
        const JZSiteDataResult r = m_ctx->siteRuntime->dataWrite(token, key, value);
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