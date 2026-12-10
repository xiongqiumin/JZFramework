// ===========================================================================
// 体验页的动态后端(页面级 server-side JS)的 HTTP 面:
//   GET/POST /site-app/<botUserId>/<页面目录>/   → 执行该目录的 server.js, 返回它产出的 HTML
//   POST     /api/site/publish                   → 把 server.ts 编译成 dist/server.js(发布期 tsc)
//
// 为什么单独一个文件: 这两条路由和"群聊/任务/空间"无关, 只是"页面 + 它的 JS 后端";
// 放在 JZAgentChatService.cpp(已经很大)里会淹没上下文。运行时本体见 JZSiteRuntime.h。
// ===========================================================================
#include "JZAgentHttpServer.h"

#include <cstdio>
#include <fstream>
#include <sstream>

#include "JZAgentCliServer.h"
#include "JZCodeTools.h"     // codeNormalizePath
#include "JZDebug.h"
#include "JZDir.h"
#include "JZFile.h"
#include "JZHttpServer.h"
#include "JZPlatform.h"
#include "JZProcess.h"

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

string readAll(const string &path)
{
    ifstream ifs(path.c_str(), ios::binary);
    if (!ifs)
        return string();
    stringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

bool writeAll(const string &path, const string &text)
{
    ofstream ofs(path.c_str(), ios::binary);
    if (!ofs)
        return false;
    ofs << text;
    return (bool)ofs;
}

#ifdef _WIN32
#include <windows.h>
// 子进程(cmd/tsc)在中文 Windows 上可能吐 GBK/OEM 字节; 先按 UTF-8 验一遍, 不合法再转。
static string siteToUtf8(const string &raw)
{
    if (raw.empty())
        return raw;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), (int)raw.size(),
                            nullptr, 0) > 0)
        return raw;   // 已经是 UTF-8
    const int wlen = MultiByteToWideChar(CP_ACP, 0, raw.data(), (int)raw.size(), nullptr, 0);
    if (wlen <= 0)
        return raw;
    std::wstring w((size_t)wlen, L'\0');
    MultiByteToWideChar(CP_ACP, 0, raw.data(), (int)raw.size(), &w[0], wlen);
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), wlen, nullptr, 0, nullptr, nullptr);
    string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), wlen, &out[0], n, nullptr, nullptr);
    return out;
}
#endif

// 跑一个外部工具并抓 stdout+stderr(用框架的 JZProcess, 不用 _popen/CreateProcess)。
// ⚠ 这条调用会**阻塞当前线程**到编译结束(publish 是低频操作; 小工程 tsc 约 1s);
//   以后要异步化就把它挪到线程池, 接口不用改。
int runToolCapture(const string &program, const std::vector<string> &args, string &out)
{
    JZProcess proc;
    if (!proc.start(program, args))
    {
        out = "启动失败: " + program + "\n" + proc.lastStartError();
        return -1;
    }
    if (!proc.waitForFinished(60000))
    {
        proc.killProcess();
        out = "编译超时(60s): " + program;
        return -1;
    }
    const JZByteArray so = proc.readAllStandardOutput();
    const JZByteArray se = proc.readAllStandardError();
    string log;
    if (so.data() && so.size() > 0)
        log.append(so.data(), so.size());
    if (se.data() && se.size() > 0)
        log.append(se.data(), se.size());
#ifdef _WIN32
    out = siteToUtf8(log);
#else
    out = log;
#endif
    return proc.exitCode();
}

// 发布时给页面目录铺的 TS 契约: LLM 只要写 server.ts, 类型检查就靠这份 d.ts。
const char *kAppDts = R"ts(// 宿主提供的类型契约(发布时自动铺到页面目录; 请勿手改, 会被覆盖)
// 页面脚本是"脚本模式"(没有 import/export), 顶层写函数即入口:
//   function render(ctx: JzSiteCtx) { ... }   // GET: 返回 HTML 字符串
//   function handle(ctx: JzSiteCtx) { ... }   // POST: 动作
//
// ⚠ server.js 只做**数据面**: 它不提供 fetch/kv/fs, 不主动拉数据。
//   需要数据时, 把 ctx.api 写进页面, 由**浏览器里的 JS** 去 fetch:
//     GET  <ctx.api>?key=visits           -> { ok, value: <json|null> }
//     POST <ctx.api> { key, value }       -> { ok }     // value 为 null = 删除
interface JzSiteCtx {
  method: string;                        // GET / POST ...
  path: string;                          // 原始 URL path
  page: string;                          // 页面目录(相对 bot 目录)
  query: { [k: string]: string };
  body: string;                          // 原始请求体(表单/AJAX 自己解析)
  user: { id: string; name: string; role: string };
  api: string;                           // 数据 API 基址(带本页 token) —— 给浏览器用
}

type JzSiteResult =
  | string                                                       // 直接当 HTML
  | { status?: number; html?: string; json?: any; contentType?: string };
)ts";

