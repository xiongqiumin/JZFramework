#ifndef MG_SERVER_H_
#define MG_SERVER_H_
#include <map>
#include <deque>
#include "JZNetObject.h"
#include "JZTimer.h"

class JZNetClient;
class JZFRAMEWORK_API JZNetServer : public JZNetObject
{
public:
    JZNetServer(JZObject *parent = nullptr);
    ~JZNetServer();

    // 握手口令: 只有一份, 与对端(客户端 setToken)一致才能派生 ChaCha20 密钥。
    // 它只管加密, 不认身份 —— "谁是他" 由应用层(hello)核对。
    void setToken(std::string token);
    std::string token();

    // 监听传输后端(见 JZNetObject.h 的 JZNetTransport), 建 listen 之前设置:
    //   · Tcp       : 裸 TCP(默认), 客户端 JZNetClient 走 TcpSocket;
    //   · WebSocket : 监听 HTTP 端口, Upgrade 后走 WS 二进制帧 —— 浏览器(wasm)客户端只能这样连。
    // ⚠ wasm(浏览器)不能开监听, 那边 listen() 一律失败(见 cpp 里的提示); 这个后端是给原生服务端用的。
    void setTransport(JZNetTransport t) { m_transport = t; }
    JZNetTransport transport() const { return m_transport; }

    bool listen(int port);
    bool listen(std::string ip, int port);
    void close();
    bool isListening() const;  

    void sendPacket(uint64_t c, const JZNetPack *pack);
    void sendPacketToAll(const JZNetPack *pack);
    void sendPacketToAllExclude(uint64_t c, const JZNetPack *pack);

    void closeClient(uint64_t c);

jz_signals:    
    JZSignal<uint64_t> sigAccept;
    JZSignal<uint64_t> sigDisconnected;
    JZSignal<uint64_t, JZNetPackPtr> sigPacketReceive;

protected:
    friend JZNetClient;

    void onClientDisconnect();
    void onClientPackReceive(JZNetPackPtr ptr);

    void onNetEvent(JZNetResEvent*event);
    virtual JZNetObject *onAccept(uint64_t conn, const JZNetAddr &addr) override;

    void onHandTimer();
    void removeHandInfo(uint64_t conn);

    JZTimer *m_timer;
    std::string m_token;
    JZNetTransport m_transport = JZNetTransportTcp;
    std::map<uint64_t, JZNetClient*> m_clients;
    // 记录每个连接进入握手(ConnectingState)的起始时间,用于超时判断
    std::map<uint64_t, int64_t> m_handTime;
};

#endif // ! MG_SERVER_H_
