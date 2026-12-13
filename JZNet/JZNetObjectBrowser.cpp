// =============================================================================
// JZNetObject —— 浏览器(WASM)实现
//
// 与 JZNetObject.cpp(Windows, mongoose + 真 socket)是**同一组类**的另一种传输实现:
//   * 类定义、事件枚举、上层 API 全部不变(见 JZNetObject.h);
//   * socket/事件循环交给浏览器: HTTP -> fetch, WebSocket -> WebSocket, 见 browser/jz_net_bridge.js;
//   * mongoose 仍然编进来, 但只当**协议解析库**用(MG_ENABLE_SOCKET=0): 解析上层拼好的
//     HTTP 请求报文, 拿 method/uri/headers/body 去喂 fetch。
//
// ⚠ 线程模型(这里是最容易写错的地方): wasm 构建是 -pthread + -sPROXY_TO_PTHREAD,
//   main() 与所有 JZThread 都跑在 **worker**, 而**浏览器主线程**才是唯一能碰 DOM/WebSocket、
//   也是 JZNet 桥(jz_net_bridge.js)所在的上下文。业务线程在 wasm 里阻塞等事件
//   (`JZThread::waitEvents` -> Atomics.wait), 在自己线程里 new WebSocket 的话:
//   socket 的事件只会投给创建它的 worker, 而那个 worker 的 JS 任务队列已被 wasm 冻住,
//   于是 onopen/onerror 永远不来(实测: 桥打得出 wsOpen 日志, 之后一片静默)。
//   ⇒ C++ -> JS 一律经 MAIN_THREAD_EM_ASM 落到主线程执行(与 JZWidget 的 JZBrowser 桥同款);
//     JS -> C++ 仍走 jz_net_on_event(主线程内 ccall 进共享内存), 再唤醒阻塞的网络线程。
//
// 为什么 HTTP 只需要一个 READ 事件: 上层 JZNetworkAccessManager 自己用 mg_http_parse 解析
// 原始响应字节(见它的 onNetEvent 注释), 所以这里只要把 JS 桥拼好的响应头 + body 分块
// 原样投成 JZ_NET_EV_READ 即可, 不需要构造 JZ_NET_EV_HTTP_MSG。
//
// 不支持(浏览器没有对应能力): 裸 TCP / UDP / 监听服务端 / 自定义 TLS 证书 / 半关闭 /
// 主动 ping / 下行限速。遇到这些类型直接给上层 ERROR, 不做静默降级。
// =============================================================================
#if defined(__EMSCRIPTEN__)

#include "JZNetObject.h"
#include "JZApplication.h"   // jzApp
#include "JZDebug.h"         // jzWarning
#include "JZWebSocket.h"     // JZWsResData
#include "JZUrl.h"
#include "JZPlatform.h"
#include "JZScopeGuard.h"
#include "mongoose.h"        // mg_http_parse / MG_MAX_HTTP_HEADERS (只当解析库用)

#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <string.h>
#include <stdlib.h>

#include "json/json.h"       // HTTP 头的 name/value -> JSON(主线程那侧按 JSON.parse 取)

#include <emscripten.h>
#include <emscripten/val.h>

using emscripten::val;

// 与原实现同名的全局(定义在 JZNetObject.cpp, wasm 构建里由本文件提供)
int JZNET_MAX_RECV = -1;
int JZNET_MAX_SEND = -1;

static JZNetConfig g_netConfig;
static JZNetThread *g_netThread = nullptr;

// ---- JS 桥 -> C++ 的事件种类(与 browser/jz_net_bridge.js 的 K 一一对应) ----
enum JzBrowserNetKind
{
    JZ_BEV_HTTP_HEAD = 1,
    JZ_BEV_HTTP_BODY = 2,
    JZ_BEV_HTTP_DONE = 3,
    JZ_BEV_HTTP_ERROR = 4,
    JZ_BEV_WS_OPEN = 5,
    JZ_BEV_WS_MSG = 6,
    JZ_BEV_WS_CLOSE = 7,
    JZ_BEV_WS_ERROR = 8,
};

struct BrowserNetEvent
{
    int kind = 0;
    uint64_t conn = 0;
    std::string data;
    int code = 0;
};

static std::deque<BrowserNetEvent> g_browserEvents;
static std::mutex g_browserEventsMutex;

