// JZStreamModule 实现 —— 见 JZStreamModule.h。
#include "JZStreamModule.h"

#include "JZAgentHttpServer.h"
#include "JZAuthModule.h"        // sessionOf(常连要复核会话)
#include "JZHttpUtil.h"
#include "JZHttpServer.h"
#include "JZPlatform.h"
#include "JZDateTime.h"
#include "JZTimer.h"
#include "JZDebug.h"

using namespace std;

// 关连后"还算在线"的宽限期: 同一标签页跳转控制台是旧连先断、新连后建, 中间有几百毫秒空档。
// 超时后由 flushUserOfflineStates() 确认真离线(见 JZChatModule)。
static const int64_t kPresenceGraceMs = 3000;

JZStreamModule::JZStreamModule(JZServerContext *ctx, JZAgentHttpServer *srv, JZObject *parent)
    : JZServerModule(ctx, srv, parent)
{
    // SSE 保活: 长任务没有事件时, 代理/浏览器可能把空闲连接掐掉
    m_keepaliveTimer = new JZTimer(this);
    connect(&m_keepaliveTimer->sigTimeout, this, [this]() { sendKeepalive(); });
    m_keepaliveTimer->start(15000);
}

JZStreamModule::~JZStreamModule()
{
    delete m_keepaliveTimer;
    m_keepaliveTimer = nullptr;
}

void JZStreamModule::onApiEvents(JZHttpServerClient *client, const JZHttpRequest &req)
{
    openPageStream(client, req);
}

void JZStreamModule::openPageStream(JZHttpServerClient *client, const JZHttpRequest &req)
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
    const JZChatSession s = m_srv->auth()->sessionOf(req);
    const string token = m_srv->auth()->sessionTokenOf(req);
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
    JZPageStream ps;
    ps.client = client;
    ps.userId = s.userId;
    ps.role = s.role;
    ps.tokenHash = jzAuthHashToken(token);
    m_streams.push_back(ps);
    connect(static_cast<JZSignal<JZObject*>*>(&client->sigDestroyed), this,
            [this, client](JZObject *) { removePageStream(client); });
    // 这个人上线了: 推一份成员在线表(聊天页/控制台开着 = 在群聊里在线)。
    // 记下的"刚失去常连"立刻撤销 —— 同一标签页跳转时新连会在宽限期内补上。
    if (!s.userId.empty())
    {
        noteUserGone(s.userId, false);
        m_srv->chat()->chatPushUserStateToSpaces(s.userId);
    }

    // 握手帧: 连上先给一份当前快照(重连后不必等下一次变化)
    // ⚠ agent 清单(含 rootDir/model)只给管理员: 普通用户只有群聊, 不该看到机器信息。
    Json::Value hello(Json::objectValue);
    hello["kind"] = "hello";
    hello["at"] = (Json::Int64)JZDateTime::currentMSecsSinceEpoch();
    hello["agents"] = s.isAdmin() ? m_ctx->cliLink->onlineAgentsJson() : Json::Value(Json::arrayValue);
    const string chunk = sseChunk(makeSseFrame("hello", toJsonLine(hello)));
    client->write(chunk.data(), (int)chunk.size(), false);

    // SSE 常连不会走 sendFinished(靠连接关闭析构), 别把整条长连存活时长记成慢请求:
    // 握手帧下发即视为本次请求完成, 主动让 server 收尾并删除计时器(只记建连耗时)。
    if (JZHttpServer *srv = jzobject_cast<JZHttpServer *>(client->parent()))
        srv->finishReqTimer(client);
}

void JZStreamModule::removePageStream(JZHttpServerClient *client)
{
    // 这个人的所有常连可能不止一条(多标签页/控制台+群聊页), 只有最后一条关了才算离线,
    // 所以先摘干净再按 userId 重算一遍推给各空间。
    set<string> gone;
    for (auto it = m_streams.begin(); it != m_streams.end();)
    {
        if (it->client == client)
        {
            if (!it->userId.empty())
                gone.insert(it->userId);
            it = m_streams.erase(it);
        }
        else
            ++it;
    }
    // 不在这里立刻推"离线": 关页面/跳转控制台是"旧连先断、新连后建", 立刻推会让群里
    // 看到一次无意义的闪断。先记账, 宽限期过后由 flushUserOfflineStates() 确认。
    for (const string &uid : gone)
    {
        bool stillOnline = false;
        for (const JZPageStream &ps : m_streams)
            if (ps.userId == uid)
            {
                stillOnline = true;
                break;
            }
        if (!stillOnline)
            noteUserGone(uid, true);
    }
}

