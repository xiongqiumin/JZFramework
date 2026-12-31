#include "mongoose.h"
#include <cstdlib>   // std::getenv: mg 日志开关(见 JZNET_MG_LOG)
#include "JZNetObject.h"
#include "JZTx.h"
#include "JZApplication.h"
#include "JZStd.h"
#include "JZElapsedTimer.h"
#include "JZDebug.h"
#include "JZPlatform.h"
#include "JZWebSocket.h"
#include "JZNetworkReply.h"
#include "JZUdpSocket.h"
#include "JZUrl.h"
#include "JZScopeGuard.h"
#include "JZMqttPacket.h"
#include "JZTx.h"

// -1 = 不限制; 正数 = 单连接接收/发送缓冲上限(字节)
int JZNET_MAX_RECV = -1;
int JZNET_MAX_SEND = -1;
static JZNetConfig g_netConfig;

static bool sendBufferOverLimit(size_t used, size_t add, int limit)
{
    return limit > 0 && used + add > (size_t)limit;
}

JZNetEvent mgEventToNetEvent(int ev)
{
    switch (ev)
    {
        case MG_EV_ERROR:
            return JZ_NET_EV_ERROR;
        case MG_EV_OPEN:
            return JZ_NET_EV_OPEN;
        case MG_EV_POLL:
            return JZ_NET_EV_POLL;
        case MG_EV_RESOLVE:
            return JZ_NET_EV_RESOLVE;
        case MG_EV_CONNECT:
            return JZ_NET_EV_CONNECT;
        case MG_EV_ACCEPT:
            return JZ_NET_EV_ACCEPT;
        case MG_EV_TLS_HS:
            return JZ_NET_EV_TLS_HS;
        case MG_EV_READ:
            return JZ_NET_EV_READ;
        case MG_EV_WRITE:
            return JZ_NET_EV_WRITE;
        case MG_EV_CLOSE:
            return JZ_NET_EV_CLOSE;
        case MG_EV_FIN_REQ:
            return JZ_NET_EV_FIN_REQ;
        case MG_EV_HTTP_HDRS:
            return JZ_NET_EV_HTTP_HDRS;
        case MG_EV_HTTP_MSG:
            return JZ_NET_EV_HTTP_MSG;
        case MG_EV_WS_OPEN:
            return JZ_NET_EV_WS_OPEN;
        case MG_EV_WS_MSG:
            return JZ_NET_EV_WS_MSG;
        case MG_EV_WS_CTL:
            return JZ_NET_EV_WS_CTL;
        case MG_EV_MQTT_CMD:
            return JZ_NET_EV_MQTT_CMD;
        case MG_EV_MQTT_MSG:
            return JZ_NET_EV_MQTT_MSG;
        case MG_EV_MQTT_OPEN:
            return JZ_NET_EV_MQTT_OPEN;
        case MG_EV_SNTP_TIME:
            return JZ_NET_EV_SNTP_TIME;
        default:
            JZ_UNREACHABLE();
            return JZ_NET_EV_ERROR;
    }
}

const char *netEventString(int event)
{
    switch (event)
    {
        case JZ_NET_EV_ERROR:
            return "JZ_NET_EV_ERROR";
        case JZ_NET_EV_OPEN:
            return "JZ_NET_EV_OPEN";
        case JZ_NET_EV_POLL:
            return "JZ_NET_EV_POLL";
        case JZ_NET_EV_RESOLVE:
            return "JZ_NET_EV_RESOLVE";
        case JZ_NET_EV_CONNECT:
            return "JZ_NET_EV_CONNECT";
        case JZ_NET_EV_ACCEPT:
            return "JZ_NET_EV_ACCEPT";
        case JZ_NET_EV_TLS_HS:
            return "JZ_NET_EV_TLS_HS";
        case JZ_NET_EV_READ:
            return "JZ_NET_EV_READ";
        case JZ_NET_EV_WRITE:
            return "JZ_NET_EV_WRITE";
        case JZ_NET_EV_CLOSE:
            return "JZ_NET_EV_CLOSE";
        case JZ_NET_EV_HTTP_HDRS:
            return "JZ_NET_EV_HTTP_HDRS";
        case JZ_NET_EV_HTTP_MSG:
            return "JZ_NET_EV_HTTP_MSG";
        case JZ_NET_EV_WS_OPEN:
            return "JZ_NET_EV_WS_OPEN";
        case JZ_NET_EV_WS_MSG:
            return "JZ_NET_EV_WS_MSG";
        case JZ_NET_EV_WS_CTL:
            return "JZ_NET_EV_WS_CTL";
        case JZ_NET_EV_MQTT_CMD:
            return "JZ_NET_EV_MQTT_CMD";
        case JZ_NET_EV_MQTT_MSG:
            return "JZ_NET_EV_MQTT_MSG";
        case JZ_NET_EV_MQTT_OPEN:
            return "JZ_NET_EV_MQTT_OPEN";
        case JZ_NET_EV_SNTP_TIME:
            return "JZ_NET_EV_SNTP_TIME";
        default:
            return "UNKNOWN_JZ_NET_EVENT";
    }
}

static std::string getHttpCodeText(const char *bufr, int len)
{
    const char *end = bufr + len;
    const char *p = bufr;

    // 查找 HTTP/ 前缀（安全不越界）
    while (p <= end - 5 && memcmp(p, "HTTP/", 5) != 0)
    {
        ++p;
    }
    if (p > end - 5)
    {
        return "";
    }

    // 跳过协议版本 HTTP/1.x
    while (p < end && *p != ' ')
        ++p;
    while (p < end && *p == ' ')
        ++p;

    // 跳过状态码数字
    while (p < end && isdigit(static_cast<unsigned char>(*p)))
        ++p;
    while (p < end && *p == ' ')
        ++p;

    // 提取描述文本到行尾
    const char *start = p;
    while (p < end && *p != '\r' && *p != '\n')
        ++p;

    // 无有效文本 → 返回空
    if (start == p)
    {
        return "";
    }

    // 正常返回文本
    return std::string(start, p - start);
}