// 连接 id -> 附加信息(基地址 / 是否 ws)。
// 放文件级而不进 JZNetThread::ConnInfo: 那个结构体是头文件里的公共形状(带 mg_connection*),
// 改它会影响 Windows 构建。
struct BrowserConnExtra
{
    std::string origin;   // scheme://host[:port]
    bool ws = false;
};

static std::map<uint64_t, BrowserConnExtra> g_connExtra;
static uint64_t g_nextConnId = 1;

// JS 桥调这个函数把事件塞进队列(**主线程**上执行); 网络线程的 8ms pump 再转成
// JZNetResEvent 投给上层。这里顺手唤醒那个线程: 它正阻塞在 waitEvents 里,
// 不叫醒的话事件要等下一个定时器边界才被取走。
extern "C" EMSCRIPTEN_KEEPALIVE void jz_net_on_event(int kind, int conn, const char *data, int len, int code)
{
    BrowserNetEvent e;
    e.kind = kind;
    e.conn = (uint64_t)(uint32_t)conn;
    e.code = code;
    if (data && len > 0)
        e.data.assign(data, (size_t)len);

    {
        std::lock_guard<std::mutex> lock(g_browserEventsMutex);
        g_browserEvents.push_back(std::move(e));
    }

    if (g_netThread)
        g_netThread->wakeUpNet();
}

static val jsNet()
{
    return val::global("JZNet");
}

// =============================================================================
// 主线程侧: 只有这里能碰 JS 桥。下面这批 extern "C" 只由 worker 经
// MAIN_THREAD_EM_ASM 调用(与 JZWidget 的 jzBrowserMain* 同款)。
// 字符串/字节缓冲的所有权**: 传进来的 char* 由主线程侧 free —— MAIN_THREAD_EM_ASM
// 是异步投递, worker 那边一返回就释放堆块的话主线程会读到已释放内存。
// =============================================================================
extern "C"
{
EMSCRIPTEN_KEEPALIVE void jzNetMainWsOpen(int conn, char *url, char *proto)
{
    jsNet().call<void>("wsOpen", (unsigned)conn, std::string(url ? url : ""),
                       std::string(proto ? proto : ""));
    free(url);
    free(proto);
}

EMSCRIPTEN_KEEPALIVE void jzNetMainHttpRequest(int conn, char *method, char *url,
                                               char *headersJson, char *body, int bodyLen)
{
    val b = val::undefined();
    if (body && bodyLen > 0)
        b = val(emscripten::typed_memory_view((size_t)bodyLen, reinterpret_cast<unsigned char *>(body)));

    jsNet().call<void>("httpRequest", (unsigned)conn, std::string(method ? method : ""),
                       std::string(url ? url : ""), std::string(headersJson ? headersJson : "{}"), b);
    free(method);
    free(url);
    free(headersJson);
    free(body);
}

EMSCRIPTEN_KEEPALIVE int jzNetMainWsSend(int conn, char *data, int len, int isBin)
{
    val d = val(emscripten::typed_memory_view((size_t)len, reinterpret_cast<unsigned char *>(data)));
    int ok = jsNet().call<bool>("wsSend", (unsigned)conn, d, isBin != 0) ? 1 : 0;
    free(data);
    return ok;
}

EMSCRIPTEN_KEEPALIVE void jzNetMainAbort(int conn)
{
    jsNet().call<void>("abort", (unsigned)conn);
}
}

// =============================================================================
// worker 侧: 把调用投到主线程。参数要自己拷进堆(见上面所有权说明)。
// =============================================================================
static char *jzDupCStr(const std::string &s)
{
    char *p = (char *)malloc(s.size() + 1);
    if (!p)
        return nullptr;
    memcpy(p, s.c_str(), s.size() + 1);
    return p;
}

static void jsOpenWs(uint32_t conn, const std::string &url, const std::string &proto)
{
    char *u = jzDupCStr(url);
    char *p = jzDupCStr(proto);
    if (!u)
        return;
    // wasm 导出在 JS 侧叫 _名字(与 JZWidget 的 _jzBrowserMainCall 同一套)
    MAIN_THREAD_EM_ASM({ _jzNetMainWsOpen($0, $1, $2); }, (int)conn, u, p);
}

