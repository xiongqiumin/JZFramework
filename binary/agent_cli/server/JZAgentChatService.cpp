// ---------------------------------------------------------------------------
// 账号 / 协作空间 / 群聊 / 体验页 —— JZAgentCliServer 的成员实现
//
// 单独一个 cpp 而不是新开一个类, 是因为这些接口天然要碰 submitTask / 在线 agent /
// 页面常连; 拆成两个对象就得来回转发一堆回调, 反而更难读。
//
// 鉴权模型(与 JZAgentAuth.h 对应):
//   token 是唯一凭据, cookie 里存的就是它; 管理员和普通用户都在 users 表里, 靠 role 区分。
// ---------------------------------------------------------------------------

#include "JZAgentCliServer.h"
#include "JZAgentAuth.h"

#include "JZHttpServer.h"        // JZHttpServerClient(回包/SSE 写入)
#include "JZDateTime.h"
#include "JZDebug.h"
#include "JZDir.h"
#include "JZFileInfo.h"
#include "JZPlatform.h"
#include "JZCodeTools.h"        // codeNormalizePath(体验页路径边界)
#include "JZStd.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>

using namespace std;

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------
static string jsonLine(const Json::Value &v)
{
    string s = Json::FastWriter().write(v);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
}

static bool parseJson(const string &text, Json::Value &out)
{
    if (text.empty())
        return false;
    Json::Reader reader;
    return reader.parse(text, out) && !out.isNull();
}

static string bodyText(const JZHttpRequest &req)
{
    const JZByteArray &b = req.body();
    return string(b.constData(), b.size());
}

static string trimStr(const string &s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == string::npos)
        return string();
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// ---- 与 JZAgentCliServer.cpp 里同名的几个内部 helper ----
// 它们在主 cpp 里是 static(文件内链接), 另一个翻译单元看不见; 这里按同一语义各留一份。
// 都是"怎么回包"这种机械逻辑, 复制比把它们提成公共头更省事, 也不会走偏。
static void respondJson(JZHttpServerClient *client, const JZHttpRequest &req, int code,
                        const Json::Value &v, const JZHttpCookie *cookie = nullptr)
{
    if (!client)
        return;
    JZHttpRespone resp;
    resp.setStatusCode(code);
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

static void respondText(JZHttpServerClient *client, const JZHttpRequest &req, int code,
                        const string &text)
{
    if (!client)
        return;
    JZHttpRespone resp;
    resp.setStatusCode(code);
    resp.setContentType("text/plain; charset=utf-8");
    resp.setBody(text);
    client->response(resp, req);
}

static bool requirePost(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (req.method() == JZHttpRequest::POST)
        return true;
    JZHttpRespone resp;
    resp.setStatusCode(405);
    resp.setHeader("Allow", "POST");
    resp.setJson(Json::FastWriter().write(Json::Value("该接口只接受 POST")));
    client->response(resp, req);
    return false;
}

static bool isClientHttps(const JZHttpRequest &req, bool backendTls)
{
    if (backendTls)
        return true;
    string proto = req.header("X-Forwarded-Proto");
    const size_t comma = proto.find(',');
    if (comma != string::npos)
        proto = proto.substr(0, comma);
    proto = str_toLower(str_trimmed(proto));
    return proto == "https";
}

static bool looksLikeIp(const string &s)
{
    if (s.empty() || s.size() > 45)
        return false;
    for (size_t i = 0; i < s.size(); ++i)
    {
        const char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') ||
              c == '.' || c == ':'))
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
    const string first = str_trimmed(comma == string::npos ? xff : xff.substr(0, comma));
    return looksLikeIp(first) ? first : peerIp;
}

static string makeSseFrame(const string &event, const string &payload)
{
    string frame;
    if (!event.empty())
        frame += "event: " + event + "\n";
    string data;
    data.reserve(payload.size());
    for (char c : payload)
        data += (c == '\n' || c == '\r') ? ' ' : c;
    frame += "data: " + data + "\n\n";
    return frame;
}

static string sseChunk(const string &frame)
{
    char head[32];
    snprintf(head, sizeof(head), "%x\r\n", (unsigned)frame.size());
    return string(head) + frame + "\r\n";
}

// bot 的全局键: agentId#botId(agentId 不含 '#')
static string botKeyOf(const string &agentId, const string &botId)
{
    return agentId + "#" + botId;
}

static void splitBotKey(const string &key, string &agentId, string &botId)
{
    const size_t p = key.find('#');
    if (p == string::npos)
    {
        agentId.clear();
        botId = key;
        return;
    }
    agentId = key.substr(0, p);
    botId = key.substr(p + 1);
}

static Json::Value userJson(const JZChatUser &u)
{
    Json::Value j(Json::objectValue);
    j["id"] = u.id;
    j["name"] = u.name;
    j["role"] = u.role;
    j["status"] = u.status;
    j["createdAt"] = (Json::Int64)u.createdAt;
    j["lastLoginAt"] = (Json::Int64)u.lastLoginAt;
    return j;
}

static Json::Value spaceJson(const JZChatSpace &s)
{
    Json::Value j(Json::objectValue);
    j["id"] = s.id;
    j["name"] = s.name;
    j["ownerId"] = s.ownerId;
    j["createdAt"] = (Json::Int64)s.createdAt;
    return j;
}

static Json::Value channelJson(const JZChatChannel &c)
{
    Json::Value j(Json::objectValue);
    j["id"] = c.id;
    j["spaceId"] = c.spaceId;
    j["name"] = c.name;
    j["kind"] = c.kind;
    j["createdAt"] = (Json::Int64)c.createdAt;
    return j;
}