void JZStreamModule::noteUserGone(const string &userId, bool gone)
{
    if (userId.empty())
        return;
    if (gone)
        m_userGoneMs[userId] = (int64_t)JZPlatform::getTickCountMs();
    else
        m_userGoneMs.erase(userId);
}

// 网页长连不走"每请求鉴权": 连接建立后就一直推。会话失效后那条流还活着的话,
// 被顶掉的页面会继续收到所有推送 —— 所以在登录成功处立即复核一次, 再由 15s 心跳兜底。
void JZStreamModule::kickStalePageStreams(const string &reasonArg, const string &onlyUserId)
{
    if (m_streams.empty() || !m_ctx->chat)
        return;
    const string reason = reasonArg.empty() ? "revoked" : reasonArg;
    const string message = reason == "password_changed"
                               ? "密码已修改，请重新登录"
                               : "账号在别处登录, 当前会话已失效";
    const vector<JZPageStream> streams = m_streams;   // 拷贝: 关流会改容器
    for (const JZPageStream &ps : streams)
    {
        if (!ps.client)
            continue;
        if (!onlyUserId.empty() && ps.userId != onlyUserId)
            continue;
        JZChatUser u;
        if (!ps.tokenHash.empty() && m_ctx->chat->findSessionUser(ps.tokenHash, u))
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

void JZStreamModule::broadcastPageEvent(const string &name, const Json::Value &v)
{
    if (m_streams.empty())
        return;
    // 这里只走管理面事件(task/deleted/agents): 普通成员页面不消费, 也不能看到
    // 别人的任务状态/事件预览。群聊事件由 chatBroadcast 按 space_members 过滤。
    const string chunk = sseChunk(makeSseFrame(name, toJsonLine(v)));
    const vector<JZPageStream> streams = m_streams;   // 拷贝: 写失败可能回收
    for (const JZPageStream &ps : streams)
    {
        if (ps.role == "admin" || ps.role == "superadmin")
            ps.client->write(chunk.data(), (int)chunk.size(), false);
    }
}

void JZStreamModule::broadcastPageEventToUser(const string &userId, const string &name,
                                              const Json::Value &v)
{
    if (m_streams.empty() || userId.empty())
        return;
    const string chunk = sseChunk(makeSseFrame(name, toJsonLine(v)));
    const vector<JZPageStream> streams = m_streams;   // 拷贝: 写失败可能回收
    for (const JZPageStream &ps : streams)
    {
        // 只认这条 SSE 建立时的会话用户, 不认请求参数 —— 防串号/越权看别人的工作区。
        if (ps.userId == userId)
            ps.client->write(chunk.data(), (int)chunk.size(), false);
    }
}

void JZStreamModule::broadcastAgentEvent()
{
    Json::Value v(Json::objectValue);
    v["kind"] = "agents";
    v["agents"] = m_ctx->cliLink->onlineAgentsJson();
    // 群聊页不需要, 也不该暴露机器的目录/模型; 与 task/deleted 共用 admin 过滤
    broadcastPageEvent("agents", v);
}

set<string> JZStreamModule::onlineUserIds() const
{
    set<string> ids;
    for (const JZPageStream &ps : m_streams)
        if (!ps.userId.empty())
            ids.insert(ps.userId);
    // 宽限期内的"刚断连"也算在线(等新连补上); 超时后由 flushUserOfflineStates() 确认离线
    const int64_t now = (int64_t)JZPlatform::getTickCountMs();
    for (const auto &kv : m_userGoneMs)
        if (now - kv.second < kPresenceGraceMs)
            ids.insert(kv.first);
    return ids;
}

vector<string> JZStreamModule::takeConfirmedOfflineUsers()
{
    vector<string> offline;
    if (m_userGoneMs.empty())
        return offline;
    const int64_t now = (int64_t)JZPlatform::getTickCountMs();
    for (auto it = m_userGoneMs.begin(); it != m_userGoneMs.end();)
    {
        if (now - it->second < kPresenceGraceMs)
        {
            ++it;
            continue;
        }
        const string uid = it->first;
        it = m_userGoneMs.erase(it);
        bool still = false;
        for (const JZPageStream &ps : m_streams)
            if (ps.userId == uid)
            {
                still = true;
                break;
            }
        if (!still)
            offline.push_back(uid);
    }
    return offline;
}

void JZStreamModule::sendKeepalive()
{
    if (m_streams.empty())
        return;
    const string chunk = sseChunk(": keepalive\n\n");
    for (const JZPageStream &ps : m_streams)
        ps.client->write(chunk.data(), (int)chunk.size(), false);
    // 顺便复核网页长连的会话(改密/删号/被顶号都会让 token 失效)
    kickStalePageStreams();
}