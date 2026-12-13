// =============================================================================
// JZNetServer(WebSocket) 回声服务 —— 给 wasm(浏览器)客户端联调用的本地服务端。
//
// 为什么要单独一个程序: 浏览器侧只有 WebSocket(见 JZNetTransport), 而现有 e2e 都是
// "原生客户端 + 原生服务端" 同进程跑, 没法验证 wasm 真的能连上来。测试里的用法:
//   net_ws_echo_server --port 18111 --token jz-test-token --seconds 60
//   (浏览器打开 /ws/index.html, 由 test/net/ws/serve.py 提供 COOP/COEP 头)
//
// 判据: 至少 accept 到一条连接、收到并回声过至少一条 echo 包 —— 否则退出码 1。
// 协议与原生 e2e 完全一致(握手 + ChaCha20-Poly1305 + 长度前缀分包), 只是承载是 WS 帧。
// =============================================================================
#include <stdio.h>
#include <stdlib.h>
#include <string>

#include "JZApplication.h"
#include "JZEventLoop.h"
#include "JZNetServer.h"
#include "JZNetPacket.h"
#include "JZTimer.h"

using namespace std;

int main(int argc, char *argv[])
{
    JZApplication app;

    int port = 18111;
    int seconds = 60;
    string token = "jz-test-token";   // 固定夹具值, 扫描脚本白名单里也有它
    for (int i = 1; i < argc; ++i)
    {
        string a = argv[i];
        if (a == "--port" && i + 1 < argc)
            port = atoi(argv[++i]);
        else if (a == "--seconds" && i + 1 < argc)
            seconds = atoi(argv[++i]);
        else if (a == "--token" && i + 1 < argc)
            token = argv[++i];
    }

    JZEventLoop loop;
    JZNetServer server;
    server.setToken(token);
    server.setTransport(JZNetTransportWebSocket);
    if (!server.listen("127.0.0.1", port))
    {
        printf("SERVER-FAIL listen 127.0.0.1:%d\n", port);
        return 2;
    }
    printf("SERVER-LISTEN ws://127.0.0.1:%d (token=%s, %ds)\n", port,
           token.empty() ? "(none)" : "(set)", seconds);
    fflush(stdout);

    int accepts = 0;
    int echoes = 0;
    connect(&server.sigAccept, &server, [&](uint64_t id) {
        accepts++;
        printf("[server] accept conn=%llu\n", (unsigned long long)id);
        fflush(stdout);
    });
    connect(&server.sigPacketReceive, &server, [&](uint64_t id, JZNetPackPtr p) {
        if (p->packetType() != NetPack_echo)
        {
            printf("[server] non-echo packet type=%d\n", p->packetType());
            return;
        }
        echoes++;
        printf("[server] echo #%d conn=%llu\n", echoes, (unsigned long long)id);
        fflush(stdout);
        server.sendPacket(id, p.get());   // 原样回声
    });
    connect(&server.sigDisconnected, &server, [&](uint64_t id) {
        printf("[server] disconnected conn=%llu\n", (unsigned long long)id);
        fflush(stdout);
    });

    JZTimer timer;
    timer.setSingleShot(true);
    connect(&timer.sigTimeout, &timer, [&]() { loop.quit(); });
    timer.start(seconds * 1000);

    loop.exec();

    printf("SERVER-%s accepts=%d echoes=%d\n", (accepts > 0 && echoes > 0) ? "OK" : "FAIL",
           accepts, echoes);
    fflush(stdout);
    return (accepts > 0 && echoes > 0) ? 0 : 1;
}