static void jsHttpRequest(uint32_t conn, const std::string &method, const std::string &url,
                          const std::string &headersJson, const char *body, int bodyLen)
{
    char *m = jzDupCStr(method);
    char *u = jzDupCStr(url);
    char *h = jzDupCStr(headersJson);
    char *b = nullptr;
    if (body && bodyLen > 0)
    {
        b = (char *)malloc((size_t)bodyLen);
        if (b)
            memcpy(b, body, (size_t)bodyLen);
    }
    MAIN_THREAD_EM_ASM({ _jzNetMainHttpRequest($0, $1, $2, $3, $4, $5); },
                       (int)conn, m, u, h, b, bodyLen);
}

static void jsSendWs(uint32_t conn, const char *data, int len, bool isBin)
{
    char *d = nullptr;
    if (data && len > 0)
    {
        d = (char *)malloc((size_t)len);
        if (!d)
            return;
        memcpy(d, data, (size_t)len);
    }
    MAIN_THREAD_EM_ASM({ _jzNetMainWsSend($0, $1, $2, $3); }, (int)conn, d, len, isBin ? 1 : 0);
}

static void jsAbort(uint32_t conn)
{
    MAIN_THREAD_EM_ASM({ _jzNetMainAbort($0); }, (int)conn);
}

static std::string originOf(const std::string &url)
{
    JZUrl u(url);
    std::string s = u.scheme() + "://" + u.host();
    bool def = (u.scheme() == "http" && u.port() == 80) ||
               (u.scheme() == "https" && u.port() == 443) ||
               (u.scheme() == "ws" && u.port() == 80) ||
               (u.scheme() == "wss" && u.port() == 443);
    if (!def)
        s += ":" + std::to_string(u.port());
    return s;
}

// 从上层拼的握手头里挑出 Sec-WebSocket-Protocol 当子协议。
// 浏览器不允许自定义握手头, 其余 header(含 Authorization)在这里被丢弃 —— 要鉴权只能
// 把 token 放 URL query 或子协议里, 见 docs。
static std::string wsProtocolsOf(const JZSocketInfo &info)
{
    std::string ext = info.websocketExt;
    std::string key = "sec-websocket-protocol:";
    std::string lower = str_toLower(ext);
    size_t pos = lower.find(key);
    if (pos == std::string::npos)
        return std::string();

    size_t start = pos + key.size();
    size_t end = ext.find("\r\n", start);
    std::string v = (end == std::string::npos) ? ext.substr(start) : ext.substr(start, end - start);
    return str_trimmed(v);
}

const char *netEventString(int event)
{
    switch (event)
    {
    case JZ_NET_EV_ERROR:     return "JZ_NET_EV_ERROR";
    case JZ_NET_EV_OPEN:      return "JZ_NET_EV_OPEN";
    case JZ_NET_EV_POLL:      return "JZ_NET_EV_POLL";
    case JZ_NET_EV_RESOLVE:   return "JZ_NET_EV_RESOLVE";
    case JZ_NET_EV_CONNECT:   return "JZ_NET_EV_CONNECT";
    case JZ_NET_EV_ACCEPT:    return "JZ_NET_EV_ACCEPT";
    case JZ_NET_EV_TLS_HS:    return "JZ_NET_EV_TLS_HS";
    case JZ_NET_EV_READ:      return "JZ_NET_EV_READ";
    case JZ_NET_EV_WRITE:     return "JZ_NET_EV_WRITE";
    case JZ_NET_EV_CLOSE:     return "JZ_NET_EV_CLOSE";
    case JZ_NET_EV_WS_OPEN:   return "JZ_NET_EV_WS_OPEN";
    case JZ_NET_EV_WS_MSG:    return "JZ_NET_EV_WS_MSG";
    case JZ_NET_EV_WS_CTL:    return "JZ_NET_EV_WS_CTL";
    case JZ_NET_EV_FIN_REQ:   return "JZ_NET_EV_FIN_REQ";
    default:                  return "JZ_NET_EV_UNKNOWN";
    }
}

// ==================== 事件上报的事件对象 ====================
JZNetOpenReq::JZNetOpenReq()
{
    object = nullptr;
    conn = INVALID_NET_HANDLE;
    localPort = 0;
}

JZNetReqEventData::~JZNetReqEventData()
{
}

JZNetReqEvent::JZNetReqEvent()
    : JZEvent(JZEvent_netReq)
{
    netCmd = 0;
    openReq = nullptr;
    sem = nullptr;
    conn = 0;
    writeCmd = 0;
}

JZNetReqEvent::~JZNetReqEvent()
{
}

JZNetResEventData::~JZNetResEventData()
{
}