//JZNetOpenReq
JZNetOpenReq::JZNetOpenReq()
{
    object = nullptr;
    conn = INVALID_NET_HANDLE;
    localPort = 0;
}

//JZNetReqEventData
JZNetReqEventData::~JZNetReqEventData()
{
}

//JZNetReqEvent
JZNetReqEvent::JZNetReqEvent()
    :JZEvent(JZEvent_netReq)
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

//JZNetResEventData
JZNetResEventData::~JZNetResEventData()
{
}

//JZNetEvent
JZNetResEvent::JZNetResEvent()
    :JZEvent(JZEvent_netRes)
{
    conn = 0;
    event = JZ_NET_EV_ERROR;
}

JZNetResEvent::~JZNetResEvent()
{
}

// 从 mongoose 连接读本端/对端地址(端口是网络序, 转 host 序)
static JZNetAddr mgConnAddr(mg_connection *c)
{
    JZNetAddr addr;
    if (!c)
        return addr;

    char *ip = mg_mprintf("%M", mg_print_ip, &c->loc);
    addr.localIp = std::string(ip ? ip : "");
    mg_free(ip);
    addr.localPort = (int)mg_ntohs(c->loc.port);

    ip = mg_mprintf("%M", mg_print_ip, &c->rem);
    addr.remoteIp = std::string(ip ? ip : "");
    mg_free(ip);
    addr.remotePort = (int)mg_ntohs(c->rem.port);

    return addr;
}

