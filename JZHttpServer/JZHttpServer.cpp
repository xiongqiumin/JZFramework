#include <chrono>
#include <string>
#include "JZHttpServer.h"
#include "JZLog.h"
#include "JZApplication.h"
#include "JZDebug.h"
#include "JZStd.h"
#include "JZPlatform.h"
#include "JZThread.h"
#include "mongoose.h"

using namespace std;

// -------- JZHttpReqTimer --------
// 当前请求计时器按线程隔离: 每个 handler 都在 client 所属线程同步跑, SlowReqGuard 读本线程的即可。
// 全程主线程事件循环, 无锁。
namespace {
thread_local JZHttpReqTimer *g_curTimer = nullptr;
}

JZHttpReqTimer::JZHttpReqTimer(std::string uri)
    : m_uri(std::move(uri)), m_t0(JZPlatform::getTickCountMs()), m_last(m_t0)
{
}

void JZHttpReqTimer::addStep(const std::string &name, long long ms, long long now)
{
    JZHttpReqStep s;
    s.name = name;
    s.ms = ms;
    s.totalMs = now - m_t0;
    m_steps.push_back(std::move(s));
    m_last = now;
}

void JZHttpReqTimer::mark(const std::string &name)
{
    if (m_finished)
        return;
    const long long now = JZPlatform::getTickCountMs();
    addStep(name, now - m_last, now);
}

void JZHttpReqTimer::beginStep(const std::string &name)
{
    if (m_finished)
        return;
    m_open.push_back({name, JZPlatform::getTickCountMs()});
}

void JZHttpReqTimer::endStep(const std::string &name)
{
    if (m_finished)
        return;
    // 从栈顶找同名步(通常就是栈顶), 结算耗时
    for (int i = (int)m_open.size() - 1; i >= 0; --i)
    {
        if (m_open[i].name != name)
            continue;
        const long long now = JZPlatform::getTickCountMs();
        addStep(name, now - m_open[i].t0, now);
        m_open.erase(m_open.begin() + i);
        return;
    }
}

long long JZHttpReqTimer::totalMs() const
{
    return m_totalMs >= 0 ? m_totalMs : (JZPlatform::getTickCountMs() - m_t0);
}

string JZHttpReqTimer::stepsSummary() const
{
    string out;
    for (const auto &s : m_steps)
    {
        if (!out.empty())
            out += ",";
        out += s.name + "=" + to_string(s.ms) + "ms";
    }
    return out;
}

void JZHttpReqTimer::finish()
{
    if (m_finished)
        return;
    const long long now = JZPlatform::getTickCountMs();
    // 结算还没 end 的步(如 handler 内 respondJson 触发 sendFinished 早于 SlowReqGuard 析构)
    for (const auto &s : m_open)
        addStep(s.name, now - s.t0, now);
    m_open.clear();
    m_finished = true;
    m_totalMs = now - m_t0;
    if (m_hook)
        m_hook(*this);
}

JZHttpReqTimer *JZHttpReqTimer::currentTimer()
{
    return g_curTimer;
}

void JZHttpReqTimer::setCurrentTimer(JZHttpReqTimer *timer)
{
    g_curTimer = timer;
}

// 判断 HTTP 响应头是否"自定界": 含 Content-Length 或 Transfer-Encoding: chunked 时为 true。
// 不自定界的响应(如 SSE 流式, 无 Content-Length)在 HTTP/1.1 keep-alive 下客户端无法判断
// 响应何时结束, 只能靠关闭连接来界定 —— 因此 sendFinished() 应自动关闭连接。
static bool headIsDelimited(const std::string &head)
{
    // 只做 ASCII 小写: 头名本来就是 ASCII; 不能整串按码点转码 —— 一旦头里混进
    // 非 UTF-8 字节(压缩体/二进制 body)整串转换会失败返回空, 于是"有 Content-Length"
    // 被判成"不自定界", 响应后连接被关, 下一个 keep-alive 请求就 ConnectError。
    std::string h = head;
    for (size_t i = 0; i < h.size(); i++)
    {
        if (h[i] >= 'A' && h[i] <= 'Z')
            h[i] = (char)(h[i] - 'A' + 'a');
    }
    if (h.find("content-length:") != std::string::npos)
        return true;
    size_t te = h.find("transfer-encoding:");
    if (te != std::string::npos && h.find("chunked", te) != std::string::npos)
        return true;
    return false;
}

JZHttpServerClient::JZHttpServerClient(JZObject* parent) 
    : JZNetObject(parent)
{
    m_conn = INVALID_NET_HANDLE;
    m_responseStarted = false;
    m_responseDelimited = true;
}

JZHttpServerClient::~JZHttpServerClient()
{
    // 连接中途断开(没走到 sendFinished)也要通知 server 收尾, 避免计时器残留在拥有表里。
    if (JZHttpServer *server = jzobject_cast<JZHttpServer *>(parent()))
        server->finishReqTimer(this);
    closeConn(false);
}