JZNetResEvent::JZNetResEvent()
    : JZEvent(JZEvent_netRes)
{
    conn = 0;
    event = JZ_NET_EV_ERROR;
}

JZNetResEvent::~JZNetResEvent()
{
}

// 前置声明: 定义在后面, 但 JZNetThread::event 的定时器分支要先用到
static void deliverRes(JZNetObject *object, uint64_t conn, JZNetEvent ev,
                       const std::string &data, int wsFlag);

// ==================== JZNetThread ====================
JZNetThread::ConnInfo::ConnInfo()
{
    type = JZSocketInfo::None;
    c = nullptr;
    acceptId = INVALID_NET_HANDLE;
}

JZNetThread *JZNetThread::instance()
{
    if (!g_netThread)
    {
        g_netThread = new JZNetThread(jzApp);
        // wasm 单线程: 没有 net 线程可跑, 靠定时器每帧 pump 一次事件队列。
        // 定时器由主循环(JZWebThread::processAndPaint -> processEvents)驱动。
        g_netThread->startTimer(8);
    }
    return g_netThread;
}

JZNetThread::JZNetThread(JZObject *parent)
    : JZThread(parent)
{
    m_mgr = nullptr;   // 浏览器侧没有 mongoose manager
    setObjectName("net_thread");
}

JZNetThread::~JZNetThread()
{
    g_netThread = nullptr;
}

void JZNetThread::onFinished()
{
}

void JZNetThread::run()
{
    // 不会被执行: JZThread::start() 在 wasm 下没有 OS 线程分支, 也不调 start()。
}

void JZNetThread::printNetConnect()
{
}

bool JZNetThread::event(JZEvent *event)
{
    // 定时器 = 本文件里的"网络轮询": 把 JS 桥回灌的事件转成 JZ_NET_EV_* 投给上层对象。
    // 等价于 Windows 侧 mg_mgr_poll 之后 mongoose 回调干的那件事(见 JZNetObject.cpp 的 mg_thread_fn)。
    if (event->type() == JZEvent_timer)
    {
        std::deque<BrowserNetEvent> local;
        {
            std::lock_guard<std::mutex> lock(g_browserEventsMutex);
            local.swap(g_browserEvents);
        }

        auto findObject = [this](uint64_t conn) -> JZNetObject * {
            auto it = m_connMap.find(conn);
            if (it == m_connMap.end())
                return nullptr;
            return (JZNetObject *)it->second.object.object();
        };

        for (auto &e : local)
        {
            switch (e.kind)
            {
            case JZ_BEV_HTTP_HEAD:
            case JZ_BEV_HTTP_BODY:
                // 上层(JZNetworkAccessManager)拿原始响应字节自己解析
                deliverRes(findObject(e.conn), e.conn, JZ_NET_EV_READ, e.data, -1);
                break;
            case JZ_BEV_HTTP_DONE:
            case JZ_BEV_WS_CLOSE:
                deliverRes(findObject(e.conn), e.conn, JZ_NET_EV_CLOSE, std::string(), -1);
                m_connMap.erase(e.conn);
                g_connExtra.erase(e.conn);
                break;
            case JZ_BEV_HTTP_ERROR:
            case JZ_BEV_WS_ERROR:
                deliverRes(findObject(e.conn), e.conn, JZ_NET_EV_ERROR, e.data, -1);
                break;
            case JZ_BEV_WS_OPEN:
                deliverRes(findObject(e.conn), e.conn, JZ_NET_EV_WS_OPEN, std::string(), -1);
                break;
            case JZ_BEV_WS_MSG:
                deliverRes(findObject(e.conn), e.conn, JZ_NET_EV_WS_MSG, e.data,
                           (e.code == 1) ? JZ_WEBSOCKET_OP_TEXT : JZ_WEBSOCKET_OP_BINARY);
                break;
            default:
                break;
            }
        }
        return true;
    }

    if (event->type() == JZEvent_netReq)
        onNetEvent((JZNetReqEvent *)event);

    return JZObject::event(event);
}

void JZNetThread::initTls(mg_connection *conn, const JZSSLConfig &, const std::string &)
{
    // 浏览器里 TLS 由 fetch/WebSocket 自己完成(证书校验也归浏览器), 没有可配置的握手。
    (void)conn;
}

void JZNetThread::shutdownWriteConn(mg_connection *)
{
    // 浏览器没有半关闭语义: Net_ShutdownWrite 在 onNetEvent 里按 close 处理。
}

