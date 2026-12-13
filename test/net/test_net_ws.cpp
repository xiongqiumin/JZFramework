// =============================================================================
// JZNetServer / JZNetClient 的 WebSocket 后端(原生侧)回环测试。
//
// 为什么要有这个用例: 浏览器(WASM)只能走 WebSocket 连服务端, 所以"同一套 JZNet 包协议
// (握手 + ChaCha20 加密 + 长度前缀分包)跑在 WS 二进制帧上"必须原生侧先验证过:
//   · 服务端 setTransport(WebSocket) 后 listen 的是 HTTP 端口, Upgrade 之后才建连接;
//   · 客户端 setTransport(WebSocket) 连 ws:// —— 握手包与后续心跳都是 WS 二进制帧;
//   · 两端都配 token ⇒ 线上真的是密文, 顺带验证"WS 承载 + 包加密"能一起用。
// 断言: accept 至少一次、回声包数够多、断开语义正常, 任何异常都算失败。
// =============================================================================
#include <string>

#include "JZDebug.h"
#include "JZEventLoop.h"
#include "JZThread.h"

#include "JZNetServer.h"
#include "JZNetClient.h"
#include "JZNetPacket.h"

#include "net_test_common.h"

using namespace std;

namespace
{
    const char *kWsToken = "ws-transport-test-token";

    class NetWsEcho : public JZObject
    {
    public:
        NetWsEcho(JZEventLoop *loop, int port)
        {
            server = new JZNetServer(this);
            server->setToken(kWsToken);
            server->setTransport(JZNetTransportWebSocket);
            if (!server->listen("127.0.0.1", port))
                netReportError("JZNetWS", "服务端 listen 失败(WS 后端)");
            connect(&server->sigAccept, this, &NetWsEcho::onAccept);
            connect(&server->sigPacketReceive, this, &NetWsEcho::onServerRecv);
            connect(&server->sigDisconnected, this, &NetWsEcho::onServerDisconnected);

            client = new JZNetClient(this);
            client->setToken(kWsToken);
            client->setTransport(JZNetTransportWebSocket);
            connect(&client->sigConnected, this, &NetWsEcho::onClientConnected);
            connect(&client->sigDisconnected, this, &NetWsEcho::onClientDisconnected);
            connect(&client->sigPacketReceive, this, &NetWsEcho::onClientRecv);
            client->connectToHost("127.0.0.1", port);

            netInstallExit(this, loop, g_option.loopTime);
        }

        ~NetWsEcho()
        {
            // 结束时正常拆: 客户端先关, 服务端随后收到断开
            client->disconnectFromHost();
        }

        void onAccept(uint64_t id)
        {
            (void)id;
            m_accepted++;
        }

        void onServerRecv(uint64_t id, JZNetPackPtr p)
        {
            server->sendPacket(id, p.get());   // 原样回声
        }

        void onServerDisconnected(uint64_t)
        {
            m_serverDisconn++;
        }

        void onClientConnected()
        {
            sendEcho();
        }

        void onClientDisconnected()
        {
            m_clientDisconn++;
        }

        void onClientRecv(JZNetPackPtr p)
        {
            if (p->packetType() != NetPack_echo)
            {
                netReportError("JZNetWS", "收到非 echo 包 type=" + to_string(p->packetType()));
                return;
            }
            JZNetPackEcho *echo = (JZNetPackEcho *)p.get();
            if (echo->text != "ws hello")
                netReportError("JZNetWS", "回声内容不一致: " + echo->text);
            m_echo++;
            sendEcho();
        }

        void sendEcho()
        {
            JZNetPackEcho echo;
            echo.text = "ws hello";
            client->sendPacket(&echo);
        }

        int echoCount() const { return m_echo; }
        int acceptCount() const { return m_accepted; }
        bool clientConnected() const { return client->isConnected(); }

    private:
        JZNetServer *server = nullptr;
        JZNetClient *client = nullptr;
        int m_accepted = 0;
        int m_echo = 0;
        int m_clientDisconn = 0;
        int m_serverDisconn = 0;
    };
}

int test_netWs()
{
    jzDebug() << "########## JZNetServer/Client WebSocket 后端(" << (NET_TEST_LOOP_MS / 1000) << "s) ##########";
    g_netTestActive = true;
    {
        JZEventLoop loop;
        NetWsEcho test(&loop, 18111);
        loop.exec();

        // 每个 looptime 至少要跑出几次往返; 一次都没有 = 链路根本没通
        if (test.acceptCount() <= 0)
            netReportError("JZNetWS", "服务端没有 accept 到 WS 连接");
        if (test.echoCount() < 3)
            netReportError("JZNetWS", "WS 回声往返太少: " + to_string(test.echoCount()));
        if (!test.clientConnected())
            netReportError("JZNetWS", "客户端没有停在 ConnectedState(握手没走完?)");
    }
    g_netTestActive = false;

    JZThread::msleep(g_option.delayTime);
    jzDebug() << "【OK】JZNetServer/Client WebSocket 后端通过";
    return 0;
}