static Json::Value messageJson(const JZChatMessage &m)
{
    Json::Value j(Json::objectValue);
    j["id"] = m.id;
    j["channelId"] = m.channelId;
    j["seq"] = (Json::Int64)m.seq;
    j["kind"] = m.senderKind;
    j["senderId"] = m.senderId;
    j["senderName"] = m.senderName;
    j["text"] = m.text;
    j["taskId"] = m.taskId;
    j["createdAt"] = (Json::Int64)m.createdAt;
    j["deleted"] = m.deleted;
    Json::Value mentions, links;
    if (parseJson(m.mentionsJson, mentions) && mentions.isArray())
        j["mentions"] = mentions;
    else
        j["mentions"] = Json::Value(Json::arrayValue);
    if (parseJson(m.linksJson, links) && links.isArray())
        j["links"] = links;
    else
        j["links"] = Json::Value(Json::arrayValue);
    return j;
}

// 把 bot 回复里的相对 .html 链接改写成 /site/<agentId>/<botId>/<path>, 并收集成快照条目。
// 只改 markdown 链接那一类 `](...)`: 裸路径不猜(可能是代码里的字符串)。
static string normalizeLinks(const string &text, const string &agentId, const string &botId,
                             Json::Value &links)
{
    links = Json::Value(Json::arrayValue);
    string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size())
    {
        const size_t open = text.find("](", i);
        if (open == string::npos)
        {
            out.append(text, i, string::npos);
            break;
        }
        out.append(text, i, open + 2 - i);
        const size_t close = text.find(')', open + 2);
        if (close == string::npos)
        {
            out.append(text, open + 2, string::npos);
            break;
        }
        string target = trimStr(text.substr(open + 2, close - open - 2));
        // 去掉可能的 title: [x](a.html "标题")
        const size_t sp = target.find_first_of(" \t");
        string title;
        if (sp != string::npos)
        {
            title = trimStr(target.substr(sp + 1));
            target = target.substr(0, sp);
        }
        const bool isHtml = target.size() > 5 &&
                            (target.compare(target.size() - 5, 5, ".html") == 0 ||
                             target.compare(target.size() - 4, 4, ".htm") == 0);
        const bool isAbs = target.compare(0, 7, "http://") == 0 ||
                           target.compare(0, 8, "https://") == 0 ||
                           target.compare(0, 6, "/site/") == 0 ||
                           target.compare(0, 1, "/") == 0;
        if (isHtml && !isAbs && !agentId.empty() && !botId.empty())
        {
            string rel = target;
            while (!rel.empty() && rel[0] == '.')
                rel = rel.substr(1);
            while (!rel.empty() && (rel[0] == '/' || rel[0] == '\\'))
                rel = rel.substr(1);
            const string url = "/site/" + agentId + "/" + botId + "/" + rel;
            out += url;
            Json::Value l(Json::objectValue);
            l["url"] = url;
            l["title"] = title.empty() ? rel : title;
            links.append(l);
        }
        else
        {
            out += target;
        }
        out += ")";
        i = close + 1;
    }
    return out;
}

// ---------------------------------------------------------------------------
// 数据目录 / bot 缓存
// ---------------------------------------------------------------------------
void JZAgentCliServer::loadBotCache()
{
    m_botCache.clear();
    ifstream ifs(m_botCacheFile.c_str(), ios::binary);
    if (!ifs)
        return;
    stringstream ss;
    ss << ifs.rdbuf();
    Json::Value root;
    if (!parseJson(ss.str(), root) || !root.isObject())
        return;
    for (auto it = root.begin(); it != root.end(); ++it)
    {
        if (it->isString())
            m_botCache[it.key().asString()] = it->asString();
    }
}

void JZAgentCliServer::saveBotCache()
{
    if (m_botCacheFile.empty())
        return;
    Json::Value root(Json::objectValue);
    for (auto &kv : m_botCache)
        root[kv.first] = kv.second;
    JZDir dir;
    dir.mkpath(dataDir());
    ofstream ofs(m_botCacheFile.c_str(), ios::binary | ios::trunc);
    if (!ofs)
        return;
    ofs << Json::FastWriter().write(root);
}

string JZAgentCliServer::botsOfAgent(const string &agentId) const
{
    auto it = m_botCache.find(agentId);
    return it == m_botCache.end() ? string() : it->second;
}

bool JZAgentCliServer::findBot(const string &botKey, Json::Value &bot, string &agentId,
                               string &botId) const
{
    splitBotKey(botKey, agentId, botId);
    if (agentId.empty() || botId.empty())
        return false;
    Json::Value arr;
    if (!parseJson(botsOfAgent(agentId), arr) || !arr.isArray())
        return false;
    for (Json::ArrayIndex i = 0; i < arr.size(); ++i)
    {
        if (arr[i].get("id", "").asString() == botId)
        {
            bot = arr[i];
            return true;
        }
    }
    return false;
}

