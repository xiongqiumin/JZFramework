// =============================================================================
// wasm(浏览器)侧的 JZNet 客户端 —— 连本机的原生 JZNetServer(WebSocket 后端)做回声。
//
// 它验证的是"浏览器上真的能跑通同一套 JZNet 协议":
//   · 传输只有 WebSocket(浏览器不能开裸 socket), 包协议与原生完全一致;
//   · 浏览器没有 OpenSSL ⇒ 加密走 JZCore/crypto 的 Portable 实现(原生侧与 OpenSSL 逐字节比对过);
//   · 握手/分发/WakeUp 走 JZNetObjectBrowser + JZNet/browser/jz_net_bridge.js。
//
// 参数(浏览器里由页面写 Module.arguments, 见 index.html):
//   argv[1] = ws://host:port   argv[2] = token   argv[3] = 期望回声次数(默认 3)
// 结果经 JS 钩子 jzNetWsReport(ok, msg) 上报(页面/runner 自己决定怎么记)。
// =============================================================================
#include <stdio.h>
#include <stdlib.h>
#include <string>

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif

#include "JZApplication.h"
#include "JZDebug.h"
#include "JZNetClient.h"
#include "JZNetPacket.h"
#include "JZTimer.h"

using namespace std;

static void jzReport(bool ok, const string &msg)
{
    jzDebug().noquote() << "[wasm-client]" << (ok ? "OK" : "FAIL") << msg.c_str();
#if defined(__EMSCRIPTEN__)
    // 页面/runner 定义 globalThis.jzNetWsReport(ok, msg): 浏览器里 POST 回 serve.py, 便于脚本取值。
    // ⚠ 必须 MAIN_THREAD_EM_ASM: 这段代码跑在 worker(main 被 PROXY_TO_PTHREAD 代理),
    //   而那个全局钩子只存在于页面(主线程)的上下文里。
    MAIN_THREAD_EM_ASM({
        if (typeof jzNetWsReport === 'function')
            jzNetWsReport($0, UTF8ToString($1));
    }, ok ? 1 : 0, msg.c_str());
#endif
}

int main(int argc, char *argv[])
{
    JZApplication app;

    string url = (argc > 1 && argv[1][0]) ? argv[1] : "ws://127.0.0.1:18111";
    string token = (argc > 2 && argv[2][0]) ? argv[2] : "ws-transport-test-token";
    int want = (argc > 3) ? atoi(argv[3]) : 3;
    if (want <= 0)
        want = 3;

    JZNetClient client;
    client.setToken(token);
    client.setTransport(JZNetTransportWebSocket);   // 浏览器上这是唯一可用的后端

    int echoes = 0;
    bool done = false;

    auto sendEcho = [&client]() {
        JZNetPackEcho echo;
        echo.text = "wasm hello";
        client.sendPacket(&echo);
    };

    connect(&client.sigConnected, &client, [&]() {
        jzDebug() << "[wasm-client] connected, 发第一个 echo";
        sendEcho();
    });
    connect(&client.sigPacketReceive, &client, [&](JZNetPackPtr p) {
        if (done)
            return;
        if (p->packetType() != NetPack_echo)
        {
            done = true;
            jzReport(false, " 收到非 echo 包 type=" + to_string(p->packetType()));
            jzApp->quit();
            return;
        }
        JZNetPackEcho *echo = (JZNetPackEcho *)p.get();
        if (echo->text != "wasm hello")
        {
            done = true;
            jzReport(false, " 回声内容不一致: " + echo->text);
            jzApp->quit();
            return;
        }
        echoes++;
        if (echoes >= want)
        {
            done = true;
            jzReport(true, " echo=" + to_string(echoes) + " url=" + url);
            jzApp->quit();
            return;
        }
        sendEcho();
    });
    connect(&client.sigDisconnected, &client, [&]() {
        if (done)
            return;
        done = true;
        jzReport(false, " 连接断开(还没收到 " + to_string(want) + " 次回声)");
        jzApp->quit();
    });

    // 超时: 连不上/握手不过(比如 token 不一致)时给一条明确结论, 别让页面空等
    JZTimer timeout;
    timeout.setSingleShot(true);
    connect(&timeout.sigTimeout, &timeout, [&]() {
        if (done)
            return;
        done = true;
        jzReport(false, " 超时: 15s 内没拿到回声(server 没起 / hubToken 不一致 / 端口不对)");
        jzApp->quit();
    });
    timeout.start(15000);

    jzDebug().noquote() << "[wasm-client] connect" << url.c_str() << "token="
                        << (token.empty() ? "(none)" : "(set)");
    client.connectToUrl(url);
    int rc = app.exec();
    return rc;
}