// ⚠ "module": "None" 在随包 tsgo(TS7) 上不合法(TS6046, 只认 commonjs/esnext/nodenext...)。
// 这里用 esnext: 脚本里没有 import/export 时 tsc 仍按**脚本**输出(顶层函数留在全局),
// 正好对上宿主 eval 的语义。
const char *kTsConfig = R"json({
  "compilerOptions": {
    "target": "ES2020",
    "module": "esnext",
    "lib": ["ES2020"],
    "strict": false,
    "skipLibCheck": true,
    "types": [],
    "outDir": "dist"
  },
  "files": ["server.ts", "app.d.ts"]
}
)json";

string exeDirOf()
{
    return JZPlatform::applicationDirPath();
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

    // ⚠ JZDir::exists(path) 判的是目录; 判文件必须用 JZFile::exists
    const bool hasDist = JZFile::exists(dir + "/dist/server.js");
    const bool hasPlain = JZFile::exists(dir + "/server.js");
    if (!hasDist && !hasPlain)
    {
        siteRespondText(client, req, 404,
                        "这个目录还不是动态页: 没有 dist/server.js(也没有 server.js)。\n"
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
// POST /api/site/publish {botUserId, page}
//   页面目录里有 server.ts 就编译成 dist/server.js(tsc, 发布期, 不在运行期 transpile);
//   编译失败把 tsc 的首条错误原样回给调用方(通常是 bot 自己, 它改完再发)。
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onApiSitePublish(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (req.method() != JZHttpRequest::POST)
    {
        siteRespondJson(client, req, 405, Json::Value("该接口只接受 POST"));
        return;
    }
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        siteRespondJson(client, req, 401, Json::Value("未登录"));
        return;
    }

    Json::Value body;
    Json::Reader reader;
    const string text(req.body().data() ? req.body().data() : "", req.body().size());
    if (!reader.parse(text, body) || !body.isObject())
    {
        siteRespondJson(client, req, 400, Json::Value("body 需要 JSON: {botUserId, page}"));
        return;
    }
    const string botUserId = body.get("botUserId", "").asString();
    string pageRel = body.get("page", "").asString();
    while (!pageRel.empty() && pageRel[pageRel.size() - 1] == '/')
        pageRel.pop_back();
    if (botUserId.empty() || pageRel.empty())
    {
        siteRespondJson(client, req, 400, Json::Value("botUserId / page 都要给"));
        return;
    }

    string dir, err;
    if (!siteDirOf(botUserId, pageRel, dir, err))
    {
        siteRespondJson(client, req, 404, Json::Value(err));
        return;
    }

    const string tsFile = dir + "/server.ts";
    if (!JZFile::exists(tsFile))
    {
        Json::Value out(Json::objectValue);
        out["ok"] = JZFile::exists(dir + "/dist/server.js");
        out["message"] = out["ok"].asBool()
                             ? "没有 server.ts, 沿用已有的 dist/server.js"
                             : "目录里没有 server.ts(也没有 dist/server.js)";
        siteRespondJson(client, req, 200, out);
        return;
    }

    // 契约文件缺失时补上(不覆盖已有的, 免得把改过的 tsconfig 冲掉)
    if (!JZFile::exists(dir + "/app.d.ts"))
        writeAll(dir + "/app.d.ts", kAppDts);
    if (!JZFile::exists(dir + "/tsconfig.json"))
        writeAll(dir + "/tsconfig.json", kTsConfig);

    // 随包编译器固定放在 <exeDir>/ts_compiler/tsc/(windows: tsc.exe, linux: tsc),
    // 与 code_runtime/code_agent 同一布局; config 的 site.tscPath 可覆盖。
    string tsc = m_config.site.tscPath;
    if (tsc.empty())
    {
#ifdef _WIN32
        tsc = exeDirOf() + "/ts_compiler/tsc/tsc.exe";
#else
        tsc = exeDirOf() + "/ts_compiler/tsc/tsc";
#endif
    }
    if (!JZFile::exists(tsc))
    {
        Json::Value out(Json::objectValue);
        out["ok"] = false;
        out["message"] = "找不到 tsc: " + tsc + "(可在 config.json 的 site.tscPath 指定)";
        siteRespondJson(client, req, 200, out);
        return;
    }

    jzInfo().noquote() << "[site] 发布编译: " << tsc << " -p " << dir;
    string log;
    const int code = runToolCapture(tsc, {"-p", dir}, log);
    const bool built = (code == 0) && JZFile::exists(dir + "/dist/server.js");

    Json::Value out(Json::objectValue);
    out["ok"] = built;
    out["exitCode"] = code;
    out["log"] = log;
    out["appUrl"] = "/site-app/" + botUserId + "/" + pageRel + "/";
    // 只摘第一行 error TS####(其余留给需要深挖的人看 log)
    if (!built)
    {
        string first;
        size_t pos = log.find("error TS");
        if (pos != string::npos)
        {
            size_t eol = log.find('\n', pos);
            first = log.substr(pos, eol == string::npos ? string::npos : eol - pos);
        }
        out["error"] = first;
    }
    jzInfo().noquote() << "[site] 发布 " << botUserId << "/" << pageRel
                       << (built ? " 成功" : " 失败")
                       << (log.empty() ? "" : (": " + log.substr(0, 300)));
    siteRespondJson(client, req, 200, out);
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