//JZNetThread
void mg_thread_fn(mg_connection *c, int ev, void *ev_data)
{
    JZNetThread *inst = JZNetThread::instance();

    if (ev == MG_EV_POLL)
    {
        inst->printNetConnect();

        // 下行接收限速: 每轮 poll 按令牌桶更新 is_full, 控制 net thread 是否 recv
        // 仅 TCP 在 POLL 补充预算并控制 is_full; UDP 的限速预算由 READ 分支按数据报独立管理
        auto it = inst->m_connMap.find((uint64_t)c->id);
        if (it != inst->m_connMap.end() && !c->is_udp && it->second.readLimitBytesPerSec > 0)
        {
            int64_t now = JZPlatform::getTickCountMs();
            int64_t dt = now - it->second.readLastMs;
            if (dt > 0)
            {
                // 预算按字节/秒累计, 整数运算: readBudget += rate * dt / 1000
                it->second.readBudget += it->second.readLimitBytesPerSec * dt / 1000;
                it->second.readLastMs = now;
                if (it->second.readBudget > it->second.readLimitBytesPerSec)
                    it->second.readBudget = it->second.readLimitBytesPerSec;   // 预算上限=1s配额
            }
            // TCP: 预算耗尽 -> is_full=1 停读, 窗口收缩使对端降速
            c->is_full = (it->second.readBudget <= 0);
        }
        return;
    }
    else if (ev == MG_EV_WAKEUP || ev == MG_EV_RESOLVE)
        return;
    else if (ev == MG_EV_OPEN)
    {
        JZ_ASSERT(!map_contains(inst->m_connMap, (uint64_t)c->id));
        
        JZNetThread::ConnInfo conn_info;
        conn_info.c = c;
        map_insert(inst->m_connMap, (uint64_t)c->id, conn_info);
        return;
    }

    JZNetResEvent *event = new JZNetResEvent();
    event->conn = c->id;
    event->event = mgEventToNetEvent(ev);

    uint64_t accept_id = INVALID_NET_HANDLE;
    if (ev == MG_EV_READ)
    {
        auto it = inst->m_connMap.find(c->id);
        // TCP: 收到数据扣减下行限速预算(预算为负表示超发, 下轮 poll 会停读补回来)
        // UDP: 预算处理在 UDP 分支按数据报独立进行, 这里不参与
        if (it->second.readLimitBytesPerSec > 0 && !c->is_udp)
            it->second.readBudget -= (int64_t)c->recv.len;
        if (it->second.type == JZSocketInfo::TcpSocket)
        {
            event->binData = JZByteArray((char*)c->recv.buf, (int)c->recv.len);
            mg_iobuf_del(&c->recv, 0, c->recv.len);
        }
        else if (it->second.type == JZSocketInfo::UdpSocket ||
                 it->second.type == JZSocketInfo::UdpListen)
        {
            // UDP 下行限速(按数据报粒度令牌桶): 先按时间补预算, 再判断该包预算是否足够;
            // 预算不足则直接丢弃该数据报(无 TCP 窗口背压), 不构造事件上送
            if (it->second.readLimitBytesPerSec > 0)
            {
                int64_t now = JZPlatform::getTickCountMs();
                int64_t dt = now - it->second.readLastMs;
                if (dt > 0)
                {
                    it->second.readBudget += it->second.readLimitBytesPerSec * dt / 1000;
                    if (it->second.readBudget > it->second.readLimitBytesPerSec)
                        it->second.readBudget = it->second.readLimitBytesPerSec;   // 上限=1s配额
                    it->second.readLastMs = now;
                }
                if (it->second.readBudget < (int64_t)c->recv.len)
                {
                    // 预算不够该数据报: 丢弃
                    mg_iobuf_del(&c->recv, 0, c->recv.len);
                    delete event;
                    return;
                }
                it->second.readBudget -= (int64_t)c->recv.len;   // 够则扣减
            }

            event->binData = JZByteArray((char*)c->recv.buf, (int)c->recv.len);
            mg_iobuf_del(&c->recv, 0, c->recv.len);

            auto ptr = std::make_shared<JZUdpResData>();
            char *ip_str = mg_mprintf("%M", mg_print_ip, &c->rem);
            ptr->peerIp = std::string(ip_str);
            mg_free(ip_str);
            ptr->peerPort = mg_ntohs(c->rem.port);
            event->extData = ptr;
        }
        else if (it->second.type == JZSocketInfo::HttpClient
            || it->second.type == JZSocketInfo::HttpClientHttpsProxy)
        {
            event->binData = JZByteArray((char*)c->recv.buf, (int)c->recv.len);
            mg_iobuf_del(&c->recv, 0, c->recv.len);
        }
    }
    else if (ev == MG_EV_TLS_HS)
    {        
    }
    else if (ev == MG_EV_WRITE)
    {        
        int32_t *bytes_written = (int32_t*)ev_data;
        JZDataStream s(&event->binData, JZ::WriteOnly);
        s << (int32_t)(*bytes_written);

        // 半关闭排队中: 发送缓冲排空后补发 FIN(见 Net_ShutdownWrite 分支)
        auto shut_it = inst->m_connMap.find(c->id);
        if (shut_it != inst->m_connMap.end() && shut_it->second.pendingShutdownWrite && c->send.len == 0)
        {
            shut_it->second.pendingShutdownWrite = false;
            inst->shutdownWriteConn(c);
        }
    }
    else if (ev == MG_EV_ACCEPT)
    {
        //这里对 
        mg_connection* lsn = (mg_connection*)ev_data;
        auto listen_it = inst->m_connMap.find(lsn->id);
        
        auto conn_it = inst->m_connMap.find(c->id);
        conn_it->second.acceptId = listen_it->first;

        // 服务端 TLS: 监听连接若配置了证书, 则对 accept 出的连接初始化 TLS
        if (!listen_it->second.ssl.sslCert.empty())
        {
            inst->initTls(c, listen_it->second.ssl, "");
        }

        if (listen_it->second.type == JZSocketInfo::TcpServer)
        { 
            conn_it->second.type = JZSocketInfo::TcpSocket;
            accept_id = listen_it->first;
        }
        else if (listen_it->second.type == JZSocketInfo::HttpServer)
        {
            conn_it->second.type = JZSocketInfo::HttpClientServer;
            accept_id = listen_it->first;
        }
        else if (listen_it->second.type == JZSocketInfo::WebSocketListen)
        {
            conn_it->second.type = JZSocketInfo::WebSocketServer;
        }
        else if (listen_it->second.type == JZSocketInfo::MqttServer)
        {
            conn_it->second.type = JZSocketInfo::MqttClientServer;
            accept_id = listen_it->first;
        }
        else
        {
            JZ_UNREACHABLE();
        }
    }
    else if (ev == MG_EV_HTTP_MSG)
    {
        mg_http_message* hm = (mg_http_message*)ev_data;

        auto conn_it = inst->m_connMap.find(c->id);
        if (conn_it->second.type == JZSocketInfo::WebSocketServer)
        {
            auto type = mg_http_get_header(hm, "Upgrade");
            if (type && std::string(type->buf, type->len) == "websocket")
            {
                mg_ws_upgrade(c, hm, "");
            }
            else
            {
                c->is_closing = 1;
            }
            return;
        }

        auto http_ptr = std::make_shared<JZHttpResData>();
        http_ptr->httpCode = mg_http_status(hm);
        if (conn_it->second.type == JZSocketInfo::HttpClient)
        {
            http_ptr->httpCodeText = getHttpCodeText(hm->head.buf, (int)hm->head.len);
        }
        event->extData = http_ptr;
        event->binData = JZByteArray(hm->message.buf, (int)hm->message.len);
    }
    else if (ev == MG_EV_WS_OPEN)
    {
        auto it = inst->m_connMap.find(c->id);
        if (it->second.type == JZSocketInfo::WebSocketServer)
        {
            accept_id = it->second.acceptId;
        }
    }
    else if (ev == MG_EV_WS_CTL)
    {
        mg_ws_message *ws_msg = (mg_ws_message*)ev_data;
        auto ws_ptr = std::make_shared<JZWsResData>();
        ws_ptr->wsFlag = ws_msg->flags;
        event->extData = ws_ptr;
        event->binData = JZByteArray(ws_msg->data.buf, (int)ws_msg->data.len);     
    }
    else if (ev == MG_EV_WS_MSG)
    {
        mg_ws_message *ws_msg = (mg_ws_message*)ev_data;
        auto ws_ptr = std::make_shared<JZWsResData>();
        ws_ptr->wsFlag = ws_msg->flags;
        event->extData = ws_ptr;
        event->binData = JZByteArray(ws_msg->data.buf, (int)ws_msg->data.len);            
    }
    else if (ev == MG_EV_MQTT_OPEN)
    {
        
    }
    else if (ev == JZ_NET_EV_MQTT_CMD)
    {
        mg_mqtt_message *mg_msg = (mg_mqtt_message *)ev_data;

        std::shared_ptr<JZMqttResPacket> ptr = std::make_shared<JZMqttResPacket>();
        mgMsgToMqttMessage(mg_msg, &ptr->message);
        event->extData = ptr;
    }
    else if (ev == JZ_NET_EV_MQTT_MSG)
    {
        mg_mqtt_message *mg_msg = (mg_mqtt_message *)ev_data;

        std::shared_ptr<JZMqttResPacket> ptr = std::make_shared<JZMqttResPacket>();
        mgMsgToMqttMessage(mg_msg, &ptr->message);
        event->extData = ptr;
    }
    else if (ev == MG_EV_ERROR)
    {
        const char *err_msg = (const char*)ev_data;
        event->binData = str_toUtf8(err_msg);
    }

    JZMutexLocker locker(&inst->m_objectMutex);

    // 客户端 connect 完成: 地址作为**这条 CONNECT 事件**的额外信息一起带过去。
    // 对象线程在回调 onNetEvent 之前会先把它落到 m_peerIp/m_peerPort 上(见 JZNetObject::event),
    // 所以 sigConnected / JS 'connect' 里读 peerIp() 一定拿得到。
    // (服务端不走这里: accept 出来的对象由 onAccept(conn, addr) 直接把地址写进去)
    if (ev == MG_EV_CONNECT)
    {
        auto addr_data = std::make_shared<JZNetAddrResData>();
        addr_data->addr = mgConnAddr(c);
        event->extData = addr_data;
    }

    if (accept_id != INVALID_NET_HANDLE)
    {
        auto accept_it = inst->m_connMap.find(accept_id);
        if (accept_it != inst->m_connMap.end())
        {
            JZNetObject *accept_object = (JZNetObject*)accept_it->second.object.object();
            if (vec_contains(inst->m_objectList, accept_object))
            {
                // 地址在这里一并交给新建的对象(此刻 loc/rem 已是最终值),
                // 这样连 onAccept 里紧接着派发的 sigAccept 通知也能读到 peerIp()
                JZNetObject *bind_object = accept_object->onAccept(event->conn, mgConnAddr(c));
                if (bind_object)
                {
                    inst->bindObject(event->conn, bind_object);
                }
            }
        }
        delete event;
        return;
    }

    JZNetObject *object = (JZNetObject*)inst->m_connMap[c->id].object.object();
    if (!object || !vec_contains(inst->m_objectList, object))
    {
        delete event;
    }
    else
    {
        jzApp->postEvent(object, event);
    }

    if (ev == MG_EV_CLOSE)
    {
        map_remove(inst->m_connMap, (uint64_t)c->id);
    }
}

