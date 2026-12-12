#include <string>
#include "JZNetClient.h"
#include "JZPlatform.h"
#include "JZLog.h"
#include "JZApplication.h"
#include "JZElapsedTimer.h"
#include "JZCrypto.h"
#include "JZNetServer.h"
#include "JZDebug.h"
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

void JZNetClient::setClientId(std::string clientId)
{
    m_clientId = clientId;
}

std::string JZNetClient::clientId()
{
    return m_clientId;
}

void JZNetClient::setTokenResolver(TokenResolver resolver)
{
    m_tokenResolver = std::move(resolver);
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

void JZNetClient::connectToHost(std::string ip, int port)
{
    JZ_ASSERT(!m_conn);

    JZSocketInfo info;
    info.type = JZSocketInfo::TcpSocket;
    info.url = ip + ":" + to_string(port);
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
        closeInternal(false);                  
    }
}

void JZNetClient::sendHandPacket(const JZNetPack *packet)
{
    JZByteArray buffer = m_packet.formatPacket(packet);
    writeConn(WriteBin, buffer.data(), buffer.size());
}

void JZNetClient::sendPacket(const JZNetPack *packet)
{
    if (m_state != ConnectedState)
    {
        jzWarning() << "not connected";
        return;
    }
    
    JZByteArray buffer = m_packet.formatPacket(packet);
    writeConn(WriteBin, buffer.data(), buffer.size());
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
    if (ev == JZ_NET_EV_CONNECT)
    {
        m_packet.clearPacket();
        m_packet.resetCrypto();

        // 客户端主动发起握手,先给服务器发送 Hand
        if (m_server == nullptr && m_state == ConnectingState)
        {
            JZNetPackHand hand;
            // 身份标签(明文): 服务端按它查这台客户端的 token。token 本身不进明文。
            hand.clientId = m_clientId;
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
    else if (ev == JZ_NET_EV_CLOSE)
    {
        if (m_conn)
        {
            m_conn = INVALID_NET_HANDLE;
            closeInternal(false);
        }
    }
    else if (ev == JZ_NET_EV_READ)
    {
        m_packet.append(event->binData.data(), event->binData.size());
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
                    // 身份: 对端自称的 id(控制面之后要拿它核对 hello.agentId)
                    m_clientId = hand->clientId;

                    // 有解析器 = 每台客户端各有自己的 token: 按明文 id 现查。
                    // 查不到(未注册/已停用/没带 id)就不可能有正确密钥,直接掐断 ——
                    // 不给对端任何提示,与"token 写错"的表现一致(不给枚举注册表的机会)。
                    std::string token = m_token;
                    if (m_tokenResolver)
                    {
                        token = m_tokenResolver(hand->clientId);
                        if (token.empty())
                        {
                            jzWarning().noquote().nospace()
                                << "拒绝未注册的客户端: id=\"" << hand->clientId
                                << "\" 来自 " << peerIp() << ":" << peerPort()
                                << " (在服务端管理台注册后才有 token)";
                            closeInternal(true);
                            return;
                        }
                    }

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
    else if (ev == JZ_NET_EV_ERROR)
    {
        closeInternal(true);
    }
}