Json::Value JZAgentCliServer::allBotsJson() const
{
    Json::Value out(Json::arrayValue);
    for (auto &kv : m_botCache)
    {
        Json::Value arr;
        if (!parseJson(kv.second, arr) || !arr.isArray())
            continue;
        const bool online = m_connByAgent.count(kv.first) > 0;
        string agentName = kv.first;
        string rootDir;
        auto ci = m_connByAgent.find(kv.first);
        if (ci != m_connByAgent.end())
        {
            auto oi = m_onlineByConn.find(ci->second);
            if (oi != m_onlineByConn.end())
            {
                agentName = oi->second.name.empty() ? kv.first : oi->second.name;
                rootDir = oi->second.rootDir;
            }
        }
        for (Json::ArrayIndex i = 0; i < arr.size(); ++i)
        {
            Json::Value b = arr[i];
            b["key"] = botKeyOf(kv.first, b.get("id", "").asString());
            b["agentId"] = kv.first;
            b["agentName"] = agentName;
            b["rootDir"] = rootDir;
            b["online"] = online;
            out.append(b);
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// 登录 / 会话
// ---------------------------------------------------------------------------
void JZAgentCliServer::onApiAuthLogin(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!requirePost(client, req))
        return;

    int retry = 0;
    if (loginBanned(client, req, retry))
    {
        Json::Value j(Json::objectValue);
        j["error"] = "登录失败次数过多, 请 " + to_string(retry) + " 秒后再试";
        j["banned"] = true;
        j["retryAfterSec"] = retry;
        respondJson(client, req, 429, j);
        return;
    }

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string token = trimStr(body.get("token", "").asString());
    if (token.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 token"));
        return;
    }

    const string ip = clientIpOf(req, client ? client->peerIp() : string(), m_config.http.trustProxy);
    JZChatUser u;
    if (!m_chat || !m_chat->findUserByToken(jzAuthHashToken(token), u) || u.status != "active")
    {
        noteLoginFail(ip);
        Json::Value j(Json::objectValue);
        j["error"] = "token 不正确或账号已禁用";
        respondJson(client, req, 401, j);
        return;
    }

    noteLoginOk(ip);
    m_chat->touchUserLogin(u.id);

    Json::Value me(Json::objectValue);
    me["id"] = u.id;
    me["name"] = u.name;
    me["role"] = u.role;
    Json::Value spaces(Json::arrayValue);
    vector<JZChatSpace> ss = (u.role == "admin") ? m_chat->listSpaces() : m_chat->spacesOfUser(u.id);
    for (auto &s : ss)
        spaces.append(spaceJson(s));
    me["spaces"] = spaces;

    // secure 只在真 https 上加: 明文 HTTP 下带 Secure 的 cookie 浏览器不会回传
    const bool secure = isClientHttps(req, m_config.http.sslEnabled);
    const JZHttpCookie cookie = jzAuthLoginCookie(token, secure);
    respondJson(client, req, 200, me, &cookie);
    jzInfo().noquote().nospace() << "登录: " << u.name << " (" << u.role << ") ip=" << ip;
}

void JZAgentCliServer::onApiAuthLogout(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!requirePost(client, req))
        return;
    const bool secure = isClientHttps(req, m_config.http.sslEnabled);
    const JZHttpCookie cookie = jzAuthClearCookie(secure);
    Json::Value j(Json::objectValue);
    j["ok"] = true;
    respondJson(client, req, 200, j, &cookie);
}

void JZAgentCliServer::onApiAuthMe(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        Json::Value j(Json::objectValue);
        j["error"] = "未登录";
        j["needLogin"] = true;
        respondJson(client, req, 401, j);
        return;
    }
    Json::Value me(Json::objectValue);
    me["id"] = s.userId;
    me["name"] = s.name;
    me["role"] = s.role;
    me["admin"] = s.isAdmin();
    Json::Value spaces(Json::arrayValue);
    vector<JZChatSpace> ss = s.isAdmin() ? m_chat->listSpaces() : m_chat->spacesOfUser(s.userId);
    for (auto &sp : ss)
    {
        Json::Value o = spaceJson(sp);
        vector<JZChatChannel> cs = m_chat->listChannels(sp.id);
        o["channelCount"] = (int)cs.size();
        spaces.append(o);
    }
    me["spaces"] = spaces;
    respondJson(client, req, 200, me);
}

// ---------------------------------------------------------------------------
// 注册: 邀请链接 + 自助建号
// ---------------------------------------------------------------------------
// host 取请求的 Host 头: 局域网里用 IP 访问就生成那个 IP 的链接, 复制给别人直接能用,
// 不必在配置里再维护一份"对外地址"。
static string inviteUrlOf(const JZHttpRequest &req, bool backendTls, const string &code)
{
    string host = req.header("Host");
    if (host.empty())
        host = "127.0.0.1";
    const bool https = isClientHttps(req, backendTls);
    return string(https ? "https://" : "http://") + host + "/register?invite=" + code;
}