void JZNetThread::wakeUpNet()
{
    // 主线程(JS 桥)投完事件后叫一声: 网络线程此刻正阻塞在 waitEvents 的 cv 上,
    // 不叫醒就得等 8ms 定时器边界才被取走。
    wakeUp();
}

void JZNetThread::addObject(JZNetObject *object)
{
    JZMutexLocker locker(&m_objectMutex);
    m_objectList.push_back(object);
    // 刻意不调 start(): wasm 下没有网络线程。
}

void JZNetThread::removeObject(JZNetObject *object)
{
    JZMutexLocker locker(&m_objectMutex);
    if (m_objectList.empty())
        return;

    vec_removeAll(m_objectList, object);
    for (auto &it : m_connMap)
    {
        if (it.second.object.object() == object)
        {
            it.second.object = JZObjectPointer();
            break;
        }
    }
}

void JZNetThread::bindObject(uint64_t conn, JZNetObject *object)
{
    auto it = m_connMap.find(conn);
    if (it != m_connMap.end())
        it->second.object = object->guardPointer();
}

// 组装一个 JZ_NET_EV_* 事件投给对象(与 Windows 侧 jzApp->postEvent(object, event) 同一条路)
static void deliverRes(JZNetObject *object, uint64_t conn, JZNetEvent ev,
                       const std::string &data, int wsFlag)
{
    if (!object)
        return;

    JZNetResEvent *event = new JZNetResEvent();
    event->conn = conn;
    event->event = ev;
    if (!data.empty())
        event->binData = JZByteArray(data.data(), (int)data.size());
    if (wsFlag >= 0)
    {
        auto ws = std::make_shared<JZWsResData>();
        ws->wsFlag = wsFlag;
        event->extData = ws;
    }
    jzApp->postEvent(object, event);
}