void JZHttpServerClient::onNetEvent(JZNetResEvent* event)
{
    JZHttpServer* server = jzobject_cast<JZHttpServer*>(parent());
    if (!server) 
        return;

    // 流式响应：上一次写入已落 socket，回调 handler 继续写下一块
    if (m_handle)
        m_handle->onNetEvent(this, event);

    if (event->event == JZ_NET_EV_HTTP_MSG)
    {
        server->onHttpMessage(this, event->binData);
    }
    else if (event->event == JZ_NET_EV_WRITE)
    {        
    }
    else if (event->event == JZ_NET_EV_CLOSE)
    {
        m_handle = nullptr;
        deleteLater();
    }
}

void JZHttpServerClient::setHandle(JZHttpHandler* handle)
{
    m_handle = handle;
}

void JZHttpServerClient::sendFinished()
{
    // client 结束统一在这里通知 server 收尾(finish + 删除计时器);
    // 同步/异步回包都走这里, 未 end 的 step 由 finish() 强制结算。
    if (JZHttpServer *server = jzobject_cast<JZHttpServer *>(parent()))
        server->finishReqTimer(this);

    JZNetReqEvent* req = new JZNetReqEvent();
    req->netCmd = JZNetReqEvent::Net_HttpReplyFinish;
    req->conn = m_conn;
    postReqEvent(req);

    // 连接是否关闭:
    //  - 请求未要求 keep-alive, 或
    //  - 响应不自定界(无 Content-Length 也无 chunked, 如 SSE 流式)→ 只能靠关闭连接界定响应结束
    // 否则(有 Content-Length 的普通响应)保持 keep-alive 复用连接。无需业务代码手动干预。
    if (!m_keepAlive || !m_responseDelimited)
        closeConn(false);
}

void JZHttpServerClient::response(const JZByteArray& buffer)
{
    write(buffer.data(), buffer.size(), true);        
}

void JZHttpServerClient::response(const JZHttpRespone& resp, const JZHttpRequest& req)
{
    JZHttpRespone r(resp);
    r.applyContentEncoding(req.header("Accept-Encoding"));
    response(r.toByteArray());
}

void JZHttpServerClient::write(const JZByteArray& data, bool is_finish)
{
    write(data.data(), data.size(), is_finish);    
}

void JZHttpServerClient::write(const char *data, int size, bool is_finish)
{
    // 首次写入时解析响应头, 判定响应是否自定界(决定是否在 sendFinished 时关闭连接)。
    // 头通常随首段写入一次性到达(普通响应头+体合一, SSE 响应头单独一段); 若被拆分则累积到收全再判定。
    if (!m_responseStarted)
    {
        m_headAccum.append(data, size);
        auto pos = m_headAccum.find("\r\n\r\n");
        if (pos != std::string::npos)
        {
            // 只把头(到 \r\n\r\n 为止)拿去判定: m_headAccum 累积的是整块数据,
            // 后面可能紧跟二进制 body(压缩响应), 整块一起转小写会失败
            m_responseDelimited = headIsDelimited(m_headAccum.substr(0, pos + 4));
            m_responseStarted = true;
            m_headAccum.clear();
        }
    }

    writeConn(WriteBin, data, size);
    if (is_finish)
    {
        sendFinished();
    }
}

//JZHttpServer
JZHttpServer::JZHttpServer(JZObject* parent)
    :JZNetObject(parent)
{   
    m_conn = INVALID_NET_HANDLE;        
}

JZHttpServer::~JZHttpServer()
{    
    close();    
}

bool JZHttpServer::isListening() const
{
    // m_conn 为 uint64 连接句柄，显式转为 bool 语义，避免误用其数值
    return m_conn != INVALID_NET_HANDLE;
}

bool JZHttpServer::listen(int port)
{    
    return listen("0.0.0.0", port);
}

bool JZHttpServer::listen(std::string ip, int port)
{    
    char ip_addr[32];
    sprintf(ip_addr, "%s:%d", ip.c_str(), port);    

    JZSocketInfo info;
    info.url = ip_addr;
    info.type = JZSocketInfo::HttpServer;
    m_conn = openConn(info);
    if (!m_conn)
        return false;                    
    
    return true;
}

void JZHttpServer::close()
{
    if (m_conn)
    {
        closeConn(false);
        m_conn = INVALID_NET_HANDLE;
    }
}

void JZHttpServer::setAuthFilter(std::function<bool(JZHttpServerClient *, const JZHttpRequest &)> filter)
{
    m_authFilter = std::move(filter);
}

void JZHttpServer::addRoute(const std::string& path, JZHttpHandler* handler)
{
    JZ_ASSERT(!handler->parent() || handler->parent() == this);
    handler->setParent(this);
    m_route.addRoute(path, handler);
}

JZNetObject* JZHttpServer::onAccept(uint64_t conn, const JZNetAddr &addr)
{
    JZHttpServerClient* client = new JZHttpServerClient(this);
    client->m_conn = conn;
    client->m_connType = JZSocketInfo::HttpClientServer;
    client->moveToThread(this->thread());
    client->setConnAddr(addr);      // 请求对象/JS 侧 req.remoteAddress 都靠它
    return client;
}