void JZAgentCliServer::onApiAdminInvites(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;

    if (req.methodString() == "GET")
    {
        const long long now = (long long)JZDateTime::currentMSecsSinceEpoch();
        Json::Value arr(Json::arrayValue);
        vector<JZChatInvite> invs = m_chat->listInvites(100);
        for (auto &inv : invs)
        {
            Json::Value o(Json::objectValue);
            o["id"] = inv.id;
            o["code"] = inv.code;
            o["url"] = inviteUrlOf(req, m_config.http.sslEnabled, inv.code);
            o["createdAt"] = (Json::Int64)inv.createdAt;
            o["expiresAt"] = (Json::Int64)inv.expiresAt;
            o["usedBy"] = inv.usedBy;
            o["usedAt"] = (Json::Int64)inv.usedAt;
            o["state"] = !inv.usedBy.empty() ? "used"
                       : (inv.expiresAt > 0 && now > inv.expiresAt) ? "expired" : "active";
            arr.append(o);
        }
        Json::Value j(Json::objectValue);
        j["invites"] = arr;
        respondJson(client, req, 200, j);
        return;
    }

    if (!requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    // expiresDays: 0 = 永不过期; 默认 7 天。一次性使用, 用掉即作废。
    const int days = body.get("expiresDays", 7).asInt();
    const long long now = (long long)JZDateTime::currentMSecsSinceEpoch();
    const long long expiresAt = days > 0 ? now + (long long)days * 86400000LL : 0;

    const string code = jzAuthRandomToken(16);   // 32 位十六进制
    if (m_chat->createInvite(code, sessionOf(req).userId, expiresAt).empty())
    {
        respondJson(client, req, 500, Json::Value("生成邀请失败"));
        return;
    }

    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["code"] = code;
    j["url"] = inviteUrlOf(req, m_config.http.sslEnabled, code);
    j["expiresAt"] = (Json::Int64)expiresAt;
    respondJson(client, req, 200, j);
}

void JZAgentCliServer::onApiAuthRegister(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!requirePost(client, req))
        return;

    int retry = 0;
    if (loginBanned(client, req, retry))
    {
        Json::Value j(Json::objectValue);
        j["error"] = "尝试次数过多, 请 " + to_string(retry) + " 秒后再试";
        j["retryAfterSec"] = retry;
        respondJson(client, req, 429, j);
        return;
    }

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string code = trimStr(body.get("code", "").asString());
    const string name = trimStr(body.get("name", "").asString());
    if (code.empty() || name.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少邀请码或用户名"));
        return;
    }
    if (name.size() > 32)
    {
        respondJson(client, req, 400, Json::Value("用户名最多 32 个字符"));
        return;
    }

    const string ip = clientIpOf(req, client ? client->peerIp() : string(), m_config.http.trustProxy);
    JZChatInvite inv;
    if (!m_chat || !m_chat->findInvite(code, inv))
    {
        noteLoginFail(ip);   // 乱填邀请码也计数, 否则就是个可以无限试的入口
        respondJson(client, req, 400, Json::Value("邀请链接无效"));
        return;
    }
    if (!inv.usedBy.empty())
    {
        respondJson(client, req, 400, Json::Value("邀请链接已被使用"));
        return;
    }
    const long long now = (long long)JZDateTime::currentMSecsSinceEpoch();
    if (inv.expiresAt > 0 && now > inv.expiresAt)
    {
        respondJson(client, req, 400, Json::Value("邀请链接已过期"));
        return;
    }

    JZChatUser dup;
    if (m_chat->findUserByName(name, dup))
    {
        respondJson(client, req, 400, Json::Value("用户名已被占用, 换一个"));
        return;
    }

    JZChatUser u;
    u.id = jzChatNewId("u");
    u.name = name;
    u.role = "member";          // 邀请只能注册普通用户; 管理员由 init_db.py / 后台改角色产生
    u.status = "active";
    u.createdAt = now;
    u.createdBy = inv.createdBy;

    const string token = jzAuthRandomToken(24);
    string error;
    if (!m_chat->createUser(u, jzAuthHashToken(token), error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    // 邀请是"一次性"的: 上面查过一次, 这里再原子地抢一次, 两个人同时点同一个链接只有一个能成
    if (!m_chat->consumeInvite(code, u.id))
    {
        m_chat->deleteUser(u.id);
        respondJson(client, req, 409, Json::Value("邀请链接刚被别人用掉了, 请让管理员再生成一条"));
        return;
    }

    noteLoginOk(ip);
    m_chat->touchUserLogin(u.id);

    const bool secure = isClientHttps(req, m_config.http.sslEnabled);
    const JZHttpCookie cookie = jzAuthLoginCookie(token, secure);
    Json::Value j(Json::objectValue);
    j["id"] = u.id;
    j["name"] = u.name;
    j["role"] = u.role;
    j["token"] = token;         // 记一下, 换浏览器还能用它登录
    j["spaces"] = Json::Value(Json::arrayValue);
    respondJson(client, req, 200, j, &cookie);
    jzInfo().noquote().nospace() << "注册: " << u.name << " ip=" << ip;
}

// ---------------------------------------------------------------------------
// 后台: 用户
// ---------------------------------------------------------------------------
void JZAgentCliServer::onApiAdminUsers(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;

    if (req.methodString() == "GET")
    {
        Json::Value arr(Json::arrayValue);
        vector<JZChatUser> us = m_chat->listUsers();
        for (auto &u : us)
            arr.append(userJson(u));
        Json::Value j(Json::objectValue);
        j["users"] = arr;
        respondJson(client, req, 200, j);
        return;
    }

    // 建账号只有一条路: 管理员生成邀请链接, 用户自己注册(见 onApiAuthRegister)。
    // 这里只提供"看谁注册了"和"改角色/禁用/重置 token"。
    respondJson(client, req, 405, Json::Value("用户列表只支持 GET; 新建用户请用邀请链接"));
}

void JZAgentCliServer::onApiAdminUserUpdate(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req) || !requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string id = body.get("id", "").asString();
    JZChatUser u;
    if (id.empty() || !m_chat->findUser(id, u))
    {
        respondJson(client, req, 404, Json::Value("用户不存在"));
        return;
    }

    if (body.isMember("role"))
        m_chat->setUserRole(id, body["role"].asString() == "admin" ? "admin" : "member");
    if (body.isMember("status"))
        m_chat->setUserStatus(id, body["status"].asString() == "disabled" ? "disabled" : "active");

    Json::Value j(Json::objectValue);
    j["ok"] = true;
    if (body.get("resetToken", false).asBool())
    {
        const string token = jzAuthRandomToken(24);
        m_chat->setUserToken(id, jzAuthHashToken(token));
        j["token"] = token;     // 重置后也只看一次
    }
    respondJson(client, req, 200, j);
}

// ---------------------------------------------------------------------------
// 后台: 协作空间
// ---------------------------------------------------------------------------
void JZAgentCliServer::onApiAdminSpaces(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;

    if (req.methodString() == "GET")
    {
        Json::Value arr(Json::arrayValue);
        vector<JZChatSpace> ss = m_chat->listSpaces();
        for (auto &s : ss)
        {
            Json::Value o = spaceJson(s);
            o["memberCount"] = (int)m_chat->spaceMembers(s.id).size();
            o["channelCount"] = (int)m_chat->listChannels(s.id).size();
            arr.append(o);
        }
        Json::Value j(Json::objectValue);
        j["spaces"] = arr;
        respondJson(client, req, 200, j);
        return;
    }

    if (!requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string name = trimStr(body.get("name", "").asString());
    if (name.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少空间名"));
        return;
    }
    const JZChatSession who = sessionOf(req);
    const string sid = m_chat->createSpace(name, who.userId);
    if (sid.empty())
    {
        respondJson(client, req, 500, Json::Value("创建空间失败"));
        return;
    }
    m_chat->addMember(sid, "user", who.userId);
    // 每个空间自带一个"总群": 建完就能直接说话, 不用再点一次"新建群聊"
    m_chat->createChannel(sid, "总群", "default");
    chatInvalidateMembers(sid);

    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["id"] = sid;
    respondJson(client, req, 200, j);
}

void JZAgentCliServer::onApiAdminSpaceDetail(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;
    const string sid = req.queryParam("id");
    JZChatSpace sp;
    if (sid.empty() || !m_chat->findSpace(sid, sp))
    {
        respondJson(client, req, 404, Json::Value("空间不存在"));
        return;
    }

    Json::Value j = spaceJson(sp);
    Json::Value members(Json::arrayValue);
    vector<pair<string, string> > ms = m_chat->spaceMembers(sid);
    for (auto &kv : ms)
    {
        Json::Value o(Json::objectValue);
        o["kind"] = kv.first;
        o["refId"] = kv.second;
        if (kv.first == "user")
        {
            JZChatUser u;
            if (m_chat->findUser(kv.second, u))
            {
                o["name"] = u.name;
                o["role"] = u.role;
                o["status"] = u.status;
            }
        }
        else
        {
            Json::Value bot;
            string aid, bid;
            if (findBot(kv.second, bot, aid, bid))
            {
                o["name"] = bot.get("name", bid).asString();
                o["agentId"] = aid;
                o["online"] = m_connByAgent.count(aid) > 0;
            }
        }
        members.append(o);
    }
    j["members"] = members;

    Json::Value chs(Json::arrayValue);
    vector<JZChatChannel> cs = m_chat->listChannels(sid);
    for (auto &c : cs)
        chs.append(channelJson(c));
    j["channels"] = chs;
    respondJson(client, req, 200, j);
}

void JZAgentCliServer::onApiAdminSpaceMembers(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req) || !requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string sid = body.get("spaceId", "").asString();
    JZChatSpace sp;
    if (sid.empty() || !m_chat->findSpace(sid, sp))
    {
        respondJson(client, req, 404, Json::Value("空间不存在"));
        return;
    }

    const Json::Value &add = body["add"];
    if (add.isArray())
    {
        for (Json::ArrayIndex i = 0; i < add.size(); ++i)
        {
            const string kind = add[i].get("kind", "user").asString();
            const string id = add[i].get("id", "").asString();
            if (id.empty())
                continue;
            if (kind == "user")
            {
                JZChatUser u;
                if (!m_chat->findUser(id, u))
                    continue;
            }
            else
            {
                // bot 必须真的在某个 cli 上报的清单里, 否则邀请进去也没人回话
                Json::Value tmp;
                string ta, tb;
                if (!findBot(id, tmp, ta, tb))
                    continue;
            }
            m_chat->addMember(sid, kind, id);
        }
    }
    const Json::Value &del = body["remove"];
    if (del.isArray())
    {
        for (Json::ArrayIndex i = 0; i < del.size(); ++i)
            m_chat->removeMember(sid, del[i].get("kind", "user").asString(),
                                 del[i].get("id", "").asString());
    }
    chatInvalidateMembers(sid);

    Json::Value j(Json::objectValue);
    j["ok"] = true;
    respondJson(client, req, 200, j);
}

void JZAgentCliServer::onApiAdminBots(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;
    Json::Value j(Json::objectValue);
    j["bots"] = allBotsJson();
    respondJson(client, req, 200, j);
}

// ---------------------------------------------------------------------------
// 群聊
// ---------------------------------------------------------------------------
void JZAgentCliServer::chatInvalidateMembers(const string &spaceId)
{
    m_spaceUsers.erase(spaceId);
}

void JZAgentCliServer::chatLoadMembers(const string &spaceId)
{
    vector<string> ids;
    vector<pair<string, string> > ms = m_chat ? m_chat->spaceMembers(spaceId)
                                              : vector<pair<string, string> >();
    for (auto &kv : ms)
    {
        if (kv.first == "user")
            ids.push_back(kv.second);
    }
    m_spaceUsers[spaceId] = ids;
}

string JZAgentCliServer::chatSpaceOfChannel(const string &channelId) const
{
    JZChatChannel c;
    if (!m_chat || !m_chat->findChannel(channelId, c))
        return string();
    return c.spaceId;
}

bool JZAgentCliServer::chatCanSeeChannel(const JZChatSession &s, const string &channelId,
                                         string &spaceId) const
{
    spaceId = chatSpaceOfChannel(channelId);
    if (spaceId.empty() || !s.valid)
        return false;
    if (s.isAdmin())
        return true;
    return m_chat->isSpaceMember(spaceId, s.userId);
}

void JZAgentCliServer::chatBroadcast(const string &spaceId, const string &event,
                                     const Json::Value &v)
{
    if (m_pageStreams.empty() || spaceId.empty())
        return;
    auto it = m_spaceUsers.find(spaceId);
    if (it == m_spaceUsers.end())
    {
        chatLoadMembers(spaceId);
        it = m_spaceUsers.find(spaceId);
    }
    const string chunk = sseChunk(makeSseFrame(event, jsonLine(v)));
    const vector<PageStream> streams = m_pageStreams;
    for (const PageStream &ps : streams)
    {
        if (ps.role == "admin")
        {
            ps.client->write(chunk.data(), (int)chunk.size(), false);
            continue;
        }
        if (it != m_spaceUsers.end() &&
            std::find(it->second.begin(), it->second.end(), ps.userId) != it->second.end())
        {
            ps.client->write(chunk.data(), (int)chunk.size(), false);
        }
    }
}

void JZAgentCliServer::chatTyping(const string &spaceId, const string &channelId,
                                  const string &botKey, const string &botName, bool on)
{
    Json::Value v(Json::objectValue);
    v["channelId"] = channelId;
    v["botKey"] = botKey;
    v["botName"] = botName;
    v["on"] = on;
    chatBroadcast(spaceId, "chat_typing", v);
}

void JZAgentCliServer::onApiChannels(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        respondJson(client, req, 401, Json::Value("未登录"));
        return;
    }

    if (req.methodString() == "GET")
    {
        Json::Value out(Json::arrayValue);
        vector<JZChatSpace> spaces = s.isAdmin() ? m_chat->listSpaces() : m_chat->spacesOfUser(s.userId);
        for (auto &sp : spaces)
        {
            Json::Value o = spaceJson(sp);
            Json::Value chs(Json::arrayValue);
            vector<JZChatChannel> cs = m_chat->listChannels(sp.id);
            for (auto &c : cs)
            {
                Json::Value cj = channelJson(c);
                cj["messageCount"] = m_chat->messageCount(c.id);
                chs.append(cj);
            }
            o["channels"] = chs;
            out.append(o);
        }
        Json::Value j(Json::objectValue);
        j["spaces"] = out;
        respondJson(client, req, 200, j);
        return;
    }

    if (!requirePost(client, req))
        return;
    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string sid = body.get("spaceId", "").asString();
    JZChatSpace sp;
    if (sid.empty() || !m_chat->findSpace(sid, sp))
    {
        respondJson(client, req, 404, Json::Value("空间不存在"));
        return;
    }
    if (!s.isAdmin() && !m_chat->isSpaceMember(sid, s.userId))
    {
        respondJson(client, req, 403, Json::Value("不在该空间"));
        return;
    }
    const string name = trimStr(body.get("name", "").asString());
    if (name.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少群名"));
        return;
    }
    const string cid = m_chat->createChannel(sid, name, "topic");
    Json::Value j(Json::objectValue);
    j["ok"] = !cid.empty();
    j["id"] = cid;
    chatBroadcast(sid, "channel", Json::Value(Json::objectValue));
    respondJson(client, req, cid.empty() ? 500 : 200, j);
}