void JZNetThread::onNetEvent(JZNetReqEvent *event)
{
    JZScopeGuard sem_guard([event] {
        if (event->sem)
            event->sem->release();
    });

    if (event->netCmd == JZNetReqEvent::Net_Open)
    {
        JZNetOpenReq *req = event->openReq;
        auto &info = req->info;
        JZNetObject *object = req->object;

        bool isHttp = (info.type == JZSocketInfo::HttpClient);
        bool isWs = (info.type == JZSocketInfo::WebSocket);

        if (!isHttp && !isWs)
        {
            // 裸 TCP / UDP / 监听服务端 / MQTT / 代理隧道: 浏览器没有对应能力
            req->conn = INVALID_NET_HANDLE;
            deliverRes(object, 0, JZ_NET_EV_ERROR,
                       std::string("wasm: 不支持的连接类型 ") + std::to_string((int)info.type), -1);
            return;
        }

        uint64_t conn = g_nextConnId++;
        ConnInfo ci;
        ci.type = info.type;
        ci.object = object->guardPointer();
        ci.c = nullptr;
        ci.readLimitBytesPerSec = object->readLimit();
        m_connMap[conn] = ci;

        g_connExtra[conn].origin = originOf(info.url);
        g_connExtra[conn].ws = isWs;

        // 浏览器拿不到本端地址/端口
        req->conn = conn;
        req->localPort = 0;
        req->localIp.clear();

        if (isWs)
        {
            std::string proto = wsProtocolsOf(info);
            jsOpenWs((uint32_t)conn, info.url, proto);   // 投到主线程: 只有那里能 new WebSocket
            // 等 JS 的 WS_OPEN 回来, 上层此时还算 ConnectingState
        }
        else
        {
            // HTTP: 立即通知上层可以发请求(上层在 CONNECT 里 writeConn 请求报文)
            deliverRes(object, conn, JZ_NET_EV_CONNECT, std::string(), -1);
        }
        return;
    }

    auto it = m_connMap.find(event->conn);
    if (it == m_connMap.end())
        return;

    uint64_t conn = event->conn;
    JZNetObject *object = (JZNetObject *)it->second.object.object();

    if (event->netCmd == JZNetReqEvent::Net_Write)
    {
        auto extIt = g_connExtra.find(conn);
        if (extIt == g_connExtra.end())
            return;

        if (event->writeCmd == WriteBin && !extIt->second.ws)
        {
            // 上层给的是"完整 HTTP 请求报文", 解析成 fetch 的 method/url/headers/body
            struct mg_http_message hm;
            memset(&hm, 0, sizeof(hm));
            const char *raw = event->buffer.data();
            int rawLen = event->buffer.size();
            int n = mg_http_parse(raw, (size_t)rawLen, &hm);
            if (n <= 0)
            {
                deliverRes(object, conn, JZ_NET_EV_ERROR, "wasm: HTTP 请求报文解析失败", -1);
                return;
            }

            std::string method(hm.method.buf, hm.method.len);
            std::string uri(hm.uri.buf, hm.uri.len);
            std::string url = extIt->second.origin + uri;

            // 头 -> JSON 对象(桥按 JSON.parse 取); fetch 自己算的两个头丢掉
            std::string headersJson = "{}";
            {
                Json::Value headers(Json::objectValue);
                for (int i = 0; i < MG_MAX_HTTP_HEADERS; ++i)
                {
                    if (hm.headers[i].name.len == 0)
                        continue;
                    std::string name(hm.headers[i].name.buf, hm.headers[i].name.len);
                    std::string value(hm.headers[i].value.buf, hm.headers[i].value.len);
                    std::string lower = str_toLower(name);
                    if (lower == "host" || lower == "content-length" || lower == "connection")
                        continue;   // fetch 自己算
                    headers[name] = value;
                }
                headersJson = Json::FastWriter().write(headers);
            }

            jsHttpRequest((uint32_t)conn, method, url, headersJson, hm.body.buf, (int)hm.body.len);
        }
        else if (event->writeCmd == WriteWebSocketText || event->writeCmd == WriteWebSocketBin)
        {
            bool isBin = (event->writeCmd == WriteWebSocketBin);
            jsSendWs((uint32_t)conn, event->buffer.data(), event->buffer.size(), isBin);
        }
        else if (event->writeCmd == WriteWebSocketPing)
        {
            // 浏览器 WebSocket 不暴露主动 ping: 交给协议层心跳(应用层 ping 消息)或忽略
        }
        return;
    }

    if (event->netCmd == JZNetReqEvent::Net_Close ||
        event->netCmd == JZNetReqEvent::Net_Draining ||
        event->netCmd == JZNetReqEvent::Net_ShutdownWrite)
    {
        // 浏览器没有半关闭/排空语义: 统一按断开处理
        jsAbort((uint32_t)conn);
        deliverRes(object, conn, JZ_NET_EV_CLOSE, std::string(), -1);
        m_connMap.erase(conn);
        g_connExtra.erase(conn);
        return;
    }

    // Net_SetReadLimit / Net_FinRes / Net_HttpClientProxyTlsInit / Net_HttpReplyFinish:
    // 浏览器侧无意义, 忽略。
}

// ==================== JZNetObject ====================
JZ_OBJECT_IMPL(JZNetObject, JZObject)

JZNetObject::JZNetObject(JZObject *parent)
    : JZObject(parent)
{
    JZNetThread::instance()->addObject(this);
}

JZNetObject::~JZNetObject()
{
    removeNetObject();
}

void JZNetObject::removeNetObject()
{
    JZNetThread::instance()->removeObject(this);
}

bool JZNetObject::event(JZEvent *event)
{
    JZTX_FUNC_TRACE
    if (event->type() == JZEvent_netRes)
    {
        JZNetResEvent *net_event = (JZNetResEvent *)event;

        auto addr_data = std::dynamic_pointer_cast<JZNetAddrResData>(net_event->extData);
        if (addr_data)
            setConnAddr(addr_data->addr);

        onNetEvent(net_event);
        return true;
    }
    return JZObject::event(event);
}

JZNetObject *JZNetObject::onAccept(uint64_t, const JZNetAddr &)
{
    return nullptr;   // 浏览器不做服务端
}

void JZNetObject::setConnAddr(const JZNetAddr &addr)
{
    if (!addr.localIp.empty())
        m_localIp = addr.localIp;
    if (addr.localPort != 0)
        m_localPort = addr.localPort;
    if (!addr.remoteIp.empty())
        m_peerIp = addr.remoteIp;
    if (addr.remotePort != 0)
        m_peerPort = addr.remotePort;
}

void JZNetObject::wakeUpNet()
{
    JZNetThread::instance()->wakeUpNet();
}

void JZNetObject::postReqEvent(JZNetReqEvent *req)
{
    JZ_ASSERT(req->conn == m_conn);
    auto inst = JZNetThread::instance();
    jzApp->postEvent(inst, req);
    inst->wakeUpNet();
}

