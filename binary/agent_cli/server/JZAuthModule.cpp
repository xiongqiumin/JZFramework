// JZAuthModule 实现 —— 见 JZAuthModule.h。
#include "JZAuthModule.h"

#include "JZAgentAuth.h"      // jzAuthCookieName / jzAuthHashToken
#include "JZHttpUtil.h"
#include "JZMutex.h"
#include "JZPlatform.h"
#include "JZDebug.h"

#include "JZHttpRequest.h"
#include "JZHttpServer.h"

using namespace std;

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

JZAuthModule::JZAuthModule(JZServerContext *ctx, JZAgentHttpServer *srv, JZObject *parent)
    : JZServerModule(ctx, srv, parent)
{
}

JZAuthModule::~JZAuthModule()
{
}

string JZAuthModule::sessionTokenOf(const JZHttpRequest &req) const
{
    return tokenFromRequest(req);
}

JZChatSession JZAuthModule::sessionOf(const JZHttpRequest &req) const
{
    JZChatSession s;
    const string tk = tokenFromRequest(req);
    if (tk.empty() || !m_ctx->chat)
        return s;
    JZChatUser u;
    if (!m_ctx->chat->findSessionUser(jzAuthHashToken(tk), u))
        return s;
    s.userId = u.id;
    s.name = u.name;
    s.role = u.role;
    s.valid = true;
    return s;
}

bool JZAuthModule::httpAuthGuard(JZHttpServerClient *client, const JZHttpRequest &req)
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

bool JZAuthModule::adminGuard(JZHttpServerClient *client, const JZHttpRequest &req)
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
bool JZAuthModule::loginBanned(JZHttpServerClient *client, const JZHttpRequest &req,
                               int &retryAfterSec)
{
    retryAfterSec = 0;
    const string ip = clientIpOf(req, client ? client->peerIp() : string(),
                                m_ctx->config.http.trustProxy);
    const int64_t now = JZPlatform::getTickCountMs();
    JZMutexLocker lock(&m_authMutex);
    auto it = m_authFails.find(ip);
    if (it == m_authFails.end() || it->second.banUntil <= now)
        return false;
    retryAfterSec = (int)((it->second.banUntil - now + 999) / 1000);
    return true;
}

void JZAuthModule::noteLoginFail(const string &ip)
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
    if (r.fails >= m_ctx->config.http.authMaxFails && m_ctx->config.http.authBanSeconds > 0)
    {
        r.banUntil = now + (int64_t)m_ctx->config.http.authBanSeconds * 1000;
        r.fails = 0;
        r.windowStart = now;
        jzWarning().noquote().nospace() << "登录连续失败, 临时封禁 " << ip << " "
                                        << m_ctx->config.http.authBanSeconds << " 秒";
    }
}

void JZAuthModule::noteLoginOk(const string &ip)
{
    JZMutexLocker lock(&m_authMutex);
    m_authFails.erase(ip);
}

void JZAuthModule::pruneAuthFails()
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