void JZAgentCliServer::onApiMessages(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        respondJson(client, req, 401, Json::Value("未登录"));
        return;
    }

    if (req.methodString() == "GET")
    {
        const string cid = req.queryParam("channelId");
        string sid;
        if (!chatCanSeeChannel(s, cid, sid))
        {
            respondJson(client, req, 403, Json::Value("无权查看该群聊"));
            return;
        }
        const long long after = req.queryParam("after").empty() ? -1
                              : atoll(req.queryParam("after").c_str());
        const long long before = req.queryParam("before").empty() ? 0
                               : atoll(req.queryParam("before").c_str());
        int limit = atoi(req.queryParam("limit").c_str());
        if (limit <= 0)
            limit = 50;
        vector<JZChatMessage> ms = m_chat->listMessages(cid, after, before, limit);
        Json::Value arr(Json::arrayValue);
        for (auto &m : ms)
            arr.append(messageJson(m));
        Json::Value j(Json::objectValue);
        j["messages"] = arr;
        respondJson(client, req, 200, j);
        return;
    }

    if (!requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string cid = body.get("channelId", "").asString();
    const string text = body.get("text", "").asString();
    string sid;
    if (!chatCanSeeChannel(s, cid, sid))
    {
        respondJson(client, req, 403, Json::Value("无权在该群聊发言"));
        return;
    }
    if (trimStr(text).empty())
    {
        respondJson(client, req, 400, Json::Value("消息不能为空"));
        return;
    }

    // mentions: [{kind:'user'|'bot', id, name}] —— 前端 @ 选人时生成, 服务端不重新解析文本
    Json::Value mentions = body["mentions"];
    if (!mentions.isArray())
        mentions = Json::Value(Json::arrayValue);

    JZChatMessage msg;
    msg.channelId = cid;
    msg.senderKind = "user";
    msg.senderId = s.userId;
    msg.senderName = s.name;
    msg.text = text;
    msg.mentionsJson = jsonLine(mentions);
    string error;
    if (!m_chat->addMessage(msg, error))
    {
        respondJson(client, req, 500, Json::Value(error));
        return;
    }

    Json::Value mj = messageJson(msg);
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["message"] = mj;
    respondJson(client, req, 200, out);
    chatBroadcast(sid, "chat", mj);

    chatDispatchMentions(msg, mentions, s, cid, sid);
}

