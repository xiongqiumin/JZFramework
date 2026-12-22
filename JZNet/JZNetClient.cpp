#include <string>
#include <cstring>
#include "JZNetClient.h"
#include "JZPlatform.h"
#include "JZLog.h"
#include "JZApplication.h"
#include "JZElapsedTimer.h"
#include "JZCrypto.h"
#include "JZNetServer.h"
#include "JZDebug.h"
#include "JZStd.h"
#include "JZUuid.h"

using namespace std;

JZNetClient::JZNetClient(JZObject *parent)
    : JZNetObject(parent), sigConnected(this), sigDisconnected(this), sigPacketReceive(this)
{    
    m_conn = INVALID_NET_HANDLE;  
    m_waitPacket = false;
    m_state = UnconnectedState;
    m_server = nullptr;
}

JZNetClient::~JZNetClient()
{
    disconnectFromHost();
}

SocketState JZNetClient::state() const
{
    return m_state;
}

void JZNetClient::setToken(std::string token)
{
    m_token = token;
}

std::string JZNetClient::token()
{
    return m_token;
}

void JZNetClient::setLastError(std::string error)
{
    m_error = error;
}

std::string JZNetClient::lastError()
{
    return m_error;
}

void JZNetClient::clearLastError()
{
    m_error.clear();
}

void JZNetClient::setTransport(JZNetTransport t)
{
#if defined(__EMSCRIPTEN__)
    if (t != JZNetTransportWebSocket)
    {
        jzWarning() << "wasm: 只有 WebSocket 后端可用, 忽略 Tcp";
        t = JZNetTransportWebSocket;
    }
#endif
    m_transport = t;
}

void JZNetClient::connectToHost(std::string ip, int port)
{
    JZ_ASSERT(!m_conn);

    // 带 scheme 的一律当显式 URL(端口已经在里面, 不再拼 port)
    if (ip.find("://") != std::string::npos)
    {
        connectToUrl(ip);
        return;
    }

    connectToUrl((m_transport == JZNetTransportWebSocket ? "ws://" : "tcp://") + ip + ":" + to_string(port));
}

void JZNetClient::connectToUrl(const std::string &url)
{
    JZ_ASSERT(!m_conn);

    JZSocketInfo info;
    info.url = url;
    // ws/wss 一定是 WebSocket; 显式 tcp:// 或裸 "host:port" 按当前 transport
    if (str_startsWith(str_toLower(url), "ws://") || str_startsWith(str_toLower(url), "wss://"))
    {
        info.type = JZSocketInfo::WebSocket;
        m_transport = JZNetTransportWebSocket;
    }
    else
    {
#if defined(__EMSCRIPTEN__)
        // 浏览器没有裸 socket: 只有 WebSocket 可用
        info.type = JZSocketInfo::WebSocket;
        m_transport = JZNetTransportWebSocket;
        if (str_startsWith(str_toLower(url), "tcp://"))
            info.url = "ws://" + url.substr(strlen("tcp://"));
#else
        info.type = (m_transport == JZNetTransportWebSocket) ? JZSocketInfo::WebSocket
                                                            : JZSocketInfo::TcpSocket;
        if (str_startsWith(str_toLower(url), "tcp://"))
            info.url = url.substr(strlen("tcp://"));
#endif
    }

    openConn(info);
    m_state = ConnectingState;
}

bool JZNetClient::waitForConnected(int ms)
{
    JZElapsedTimer t;
    t.start();
    while (!t.hasExpired(ms))
    {
        if (m_state == ConnectedState)
            return true;
        else if (m_state == UnconnectedState)
            return false;

        jzApp->processEvents();
        JZThread::msleep(20);
    }
    return false;
}

bool JZNetClient::isConnected()
{
    return m_state == ConnectedState;
}

void JZNetClient::closeInternal(bool is_error)
{
    if (m_conn != INVALID_NET_HANDLE)
    {
        closeConn(is_error);
        m_conn = INVALID_NET_HANDLE;
    }

    m_packet.clearPacket();
    m_waitPacket = false;

    int pre_state = m_state;
    m_state = UnconnectedState;
    if (pre_state == ConnectedState)
        sigDisconnected.emit();
}