JZNetThread::ConnInfo::ConnInfo()
{
    type = JZSocketInfo::None;
    c = nullptr;
    acceptId = INVALID_NET_HANDLE;
}

//JZNetThread
static JZNetThread *g_netThread = nullptr;
JZNetThread *JZNetThread::instance()
{
    if (!g_netThread)
    {
        g_netThread = new JZNetThread(jzApp);
        // ⚠ 首次创建即启动独立 poll 线程（run() 里的 mg_mgr_poll 循环）。
        // 之前漏了 start()：任何 openConn（HTTP 服务 listen / 客户端连接）都走
        // postEvent 到 net 线程 + sem.acquire() 等结果，线程没跑就永远等 →
        // virtual_device / agent_cli 的 listen 卡死或退出。net 线程随 g_netThread
        // 析构（quit+wait）自然结束，不影响其它线程。
        g_netThread->start();
    }

    return g_netThread;
}

JZNetThread::JZNetThread(JZObject *parent)
    :JZThread(parent)
{
    JZThreadConfig cfg;
    cfg.stackSize = 8 * 1024;
    cfg.priority = g_netConfig.netThreadPriority;
    cfg.cpuCore = g_netConfig.netThreadCore;

    connect(&sigFinished, this, &JZNetThread::onFinished);
    moveToThread(this);
    setObjectName("net_thread");
    setConfig(cfg);

    // mongoose 的日志直接写进程 stderr, 会被当成"脚本输出"混进 agent 的终端回包
    // (`mongoose.c:783:mg_error ... socket error`), 模型只会把它误判成原生崩溃。
    // 默认静音; 排查网络问题时设环境变量 JZNET_MG_LOG=1 再打开。
    {
        const char *mgLog = std::getenv("JZNET_MG_LOG");
        mg_log_set((mgLog && *mgLog) ? MG_LL_ERROR : MG_LL_NONE);
    }
    m_mgr = new mg_mgr();
    mg_mgr_init(m_mgr);
    m_mgr->dns4.url = g_netConfig.dns4.empty() ? "udp://223.5.5.5:53" : g_netConfig.dns4.c_str();   // IPv4 DNS, 为空用阿里云
    m_mgr->dns6.url = g_netConfig.dns6.empty() ? "udp://[2400:3200::1]:53" : g_netConfig.dns6.c_str();  // IPv6 DNS, 为空用阿里云
    
    mg_wakeup_init(m_mgr);
}

JZNetThread::~JZNetThread()
{
    quit();
    wait();

    mg_mgr_free(m_mgr);
    delete m_mgr;
    m_mgr = nullptr;
   
    g_netThread = nullptr;
}

void JZNetThread::onFinished()
{
    moveToThread(m_parent->thread());
}

void JZNetThread::run()
{
    while (m_running)
    {
        mg_mgr_poll(m_mgr, 20);
        processEvents();        
    }
}