void JZAgentCliServer::onApiMessageDelete(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid || !requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string id = body.get("id", "").asString();
    JZChatMessage m;
    if (id.empty() || !m_chat->findMessage(id, m))
    {
        respondJson(client, req, 404, Json::Value("消息不存在"));
        return;
    }
    // 管理员可以删任何人的; 普通用户只能删自己的
    if (!s.isAdmin() && m.senderId != s.userId)
    {
        respondJson(client, req, 403, Json::Value("只能删除自己的消息"));
        return;
    }
    m_chat->deleteMessage(id);
    Json::Value v(Json::objectValue);
    v["id"] = id;
    v["channelId"] = m.channelId;
    chatBroadcast(chatSpaceOfChannel(m.channelId), "chat_delete", v);
    respondJson(client, req, 200, Json::Value(""));
}

void JZAgentCliServer::onApiSpaceMembersView(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        respondJson(client, req, 401, Json::Value("未登录"));
        return;
    }
    const string sid = req.queryParam("spaceId");
    JZChatSpace sp;
    if (sid.empty() || !m_chat->findSpace(sid, sp))
    {
        respondJson(client, req, 404, Json::Value("空间不存在"));
        return;
    }
    if (!s.isAdmin() && !m_chat->isSpaceMember(sid, s.userId))
    {
        respondJson(client, req, 403, Json::Value("不在该空间"));
        return;
    }

    Json::Value arr(Json::arrayValue);
    vector<pair<string, string> > ms = m_chat->spaceMembers(sid);
    for (auto &kv : ms)
    {
        Json::Value o(Json::objectValue);
        o["kind"] = kv.first;
        o["refId"] = kv.second;
        if (kv.first == "user")
        {
            JZChatUser u;
            if (m_chat->findUser(kv.second, u))
            {
                o["name"] = u.name;
                o["role"] = u.role;
                o["online"] = true;     // 人在线与否没有可靠的在场信号, 先不装
            }
        }
        else
        {
            Json::Value bot;
            string aid, bid;
            if (findBot(kv.second, bot, aid, bid))
            {
                o["name"] = bot.get("name", bid).asString();
                o["description"] = bot.get("description", "").asString();
                o["agentId"] = aid;
                o["botId"] = bid;
                o["online"] = m_connByAgent.count(aid) > 0;
            }
            else
            {
                o["name"] = kv.second;
                o["online"] = false;
            }
        }
        arr.append(o);
    }
    Json::Value j(Json::objectValue);
    j["members"] = arr;
    respondJson(client, req, 200, j);
}

