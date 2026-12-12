#ifndef MG_CLIENT_H_
#define MG_CLIENT_H_
#include <string>
#include <functional>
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

    void setToken(std::string token);
    std::string token();

    // 握手明文里自报的身份(客户端侧填)。服务端侧收到 Hand 后回填成"对端自称的 id",
    // 控制面用它核对 hello.agentId —— 两者不一致说明拿别人的 token 冒充。
    void setClientId(std::string clientId);
    std::string clientId();

    // 服务端侧: 按"握手明文里的 clientId"查这台客户端自己的 token 派生密钥。
    // 返回空 = 未注册/已停用 → 直接掐断(没有密钥, 后续任何包都解不开)。
    // ⚠ 设了解析器就不用进程级的 setToken; 两者都没设 = 明文(不加密)。
    typedef std::function<std::string(const std::string &clientId)> TokenResolver;
    void setTokenResolver(TokenResolver resolver);

    void connectToHost(std::string ip, int port);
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

    JZNetPacketProcessor m_packet;
    std::string m_error;        
    bool m_waitPacket;
    SocketState m_state;
    JZNetServer *m_server;
    std::string m_token; 
    std::string m_clientId;
    TokenResolver m_tokenResolver;
};

#endif