void JZNetThread::printNetConnect()
{
#if 0
    // 每隔 5 秒打印一次, 其余轮询静默
    static JZElapsedTimer printTimer;
    static const int64_t kPrintIntervalMs = 5000;
    if (!printTimer.isValid())
        printTimer.start();
    if (!printTimer.hasExpired(kPrintIntervalMs))
        return;
    printTimer.restart();

    // 格式化 mg_addr 为 "ip:port" 字符串
    auto formatMgAddr = [](const struct mg_addr *addr) -> std::string {
        if (addr == nullptr)
            return "(null)";
        char buf[64] = { 0 };
        if (!addr->is_ip6)
        {            
            uint8_t *ip = (uint8_t *)&addr->addr.ip4;
            snprintf(buf, sizeof(buf), "%u.%u.%u.%u:%u",
                ip[0], ip[1], ip[2], ip[3], ntohs(addr->port));
        }
        else{
            strcpy(buf,"(ip6)");
        }
        return std::string(buf);
    };

    // 打印单条连接(不用宏, 普通函数对象)
    auto printOneConn = [&](uint64_t connId, const ConnInfo &info, int idx) {
        mg_connection *c = info.c;
        std::string localAddr = c ? formatMgAddr(&c->loc) : "?";
        std::string remoteAddr = c ? formatMgAddr(&c->rem) : "?";

        std::string state;
        if (c)
        {
            if (c->is_connecting) state = "connecting";
            else if (c->is_closing) state = "closing";
            else if (c->is_accepted) state = "accepted";
            else if (c->is_client) state = "client";
            else if (c->is_listening) state = "listening";
            else state = "established";
        }
        else
        {
            state = "no-conn";
        }

        const char *typeName = "None";
        switch (info.type)
        {
            case JZSocketInfo::TcpSocket:        typeName = "TcpSocket"; break;
            case JZSocketInfo::TcpServer:        typeName = "TcpServer"; break;
            case JZSocketInfo::UdpSocket:        typeName = "UdpSocket"; break;
            case JZSocketInfo::UdpListen:        typeName = "UdpListen"; break;
            case JZSocketInfo::HttpClient:       typeName = "HttpClient"; break;
            case JZSocketInfo::HttpClientServer: typeName = "HttpClientServer"; break;
            case JZSocketInfo::HttpServer:       typeName = "HttpServer"; break;
            case JZSocketInfo::WebSocket:        typeName = "WebSocket"; break;
            case JZSocketInfo::WebSocketServer:  typeName = "WebSocketServer"; break;
            case JZSocketInfo::WebSocketListen:  typeName = "WebSocketListen"; break;
            case JZSocketInfo::MqttClient:       typeName = "MqttClient"; break;
            case JZSocketInfo::MqttClientServer: typeName = "MqttClientServer"; break;
            case JZSocketInfo::MqttServer:       typeName = "MqttServer"; break;
            default:                             typeName = "None"; break;
        }

        size_t recvLen = (c && c->recv.buf) ? c->recv.len : 0;
        size_t sendLen = (c && c->send.buf) ? c->send.len : 0;

        jzInfo() << "  [" << idx << "] id=" << connId
                 << " type=" << typeName
                 << " local=" << localAddr
                 << " remote=" << remoteAddr
                 << " state=" << state
                 << " send=" << sendLen
                 << " recv=" << recvLen;
    };

    JZMutexLocker lock(&m_objectMutex);

    jzInfo() << "[NetThread] connections:" << (int)m_connMap.size();

    int index = 0;
    for (auto &kv : m_connMap)
    {
        printOneConn(kv.first, kv.second, index);
        index++;
    }
#endif // JZ_NET_DEBUG_PRINT    
}


bool JZNetThread::event(JZEvent* event)
{
    if (event->type() == JZEvent_netReq)
    {
        JZNetReqEvent* net_event = (JZNetReqEvent*)event;
        onNetEvent(net_event);
    }

    return JZObject::event(event);
}

void JZNetThread::initTls(mg_connection *conn, const JZSSLConfig &ssl, const std::string &host)
{
    mg_tls_opts opts;
    memset(&opts, 0, sizeof(mg_tls_opts));

    if (conn->is_client)
    {
        // ===== 客户端 =====
        // host 为 SNI 主机名(客户端校验对端证书时使用)
        opts.name.buf = (char *)host.c_str();
        opts.name.len = host.size();
        // 默认跳过校验(兼容原行为); 设置了 CA 且未显式跳过时才校验
        opts.skip_verification = ssl.sslCa.empty() || ssl.sslSkipVerify;
        if (!ssl.sslCa.empty())
        {
            opts.ca.buf = (char *)ssl.sslCa.c_str();
            opts.ca.len = ssl.sslCa.size();
        }
        // 客户端证书(双向认证)
        if (!ssl.sslCert.empty())
        {
            opts.cert.buf = (char *)ssl.sslCert.c_str();
            opts.cert.len = ssl.sslCert.size();
        }
        if (!ssl.sslKey.empty())
        {
            opts.key.buf = (char *)ssl.sslKey.c_str();
            opts.key.len = ssl.sslKey.size();
        }
    }
    else
    {
        // ===== 服务端 =====
        if (!ssl.sslCert.empty())
        {
            opts.cert.buf = (char *)ssl.sslCert.c_str();
            opts.cert.len = ssl.sslCert.size();
        }
        if (!ssl.sslKey.empty())
        {
            opts.key.buf = (char *)ssl.sslKey.c_str();
            opts.key.len = ssl.sslKey.size();
        }
        // 双向认证: 需同时有 CA 和客户端证书
        if (!ssl.sslCa.empty())
        {
            opts.ca.buf = (char *)ssl.sslCa.c_str();
            opts.ca.len = ssl.sslCa.size();
        }
    }

    mg_tls_init(conn, &opts);
}