void JZNetClient::disconnectFromHost()
{
    if (m_conn)
    {
        // 主动断开也写原因: 上层 onDisconnected 统一从 lastError() 取, 拿不到就只剩"断了"。
        // 网络错误已经写进 m_error 时不覆盖它(比如 ERROR 之后的对端关闭)。
        if (m_error.empty())
            setLastError("本地主动断开");
        closeInternal(false);                  
    }
}

void JZNetClient::sendHandPacket(const JZNetPack *packet)
{
    JZByteArray buffer = m_packet.formatPacket(packet);
    writeConn(packetWriteCmd(), buffer.data(), buffer.size());
}

void JZNetClient::sendPacket(const JZNetPack *packet)
{
    if (m_state != ConnectedState)
    {
        jzWarning() << "not connected";
        return;
    }
    
    JZByteArray buffer = m_packet.formatPacket(packet);
    writeConn(packetWriteCmd(), buffer.data(), buffer.size());
}

JZNetPackPtr JZNetClient::waitPacket(int ms)
{
    return waitPacketByType(-1, ms);
}

JZNetPackPtr JZNetClient::waitPacketByType(int packet_type,int ms)
{
    if (!m_conn)
        return JZNetPackPtr();

    int64_t t = JZPlatform::getTickCountMs();
    int64_t end = t + ms;

    m_waitPacket = true;
    while (t < end)
    {
        jzApp->processEvents();        

        JZNetPackPtr pkt;
        if(packet_type == -1)
            pkt = m_packet.takePacket();
        else
            pkt = m_packet.takePacketByType(packet_type);

        if (pkt)
        {            
            m_waitPacket = false;
            return pkt;
        }

        JZThread::msleep(20);
        t = JZPlatform::getTickCountMs();
    }    
    m_waitPacket = false;
    return JZNetPackPtr();
}

void JZNetClient::clearPacket()
{
    m_packet.clearPacket();    
}


void JZNetClient::onNetEvent(JZNetResEvent *event)
{
    if (m_conn == INVALID_NET_HANDLE)
        return;

    //可能先发送了error, 内部已经断开，后续发close    
    if (m_conn != event->conn && event->event == JZ_NET_EV_CLOSE)        
        return;

    JZ_ASSERT(m_conn == event->conn);
    
    int ev = event->event;
    // WebSocket 后端: 握手完成(WS_OPEN)与裸 TCP 的 CONNECT 同一语义;
    // 数据是一帧 WS 二进制消息, 与裸 TCP 的 READ 同一语义(都是"一段 JZNet 字节流")。
    //
    // ⚠ WebSocket 连接上 CONNECT 只是**底层 TCP 连上了**, WS 升级/子协议协商还没完
    //   (mongoose 先 MG_EV_CONNECT 再 MG_EV_WS_OPEN)。这时发 Hand 会以裸字节写出去,
    //   两端 nonce/密钥从此错位(实测: 客户端收 HandRes 时 tag 校验必挂)。所以 WS 连接
    //   的 JZNet 握手一律等 WS_OPEN。
    if (ev == JZ_NET_EV_CONNECT && isWebSocketConn())
        return;

    if (ev == JZ_NET_EV_CONNECT || ev == JZ_NET_EV_WS_OPEN)
    {
        m_packet.clearPacket();
        m_packet.resetCrypto();

        // 客户端主动发起握手,先给服务器发送 Hand
        // (服务端 accept 出的对象由 JZNetServer 建好后等客户端的 Hand, 这里不用发东西)
        if (m_server == nullptr && m_state == ConnectingState)
        {
            JZNetPackHand hand;
            if (!m_token.empty())
            {
                // 必须先发送一个没加密的,在加密
                hand.nonce = JZUuid::createUuid().toString();
            }
            sendHandPacket(&hand);

            // 客户端侧: 用与服务器一致的 token 派生 ChaCha20 密钥, 之后即可解密服务器回包并加密自身发包。
            // 必须在发送 Hand(明文)之后再启用, 否则 Hand 会被加密导致服务器无法解析。
            if (!m_token.empty())
            {
                std::string token = "JZ" + hand.nonce + m_token;
                m_packet.setPassword(token, true);   // 客户端角色
            }
        }
    }
    else if (ev == JZ_NET_EV_WS_CTL)
    {
        // PING/PONG/CLOSE 帧: 交给传输层自己处理(mongoose / 浏览器都已回 pong),
        // JZNet 协议只认二进制消息体。
    }
    else if (ev == JZ_NET_EV_CLOSE)
    {
        // 对端关闭(含 FIN)。记下原因, 让 onDisconnected 回调能用 lastError() 拿到。
        // socket error 会另走 ERROR 分支并写更具体的原因, 这里不覆盖已有的 error。
        if (m_error.empty())
            setLastError("对端关闭连接");
        if (m_conn)
        {
            m_conn = INVALID_NET_HANDLE;
            closeInternal(false);
        }
    }
    else if (ev == JZ_NET_EV_READ || ev == JZ_NET_EV_WS_MSG)
    {
        onDataArrived(event->binData);
    }
    else if (ev == JZ_NET_EV_ERROR)
    {
        // mongoose 把具体错误(如 socket error / connect failed)放在 binData 里。
        // 以前这里直接 closeInternal, 错误串被丢弃, 上层只知道"断了"不知道为什么 ——
        // 断线排查必须靠原因, 存进 lastError 并打一条日志。
        std::string reason = str_fromUtf8(event->binData);
        if (reason.empty())
            reason = "网络错误(无详细信息)";
        setLastError(reason);
        jzWarning().noquote().nospace() << "连接断开(JZ_NET_EV_ERROR): " << reason;
        closeInternal(true);
    }
}