// ---------------------------------------------------------------------------
// @bot: 派活
// ---------------------------------------------------------------------------
void JZAgentCliServer::chatDispatchMentions(const JZChatMessage &msg, const Json::Value &mentions,
                                            const JZChatSession &who, const string &channelId,
                                            const string &spaceId)
{
    if (!mentions.isArray() || mentions.empty())
        return;

    // 群里最近 20 条作为对话背景(每个 bot 自己还有一份按会话存的上下文, 这里只给"群里刚说的")
    vector<JZChatMessage> recent = m_chat->listMessages(channelId, -1, msg.seq, 20);
    string history;
    for (auto &m : recent)
        history += m.senderName + ": " + m.text + "\n";

    for (Json::ArrayIndex i = 0; i < mentions.size(); ++i)
    {
        if (mentions[i].get("kind", "").asString() != "bot")
            continue;
        const string key = mentions[i].get("id", "").asString();
        Json::Value bot;
        string agentId, botId;
        if (!findBot(key, bot, agentId, botId))
        {
            jzWarning() << "群里 @ 的 bot 不在上报清单里:" << key.c_str();
            continue;
        }
        if (m_connByAgent.count(agentId) == 0)
        {
            Json::Value sys;
            sys["channelId"] = channelId;
            sys["text"] = "「" + bot.get("name", botId).asString() + "」所属的 cli 不在线";
            chatBroadcast(spaceId, "chat_system", sys);
            continue;
        }

        // contextId = 群 + bot: 同一个 bot 在不同群各有自己的记忆, 不会串。
        const string ctxId = "chat-" + channelId + "-" + agentId + "-" + botId;

        string prompt;
        if (!history.empty())
            prompt += "以下是群聊里最近的对话:\n" + history + "\n";
        prompt += "现在 " + who.name + " 在群里 @ 了你, 请直接回答(回复会原样显示在群聊里):\n";
        prompt += msg.text;

        Json::Value body(Json::objectValue);
        body["agentId"] = agentId;
        body["bot"] = botId;
        body["contextId"] = ctxId;
        body["origin"] = "chat";
        body["taskTimeoutMs"] = 900000;
        Json::Value part(Json::objectValue);
        part["text"] = prompt;
        body["message"]["parts"].append(part);

        Json::Value ack;
        string error;
        const int code = submitTask(body, nullptr, ack, error, "chat");
        if (code >= 400)
        {
            Json::Value sys;
            sys["channelId"] = channelId;
            sys["text"] = "派活失败: " + error;
            chatBroadcast(spaceId, "chat_system", sys);
            continue;
        }
        const string taskId = ack.get("id", "").asString();
        if (taskId.empty())
            continue;

        ChatRun run;
        run.taskId = taskId;
        run.channelId = channelId;
        run.spaceId = spaceId;
        run.botKey = key;
        run.agentId = agentId;
        run.botName = bot.get("name", botId).asString();
        run.startedAt = (long long)JZDateTime::currentMSecsSinceEpoch();
        m_chatRuns[taskId] = run;

        chatTyping(spaceId, channelId, key, run.botName, true);
        jzInfo().noquote().nospace() << "群聊派活: " << taskId << " -> " << key
                                     << " (channel=" << channelId << ")";
    }
}