void JZNetThread::onNetEvent(JZNetReqEvent* event)
{
    JZScopeGuard sem_guard([event] { 
            if (event->sem)
                event->sem->release();
        });

    if (event->netCmd == JZNetReqEvent::Net_Open)
    {
        JZNetOpenReq* req = event->openReq;
        auto& info = req->info;
        auto object = req->object;

        mg_connection *conn = nullptr;
        // 客户端 TLS 配置统一取自对象的 sslConfig()(由 setSsl 设置), SNI 主机名取自 url
        const JZSSLConfig &ssl = object->sslConfig();
        std::string sslHost;
        if (info.type == JZSocketInfo::TcpSocket ||
            str_startsWith(info.url, "https://") ||
            str_startsWith(info.url, "wss://") ||
            str_startsWith(info.url, "mqtts://"))
        {
            sslHost = JZUrl(info.url).host();
        }

        if (info.type == JZSocketInfo::TcpSocket)
        {
            conn = mg_connect(m_mgr, info.url.c_str(), mg_thread_fn, nullptr);
            // 裸 TCP 客户端 TLS: 配置了证书/CA 时初始化(隐式 TLS)
            if (!ssl.sslCa.empty() || !ssl.sslCert.empty())
                initTls(conn, ssl, sslHost);
        }
        else if (info.type == JZSocketInfo::TcpServer)
            conn = mg_listen(m_mgr, info.url.c_str(), mg_thread_fn, nullptr);
        else if (info.type == JZSocketInfo::UdpSocket)
            conn = mg_connect(m_mgr, info.url.c_str(), mg_thread_fn, nullptr);
        else if (info.type == JZSocketInfo::UdpListen)
        {
            conn = mg_listen(m_mgr, info.url.c_str(), mg_thread_fn, nullptr);
#if JZ_OS == JZ_OS_WINDOWS
            BOOL bBroadcast = TRUE;
            setsockopt((SOCKET)conn->fd, SOL_SOCKET, SO_BROADCAST, (char*)&bBroadcast, sizeof(bBroadcast));
#elif JZ_OS == JZ_OS_LINUX
            int bBroadcast = 1;
            int optLen = sizeof(int);
            setsockopt((int)(intptr_t)conn->fd, SOL_SOCKET, SO_BROADCAST, (const void*)&bBroadcast, optLen);
#endif            
        }
        else if (info.type == JZSocketInfo::HttpClient)
        {
            conn = mg_connect(m_mgr, info.url.c_str(), mg_thread_fn, nullptr);
            if (str_startsWith(info.url, "https://")) {
                initTls(conn, ssl, sslHost);
            }
        }
        else if (info.type == JZSocketInfo::HttpClientHttpsProxy)
        {
            conn = mg_connect(m_mgr, info.url.c_str(), mg_thread_fn, nullptr);
        }
        else if (info.type == JZSocketInfo::HttpServer)
        {
            conn = mg_http_listen(m_mgr, info.url.c_str(), mg_thread_fn, nullptr);
        }
        else if (info.type == JZSocketInfo::WebSocket)
        {
            conn = mg_ws_connect(m_mgr, info.url.c_str(), mg_thread_fn, nullptr, "%s", info.websocketExt.c_str());
            if (str_startsWith(info.url, "wss://")) {
                initTls(conn, ssl, sslHost);
            }
        }
        else if (info.type == JZSocketInfo::WebSocketListen)
        {
            conn = mg_http_listen(m_mgr, info.url.c_str(), mg_thread_fn, nullptr);
        }
        else if (info.type == JZSocketInfo::MqttClient)
        {
            JZMgOptPacket *pkt = (JZMgOptPacket *)(event->extData.get());
            conn = mg_mqtt_connect(m_mgr, info.url.c_str(), pkt->opt, mg_thread_fn, nullptr);
            if (str_startsWith(info.url, "mqtts://")) {
                initTls(conn, ssl, sslHost);
            }
        }
        else if (info.type == JZSocketInfo::MqttServer)
        {
            conn = mg_mqtt_listen(m_mgr, info.url.c_str(), mg_thread_fn, nullptr);
        }
        else
        {
            JZ_UNREACHABLE();
        }

        if (conn)
        {
            req->conn = conn->id;
            // 本端实际端口: bind(0) 时由系统分配, mongoose 在 open 时已 getsockname 回填到 loc.port
            // (网络序 -> 转 host 序)。没用上就是 0。
            req->localPort = (int)mg_ntohs(conn->loc.port);
            // 本端实际地址(给 JS 侧 socket.address()/localAddress 用)
            char *local_ip = mg_mprintf("%M", mg_print_ip, &conn->loc);
            req->localIp = std::string(local_ip ? local_ip : "");
            mg_free(local_ip);

            ConnInfo conn_info;
            conn_info.type = info.type;
            conn_info.object = object->guardPointer();
            conn_info.c = conn;
            conn_info.readLimitBytesPerSec = object->readLimit();   // 应用对象预设的下行限速
            conn_info.readLastMs = JZPlatform::getTickCountMs();
            // 监听连接保存证书, accept 出的连接据此初始化服务端 TLS
            conn_info.ssl = object->sslConfig();
            m_connMap[conn->id] = conn_info;
            // TCP 限速时先停读; UDP 不停读(由 READ 分支按数据报丢弃)
            if (conn_info.readLimitBytesPerSec > 0 && !conn->is_udp)
                conn->is_full = 1;
        }
    }
    else
    {
        //多线程, 可能已经不存在了
        auto conn_it = m_connMap.find(event->conn);
        if (conn_it == m_connMap.end())
        {
            return;
        }

        auto c = conn_it->second.c;
        if (event->netCmd == JZNetReqEvent::Net_Draining)
        {
            c->is_draining = 1;
        }
        else if (event->netCmd == JZNetReqEvent::Net_FinRes)
        {
            // FIN 往返第二步(见 mongoose.c 的 iolog): 上层处理完 MG_EV_FIN_REQ(JS 的 'end' 回调)后,
            // 回包已经排进发送队列 ⇒ 直接置 is_draining, 让 mongoose 走"**发送缓冲排空后**关连接"那一步。
            // 不绕 mg_call 再转一手事件: 那只是转到 mg_thread_fn 再做同一件事, 而这里本来就在 net 线程,
            // 直接改状态即可(语义不变)。
            c->is_draining = 1;
        }
        else if(event->netCmd == JZNetReqEvent::Net_Close)
        {
            // WebSocket: 先发一帧 CLOSE(对端看到 1000 正常关闭), 排空后再断 TCP;
            // 裸 TCP: 立即关(与原来一致)。
            if (c->is_websocket)
            {
                mg_ws_send(c, "", 0, WEBSOCKET_OP_CLOSE);
                c->is_draining = 1;
            }
            else
            {
                c->is_closing = 1;
            }
        }
        else if (event->netCmd == JZNetReqEvent::Net_ShutdownWrite)
        {
            // 半关闭: 只关写方向(见 shutdownWriteConn)。发送缓冲还有数据就先排队,
            // 等排空(MG_EV_WRITE 那条分支)再发 FIN —— 否则 mongoose 缓冲里剩下的字节会丢。
            if (c->send.len == 0)
                shutdownWriteConn(c);
            else
                conn_it->second.pendingShutdownWrite = true;
        }
        else if (event->netCmd == JZNetReqEvent::Net_HttpClientProxyTlsInit)
        {
            // HTTPS 经 HTTP 代理：在已连到代理的同一连接上，对真实目标做 TLS 握手。
            // SSL 配置取自连接建立时存入的 ConnInfo.ssl（由 setSsl 设置），SNI 主机为真实目标。
            initTls(c, conn_it->second.ssl, event->tlsHost);
            mg_tls_handshake(c);
        }
        else if (event->netCmd == JZNetReqEvent::Net_SetReadLimit)
        {
            // 下行接收限速: 更新 ConnInfo 限速参数
            conn_it->second.readLimitBytesPerSec = event->readLimitBytesPerSec;
            conn_it->second.readBudget = 0;
            conn_it->second.readLastMs = JZPlatform::getTickCountMs();
            // TCP: 限速时先停读(is_full=1), 由 MG_EV_POLL 按令牌桶恢复
            // UDP: 不停读(is_full 会让 recv 全停导致一个都收不到), 由 READ 分支按数据报丢弃
            if (!c->is_udp)
                c->is_full = (event->readLimitBytesPerSec > 0);
        }
        else if (event->netCmd == JZNetReqEvent::Net_Write)
        {
            if(c->is_draining || c->is_closing)
                return;

            const char* buf = event->buffer.data();
            int len = event->buffer.size();

            bool send_finished = true;
            if (event->writeCmd == WriteBin)
            {
                // JZNET_MAX_SEND 配成正数时, 防止 send buffer 无限膨胀导致 OOM; -1/0 不限
                if(sendBufferOverLimit(c->send.len, (size_t)len, JZNET_MAX_SEND))
                {
                    send_finished = false;
                    goto send_end;
                }
                send_finished = mg_send(c, buf, len);
            }
            else if (event->writeCmd == WriteWebSocketText)
            {
                if(sendBufferOverLimit(c->send.len, (size_t)len, JZNET_MAX_SEND))
                {
                    send_finished = false;
                    goto send_end;
                }
                send_finished = (mg_ws_send(c, buf, len, WEBSOCKET_OP_TEXT) >= len);
            }
            else if (event->writeCmd == WriteWebSocketBin)
            {
                if(sendBufferOverLimit(c->send.len, (size_t)len, JZNET_MAX_SEND))
                {
                    send_finished = false;
                    goto send_end;
                }
                send_finished = (mg_ws_send(c, buf, len, WEBSOCKET_OP_BINARY) >= len);
            }
            else if (event->writeCmd == WriteWebSocketPing)
            {
                if(sendBufferOverLimit(c->send.len, (size_t)len, JZNET_MAX_SEND))
                {
                    send_finished = false;
                    goto send_end;
                }
                send_finished = (mg_ws_send(c, buf, len, WEBSOCKET_OP_PING) >= len);
            }
            else if (event->writeCmd == WriteMqttMessage)
            {
                if(sendBufferOverLimit(c->send.len, 0, JZNET_MAX_SEND))
                {
                    send_finished = false;
                    goto send_end;
                }

                //mqtt 不需要检测， 发送失败会自动断开
                JZMgOptPacket *pkt = (JZMgOptPacket *)(event->extData.get());
                if (pkt->command == JZMgOptPacket::Publish)
                    mg_mqtt_pub(c, pkt->opt);
                else if (pkt->command == JZMgOptPacket::Subscribe)
                    mg_mqtt_sub(c, pkt->opt);
                else if (pkt->command == JZMgOptPacket::Unsubscribe)
                    mg_mqtt_unsub(c, pkt->opt);
                else
                {
                    JZ_UNREACHABLE();
                }
            }
            else if (event->writeCmd == WriteMqttServerResp)
            {
                JZMgServerPacket *pkt = (JZMgServerPacket *)(event->extData.get());
                mg_mqtt_send_header(c, pkt->cmd, pkt->flags, pkt->len);
                if (pkt->buffer.size() > 0)
                {
                    len = pkt->buffer.size();
                    if(sendBufferOverLimit(c->send.len, pkt->buffer.size(), JZNET_MAX_SEND))
                    {
                        send_finished = false;
                        goto send_end;
                    }
                    send_finished = mg_send(c, pkt->buffer.data(), pkt->buffer.size());
                }
            }
            else if (event->writeCmd == WriteUdp)
            {
                //udp 也不检测失败（UDP 不走 iobuf，无需限制）
                JZUdpWriteData *udp_data = (JZUdpWriteData *)(event->extData.get());
                if (udp_data && !udp_data->ip.empty())
                {
                    mg_addr addr;
                    memset(&addr, 0, sizeof(addr));
                    if (mg_aton(mg_str(udp_data->ip.c_str()), &addr))
                    {
                        addr.port = mg_htons((uint16_t)udp_data->port);
                        c->rem = addr;
                    }
                }
                mg_send(c, buf, len);
            }

send_end:            
            if(!send_finished)
            {
                jzWarning() << "send faild, net close buf len" << c->send.len << ", try len" << len;
                c->is_closing = 1;
            }
        }        
        else if (event->netCmd == JZNetReqEvent::Net_HttpReplyFinish)
        {
            c->is_resp = 0;
        }
        else
        {   
            JZ_UNREACHABLE();
        }
    }
}