void JZNetObject::postFinRes()
{
    if (m_conn == INVALID_NET_HANDLE)
        return;

    JZNetReqEvent *req = new JZNetReqEvent();
    req->netCmd = JZNetReqEvent::Net_FinRes;
    req->conn = m_conn;
    postReqEvent(req);
}

int JZNetObject::pendingWriteBytes() const
{
    return m_pendingBytes;
}

void JZNetObject::setReadLimit(int64_t rateBytesPerSec)
{
    if (rateBytesPerSec < 0)
        rateBytesPerSec = 0;
    m_readLimitBytesPerSec = rateBytesPerSec;
    // 浏览器无法控制接收速率(flow control 在浏览器手里), 只记录数值。
}

void JZNetObject::setSslConfig(const JZSSLConfig &ssl)
{
    m_ssl = ssl;
}

void JZNetObject::setSsl(const std::string &caPem, const std::string &certPem, const std::string &keyPem)
{
    JZSSLConfig ssl;
    ssl.sslCa = caPem;
    ssl.sslCert = certPem;
    ssl.sslKey = keyPem;
    setSslConfig(ssl);
}

bool JZNetObject::openConn(const JZSocketInfo &info, std::shared_ptr<JZNetReqEventData> data)
{
    JZ_ASSERT(m_conn == INVALID_NET_HANDLE);

    JZNetOpenReq result;
    result.object = this;
    result.info = info;

    JZNetReqEvent *req = new JZNetReqEvent();
    req->netCmd = JZNetReqEvent::Net_Open;
    req->openReq = &result;
    req->sem = nullptr;   // ⚠ wasm 单线程: 阻塞等 sem 会死锁(没有网络线程来 release)
    req->extData = data;

    // 同步派发: 单线程下直接在当前栈上把 conn 建好, openConn 返回即可用。
    auto inst = JZNetThread::instance();
    jzApp->sendEvent(inst, req);   // sendEvent 是同步的, 不接管事件生命周期
    delete req;
    req = nullptr;

    if (result.conn != INVALID_NET_HANDLE)
    {
        m_conn = result.conn;
        m_connType = info.type;
        m_localPort = result.localPort;
        m_localIp = result.localIp;
        m_writeEnded = false;
    }

    return (result.conn != INVALID_NET_HANDLE);
}

void JZNetObject::shutdownWrite()
{
    if (m_conn == INVALID_NET_HANDLE)
        return;

    JZNetReqEvent *req = new JZNetReqEvent();
    req->netCmd = JZNetReqEvent::Net_ShutdownWrite;
    req->conn = m_conn;
    postReqEvent(req);
    m_writeEnded = true;
}

void JZNetObject::closeConn(bool closeImmediate)
{
    if (m_conn == INVALID_NET_HANDLE)
        return;

    JZNetReqEvent *req = new JZNetReqEvent();
    req->conn = m_conn;
    req->netCmd = closeImmediate ? JZNetReqEvent::Net_Close : JZNetReqEvent::Net_Draining;

    auto inst = JZNetThread::instance();
    jzApp->postEvent(inst, req);
    inst->wakeUpNet();

    m_conn = INVALID_NET_HANDLE;
    m_connType = JZSocketInfo::None;
    m_pendingBytes = 0;
    m_localPort = 0;
    m_localIp.clear();
    m_peerPort = 0;
    m_peerIp.clear();
    m_writeEnded = false;
}

void JZNetObject::writeConn(SocketWrite type, const void *buf, int len)
{
    if (m_writeEnded)
    {
        jzWarning() << "write after end(半关闭), 丢弃 " << len << " 字节";
        return;
    }

    JZNetReqEvent *req = new JZNetReqEvent();
    req->netCmd = JZNetReqEvent::Net_Write;
    req->writeCmd = type;
    req->conn = m_conn;
    req->buffer = JZByteArray((const char *)buf, len);

    postReqEvent(req);
}

// ==================== JZNet ====================
void JZNet::setConfig(JZNetConfig config)
{
    g_netConfig = config;
    JZNET_MAX_RECV = config.maxRecvSize;
    JZNET_MAX_SEND = config.maxSendSize;
}

// (自定义包协议 JZNetPacket.cpp / JZNetPacketProcessor.cpp 已纳入 wasm 构建, JZNetPackInit 由它们提供。)

#endif  // __EMSCRIPTEN__
