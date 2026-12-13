#ifndef MG_CLIENT_H_
#define MG_CLIENT_H_
#include <string>
#include "JZNetObject.h"
#include "JZNetPacket.h"
#include "JZNetPacketProcessor.h"

class JZNetServer;
class JZFRAMEWORK_API JZNetClient : public JZNetObject
{
public:
    JZNetClient(JZObject *parent = nullptr);
    ~JZNetClient();

    SocketState state() const;

    // 握手口令(两端一致才能派生 ChaCha20 密钥); 空 = 明文。它只负责加密, 不认身份。
    void setToken(std::string token);
    std::string token();

    // 传输后端(见 JZNetObject.h 的 JZNetTransport)。默认: 原生 = Tcp, wasm(浏览器) = WebSocket。
    // ⚠ wasm 下只能 WebSocket: 设成 Tcp 会打一条告警并按 WebSocket 连(浏览器没有裸 socket)。
    void setTransport(JZNetTransport t);
    JZNetTransport transport() const { return m_transport; }

    // 连接(按当前 transport 拼 URL)。ip 里带 "://" 时原样当 URL 用(端口已在里面)。
    void connectToHost(std::string ip, int port);
    // 显式 URL: "ws://host:port[/path]" / "wss://..."(自动切 WebSocket), "tcp://host:port" 或 "host:port"。
    void connectToUrl(const std::string &url);
    void disconnectFromHost();
    bool isConnected();
    bool waitForConnected(int ms);

    void sendPacket(const JZNetPack *packet);
    JZNetPackPtr waitPacket(int ms = 5 * 1000);
    JZNetPackPtr waitPacketByType(int packet_type,int ms = 5 * 1000);        
    void clearPacket();    
    
    std::string lastError();    
    void clearLastError();
   
jz_signals:
    JZSigVoid sigConnected;
    JZSigVoid sigDisconnected;
    JZSignal<JZNetPackPtr> sigPacketReceive;

protected:
    friend JZNetServer;

    void onNetEvent(JZNetResEvent*event);
    void setLastError(std::string error);    
    void closeInternal(bool is_error);
    void sendHandPacket(const JZNetPack *packet);

    // 这条连接是不是承载在 WebSocket 上(客户端 WebSocket / 服务端 accept 出的 WebSocketServer)
    bool isWebSocketConn() const
    {
        return m_connType == JZSocketInfo::WebSocket || m_connType == JZSocketInfo::WebSocketServer;
    }
    // JZNet 包在线上是"裸字节"还是"一帧 WS 二进制消息"
    SocketWrite packetWriteCmd() const { return isWebSocketConn() ? WriteWebSocketBin : WriteBin; }

    // 收到一段数据(裸 TCP 的 READ / WS 帧): 喂给包处理器并按当前状态推进握手/上交包
    void onDataArrived(const JZByteArray &data);

    JZNetPacketProcessor m_packet;
    std::string m_error;        
    bool m_waitPacket;
    SocketState m_state;
    JZNetServer *m_server;
    std::string m_token;
    JZNetTransport m_transport =
#if defined(__EMSCRIPTEN__)
        JZNetTransportWebSocket;   // 浏览器只有 WebSocket
#else
        JZNetTransportTcp;
#endif
};

#endif