void JZNetThread::wakeUpNet()
{
    mg_wakeup(m_mgr, 1, nullptr, 0);
}

void JZNetThread::addObject(JZNetObject *object)
{
    bool need_lock = JZThread::currentThreadId() != this->id();
    if (need_lock)
    {
        JZMutexLocker locker(&m_objectMutex);
        m_objectList.push_back(object);
        if (m_objectList.size() == 1 && !isRunning())
            start();
    }
    else
    {
        //在 accpet 时间中创建的 object 会走到这里
        m_objectList.push_back(object);
    }
}

void JZNetThread::removeObject(JZNetObject *object)
{
    JZMutexLocker locker(&m_objectMutex);
    if(m_objectList.size() == 0)
        return;

    vec_removeAll(m_objectList, object);
    for(auto &it : m_connMap)
    {
        if (it.second.object.object() == object) 
        {
            it.second.object = JZObjectPointer();
            break;
        }
    }
}

void JZNetThread::bindObject(uint64_t conn, JZNetObject* object)
{
    auto it = m_connMap.find(conn);
    it->second.object = object->guardPointer();
}

//JZNetObject
JZ_OBJECT_IMPL(JZNetObject, JZObject)

JZNetObject::JZNetObject(JZObject *parent)
    :JZObject(parent)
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
        JZNetResEvent* net_event = (JZNetResEvent*)event;

        // 事件携带的连接地址(客户端 CONNECT): 先落到对象上再回调,
        // 这样 onNetEvent / sigConnected / JS 'connect' 里 peerIp() 已经有值。
        auto addr_data = std::dynamic_pointer_cast<JZNetAddrResData>(net_event->extData);
        if (addr_data)
            setConnAddr(addr_data->addr);

        onNetEvent(net_event);

        // ---- FIN 往返第一步(放在父类, 所有协议共享; 见 JZNet/mongoose.c 的 iolog) ----
        // 上面的 onNetEvent 已经让上层(JS 的 'end' 回调)把回包写进发送队列了 ⇒ 现在告诉 net 线程
        // "可以收尾了": 置 is_draining, 等发送缓冲排空再关连接。于是"收到 FIN 才回写"的 Node 惯用法成立。
        if (net_event->event == JZ_NET_EV_FIN_REQ)
            postFinRes();
        return true;
    }

    return JZObject::event(event);
}