void JZAgentCliServer::chatOnTaskEvent(const string &taskId, const string &type,
                                       const Json::Value &data)
{
    auto it = m_chatRuns.find(taskId);
    if (it == m_chatRuns.end())
        return;
    ChatRun &run = it->second;

    if (type == "reply")
    {
        // reply 的 data.text 是**增量分片**(cli 侧是 m_accumReply += text), 这里逐片累积。
        const string text = data.get("text", "").asString();
        if (text.empty())
            return;
        run.text += text;
        // typing 心跳: 2s 一次, 让群里看到"还在写"
        const long long now = (long long)JZDateTime::currentMSecsSinceEpoch();
        if (now - run.lastTypingMs > 2000)
        {
            run.lastTypingMs = now;
            chatTyping(run.spaceId, run.channelId, run.botKey, run.botName, true);
        }
        return;
    }

    if (type == "thinking" || type == "tool_call" || type == "tool_result" ||
        type == "task_start" || type == "round_start")
    {
        // 群里**不显示**思考与工具调用, 只把它当成"它在忙"的心跳
        const long long now = (long long)JZDateTime::currentMSecsSinceEpoch();
        if (now - run.lastTypingMs > 3000)
        {
            run.lastTypingMs = now;
            chatTyping(run.spaceId, run.channelId, run.botKey, run.botName, true);
        }
        return;
    }

    if (type == "error")
    {
        // error 事件里只有 code/retry 这些机器字段, 没有能直接给人看的文案:
        // 只记一个"失败过", 收尾时没有正文就给一句人话, 细节去任务记录看。
        run.failed = true;
        return;
    }
    // 终态(task_end / taskEnd)由 submitTask 的回包驱动, 见 chatFinishFromResult 的调用点
}

// 任务结束时把累积的回复落成一条群消息。
// ⚠ 不能等 task_end 的 result 再取文本: reply 事件已经是完整积累了, result 只作兜底。
void JZAgentCliServer::chatFinishRun(const string &taskId)
{
    auto it = m_chatRuns.find(taskId);
    if (it == m_chatRuns.end())
        return;
    const ChatRun run = it->second;
    m_chatRuns.erase(it);

    string text = trimStr(run.text);
    if (text.empty())
        text = run.failed ? "（执行失败，详情见任务记录）" : "（没有回复）";

    string agentId, botId;
    splitBotKey(run.botKey, agentId, botId);
    Json::Value links;
    const string normalized = normalizeLinks(text, agentId, botId, links);

    JZChatMessage m;
    m.channelId = run.channelId;
    m.senderKind = "bot";
    m.senderId = run.botKey;
    m.senderName = run.botName;
    m.text = normalized;
    m.taskId = taskId;
    m.linksJson = links.empty() ? string() : jsonLine(links);
    string err;
    if (m_chat->addMessage(m, err))
        chatBroadcast(run.spaceId, "chat", messageJson(m));
    else
        jzWarning() << "群聊消息落盘失败:" << err.c_str();

    chatTyping(run.spaceId, run.channelId, run.botKey, run.botName, false);
    jzInfo().noquote().nospace() << "群聊回帖: " << run.botName << " -> " << run.channelId
                                 << " (" << text.size() << " 字节)";
}

// ---------------------------------------------------------------------------
// 体验页: /site/<agentId>/<botId>/<path>
//   同源静态, 响应头强制 CSP sandbox —— 页面跑在不透明源里, 读不到 cookie,
//   也拿不到 /api/* 的响应(跨源且无 CORS)。这是不开独立端口的唯一理由。
// ---------------------------------------------------------------------------
void JZAgentCliServer::onSiteFile(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        // 体验页本身也要求登录: 它可能包含内部产品设计稿
        respondText(client, req, 401, "需要登录");
        return;
    }

    string rest = req.path();
    if (rest.compare(0, 6, "/site/") == 0)
        rest = rest.substr(6);
    const size_t p1 = rest.find('/');
    if (p1 == string::npos)
    {
        respondText(client, req, 404, "路径不完整");
        return;
    }
    const string agentId = rest.substr(0, p1);
    const size_t p2 = rest.find('/', p1 + 1);
    if (p2 == string::npos)
    {
        respondText(client, req, 404, "路径不完整");
        return;
    }
    const string botId = rest.substr(p1 + 1, p2 - p1 - 1);
    string rel = rest.substr(p2 + 1);
    if (rel.empty())
        rel = "index.html";

    // bot 的目录 = agent rootDir + bots[].dir
    Json::Value bot;
    string aid, bid;
    if (!findBot(botKeyOf(agentId, botId), bot, aid, bid))
    {
        respondText(client, req, 404, "bot 不存在");
        return;
    }
    string agentRoot;
    auto ci = m_connByAgent.find(agentId);
    if (ci != m_connByAgent.end())
    {
        auto oi = m_onlineByConn.find(ci->second);
        if (oi != m_onlineByConn.end())
            agentRoot = oi->second.rootDir;
    }
    if (agentRoot.empty())
    {
        auto ki = m_known.find(agentId);
        if (ki != m_known.end())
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
    resp.setHeader("Content-Security-Policy",
                   "sandbox allow-scripts allow-forms allow-popups; "
                   "default-src 'self' data: blob: 'unsafe-inline' 'unsafe-eval'; "
                   "img-src 'self' data: blob: https: http:; "
                   "style-src 'self' data: 'unsafe-inline'; "
                   "font-src 'self' data: https: http:;");
    resp.setHeader("X-Content-Type-Options", "nosniff");
    client->response(resp, req);
}