void JZHttpServer::onHttpMessage(JZHttpServerClient* client, const JZByteArray& buffer)
{
    struct mg_http_message hm;
    int parse_result = mg_http_parse((const char*)buffer.data(), buffer.size(), &hm);

    // 提取客户端支持的压缩编码，供错误响应压缩使用
    std::string accept_encoding;
    struct mg_str* ae = mg_http_get_header(&hm, "Accept-Encoding");
    if (ae)
        accept_encoding = std::string(ae->buf, ae->len);
    
    if (parse_result <= 0)
    {
        JZHttpRespone response;
        response.setStatusCode(400);
        response.setText("Bad Request");
        response.applyContentEncoding(accept_encoding);
        client->response(response.toByteArray());
        return;
    }

    // 判断 keep-alive: HTTP/1.1 默认 keep-alive，除非 Connection: close
    client->m_keepAlive = true;
    struct mg_str *conn_hdr = mg_http_get_header(&hm, "Connection");
    if (conn_hdr)
    {
        std::string conn_val(conn_hdr->buf, conn_hdr->len);
        if (conn_val == "close" || conn_val == "Close")
            client->m_keepAlive = false;
    }

    // 每个请求(keep-alive 会复用同一 client 对象)重置响应自定界判定状态
    client->m_responseStarted = false;
    client->m_responseDelimited = true;
    client->m_headAccum.clear();

    JZHttpRequest request;
    
    std::string method(hm.method.buf, hm.method.len);
    request.setMethodString(method);
    
    std::string uri(hm.uri.buf, hm.uri.len);
    request.setPath(uri);

    std::string query(hm.query.buf, hm.query.len);
    request.setQuery(query);   // 内部自动解析并填充 queryParam() / queryParams()
    
    for (int i = 0; i < MG_MAX_HTTP_HEADERS; i++)
    {
        if (hm.headers[i].name.buf != nullptr && hm.headers[i].name.len > 0)
        {
            std::string name(hm.headers[i].name.buf, hm.headers[i].name.len);
            std::string value(hm.headers[i].value.buf, hm.headers[i].value.len);
            request.setHeader(name, value);
        }
    }
    
    if (hm.body.buf != nullptr && hm.body.len > 0)
    {
        JZByteArray body(hm.body.buf, hm.body.len);
        request.setBody(body);
    }

    // 来源地址只报**事实**: TCP 对端地址。X-Forwarded-For 是客户端可完全控制的头,
    // "要不要相信它"是**部署策略**(前面有没有反代、端口是否只对反代可达), 属应用层决策
    // (例: agent_cli server 的 http.trustProxy)。框架替应用做这个决定, 等于把
    // "谁都能伪装来源"变成默认行为 —— 按 IP 的失败封禁会因此形同虚设。
    // 需要 XFF 的场合在 handler 里自己读 req.header("X-Forwarded-For")。
    request.setRemoteAddr(client->peerIp());

    // 多步请求计时器: server 创建并拥有(存 m_reqTimers), client 只持裸指针。
    // client 结束(sendFinished / 析构)时调 finishReqTimer 收尾并删除;
    // 同步/异步/SSE 长连都由这一条出口统一 finish, totalMs 覆盖整个请求生命周期。
    // 注意 SSE 长连: handler 返回时连接未结束, 计时器留在 m_reqTimers, 直到流关闭才 finish
    // (此时 totalMs 会是长连存活时长 —— 若不想把长连记成慢请求, 可在 SSE handler 里 mark/finish)。
    auto timer = std::unique_ptr<JZHttpReqTimer>(new JZHttpReqTimer(uri));
    timer->setHook(m_requestTimingHook);
    JZHttpReqTimer *rawTimer = timer.get();
    m_reqTimers[client] = std::move(timer);
    client->setReqTimer(rawTimer);
    JZHttpReqTimer::setCurrentTimer(rawTimer);
    struct CurGuard
    {
        ~CurGuard() { JZHttpReqTimer::setCurrentTimer(nullptr); }
    } curGuard;

    // 鉴权: 分发之前拦一道(见 setAuthFilter)
    if (m_authFilter && !m_authFilter(client, request))
        return;

    JZHttpHandler* handler = nullptr;
    std::map<std::string, std::string> params;
    
    if (m_route.match(uri, handler, params))
    {
        for (const auto& param : params)
        {
            request.setParam(param.first, param.second);
        }
        
        handler->handle(client, request);
    }
    else
    {
        JZHttpRespone response;
        response.setStatusCode(404);
        response.setText("Not Found");
        response.applyContentEncoding(request.header("Accept-Encoding"));
        client->response(response.toByteArray());
    }
}

void JZHttpServer::finishReqTimer(JZHttpServerClient *client)
{
    auto it = m_reqTimers.find(client);
    if (it == m_reqTimers.end())
        return;
    std::unique_ptr<JZHttpReqTimer> timer = std::move(it->second);
    m_reqTimers.erase(it);
    client->setReqTimer(nullptr);
    // finish 内部会回调 hook(此时 timer 仍存活); 之后再随 unique_ptr 析构。
    timer->finish();
}

void JZHttpServer::onNetEvent(JZNetResEvent* event)
{

}