JZNetObject *JZNetObject::onAccept(uint64_t conn, const JZNetAddr &addr)
{
    return nullptr;
}

void JZNetObject::setConnAddr(const JZNetAddr &addr)
{
    // 只覆盖拿到的部分: 端口 0 = 未知, 不要把已知值抹掉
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

// FIN 往返的第二步(见 JZNet/mongoose.c 的 iolog 与 JZNetObject::event):
// 上层处理完 MG_EV_FIN_REQ 之后调用 ⇒ net 线程置 is_draining(mongoose 排空发送缓冲后关连接)。
void JZNetObject::postFinRes()
{
    if (m_conn == INVALID_NET_HANDLE)
        return;   // 上层已经自己关了(例如在 'end' 回调里 destroy()): 不用再收尾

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
    if (rateBytesPerSec < 0) rateBytesPerSec = 0;
    m_readLimitBytesPerSec = rateBytesPerSec;

    JZNetReqEvent *req = new JZNetReqEvent();
    req->netCmd = JZNetReqEvent::Net_SetReadLimit;
    req->conn = m_conn;
    req->readLimitBytesPerSec = rateBytesPerSec;
    postReqEvent(req);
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

    JZSemaphore sem;

    JZNetOpenReq result;
    result.object = this;
    result.info = info;

    JZNetReqEvent* req = new JZNetReqEvent();
    req->netCmd = JZNetReqEvent::Net_Open;
    req->openReq = &result;
    req->sem = &sem;
    req->extData = data;

    auto inst = JZNetThread::instance();
    jzApp->postEvent(inst, req);
    inst->wakeUpNet();
    sem.acquire();

    if (result.conn != INVALID_NET_HANDLE)
    {
        m_conn = result.conn;
        m_connType = info.type;
        m_localPort = result.localPort;
        m_localIp = result.localIp;
        m_writeEnded = false;              // 新连接: 清掉上一次的半关闭标记
    }

    return (result.conn != INVALID_NET_HANDLE);
}

void JZNetObject::shutdownWrite()
{
    if (m_conn == INVALID_NET_HANDLE)
        return;

    JZNetReqEvent* req = new JZNetReqEvent();
    req->netCmd = JZNetReqEvent::Net_ShutdownWrite;
    req->conn = m_conn;
    postReqEvent(req);
    // ⚠ 刻意**不清** m_conn / m_pendingBytes: 连接还活着(读方向继续), 只是不再写。
    m_writeEnded = true;
}

void JZNetThread::shutdownWriteConn(mg_connection *c)
{
    if (!c || !c->fd)
        return;

    // 半关闭(对齐 Node 的 socket.end()): 只关**写方向** —— 给对端发 FIN(它因此收到 'end'),
    // 本端读方向继续、连接不拆; 真正断开靠对端关闭或 close()/destroy()。
    // ⚠ **不改 mongoose 源码**: 这里只读它连接结构里的 fd(与已有的 c->is_draining / c->is_closing
    //    同一层), 对 OS socket 调 shutdown()。没有 shutdown 的平台退回"排空后关闭"(旧行为)。
#if defined(_WIN32)
    ::shutdown((SOCKET)(uintptr_t)c->fd, SD_SEND);
#elif defined(__unix__) || defined(__APPLE__) || defined(__linux__)
    ::shutdown((int)(intptr_t)c->fd, SHUT_WR);
#else
    c->is_draining = 1;
#endif
}

void JZNetObject::closeConn(bool closeImmediate)
{    
    if(m_conn == INVALID_NET_HANDLE)
    {
        return;
    }

    JZNetReqEvent* req = new JZNetReqEvent();
    req->conn = m_conn;
    if(!closeImmediate)
        req->netCmd = JZNetReqEvent::Net_Draining;
    else
        req->netCmd = JZNetReqEvent::Net_Close;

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
        // 对齐 Node: 半关闭(写入结束)之后不再接受写入。Node 是异步抛 ERR_STREAM_WRITE_AFTER_END,
        // 这里只在 C++ 层丢弃(JS 侧 net/stream 包装另有更友好的报错), 避免把半关连接写坏。
        jzWarning() << "write after end(半关闭), 丢弃 " << len << " 字节";
        return;
    }

    JZNetReqEvent* req = new JZNetReqEvent();
    req->netCmd = JZNetReqEvent::Net_Write;
    req->writeCmd = type;
    req->conn = m_conn;
    req->buffer = JZByteArray((const char*)buf, len);

    postReqEvent(req);
}

//JZNet
void JZNet::setConfig(JZNetConfig config)
{
    g_netConfig = config;
    JZNET_MAX_RECV = config.maxRecvSize;
    JZNET_MAX_SEND = config.maxSendSize;
}