void JZNetClient::onDataArrived(const JZByteArray &data)
{
    m_packet.append(data.data(), data.size());
    if (!m_packet.parse())
    {
        // 加密模式下最常见的失败原因就是**两端 token 不一致**: 密钥不同, 密文校验通不过,
        // 表现成"TCP 连上了但永远不上线"。不给一句日志, 运维只能靠猜。
        jzWarning().noquote()
            << (m_token.empty() ? "报文解析失败(明文模式)"
                                : "报文解析/解密失败: 多半是两端 token 不一致");
        closeConn(true);
        disconnectFromHost();
        return;
    }

    if (m_state == ConnectingState)
    {
        auto pkt = m_packet.takePacket();
        if (!pkt)
            return;

        if (m_server == nullptr)
        {
            // 客户端侧:等待服务器的握手回包
            if (pkt->packetType() == NetPack_handRes)
            {
                m_state = ConnectedState;
                sigConnected.emit();
            }
            else
            {
                jzWarning() << "unknow packet in connecting state" << pkt->packetType();
                closeInternal(true);
            }
        }
        else
        {
            // 服务器侧:收到客户端的 Hand,校验后回 HandRes
            if (pkt->packetType() == NetPack_hand)
            {
                JZNetPackHand *hand = (JZNetPackHand *)pkt.get();
                // 单一握手口令: 两端都配了 token 才派生密钥, 都没配 = 明文。
                const std::string &token = m_token;

                if (hand->nonce.empty() != token.empty())
                {
                    jzWarning() << "client server token not equal";
                    closeInternal(true);
                }
                else
                {
                    if (!hand->nonce.empty())
                    {
                        std::string key = "JZ" + hand->nonce + token;
                        m_packet.setPassword(key, false);  // 服务器侧角色(被 accept 的连接)
                    }

                    JZNetPackHandRes hand_res;
                    sendHandPacket(&hand_res);

                    m_state = ConnectedState;
                    m_server->sigAccept.emit(m_conn);
                }
            }
            else
            {
                jzWarning() << "unknow packet in connecting state" << pkt->packetType();
                closeInternal(true);
            }
        }

        if (m_state != ConnectedState)
            return;
    }

    while (!m_waitPacket)
    {
        auto pkt = m_packet.takePacket();
        if (pkt)
        {
            sigPacketReceive.emit(pkt);
        }
        else
            break;
    }
}