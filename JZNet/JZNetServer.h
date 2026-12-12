#ifndef MG_SERVER_H_
#define MG_SERVER_H_
#include <map>
#include <deque>
#include <functional>
#include "JZNetObject.h"
#include "JZTimer.h"

class JZNetClient;
class JZFRAMEWORK_API JZNetServer : public JZNetObject
{
public:
    JZNetServer(JZObject *parent = nullptr);
    ~JZNetServer();

    void setToken(std::string token);
    std::string token();

    // 每台客户端各用自己的 token 时用它: 握手明文里报 id, 这里现查这台客户端的 token。
    // 返回空 = 未注册/已停用 → 握手阶段直接拒(不给对端派生密钥的机会)。设了它就不看 setToken。
    typedef std::function<std::string(const std::string &clientId)> ClientTokenResolver;
    void setClientTokenResolver(ClientTokenResolver resolver);

    // 这条连接在握手明文里自称的 id(控制面拿它核对 hello.agentId); 未知连接返回空。
    std::string clientIdOf(uint64_t c) const;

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
    ClientTokenResolver m_clientTokenResolver;
    std::map<uint64_t, JZNetClient*> m_clients;
    // 记录每个连接进入握手(ConnectingState)的起始时间,用于超时判断
    std::map<uint64_t, int64_t> m_handTime;
};

#endif // ! MG_SERVER_H_
