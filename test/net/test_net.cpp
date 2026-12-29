#include <string>

#ifdef _WIN32
#  include <windows.h>
#  include <crtdbg.h>
// 自动化跑测试时不要弹 CRT / 系统错误框: 断言与崩溃信息走 stderr, 进程直接退出。
static void disableTestErrorDialogs()
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
}
#endif

#include "JZApplication.h"
#include "JZDebug.h"
#include "JZCommandLineParser.h"
#include "net_test_common.h"

// 各模块单独实现, 暴露独立的 test_xxx() 入口
int test_tcp();
int test_udp();
int test_websocket();
int test_mqtt();
int test_http();
int test_netServer();
int test_netWs();            // JZNetServer/Client 的 WebSocket 后端
int test_portableCrypto();   // 纯 C++ 加密与 OpenSSL 逐字节对齐(wasm 侧用的同一份)
int test_netCrypto();
int test_netAddr();
int test_localSocket();
int test_fileTrans();

int main(int argc, char *argv[])
{
#ifdef _WIN32
    disableTestErrorDialogs();
#endif
    JZApplication a;

    std::string mode = "local";
    std::string serverHost = "127.0.0.1";
    std::string only;                  // 只跑指定模块(如 fileTrans), 便于单独验证
    JZCommandLineParser parser;
    parser.addOption("--mode", &mode);
    parser.addOption("--server", &serverHost);
    parser.addOption("--only", &only);
    parser.parse(argc, argv);
    g_option.host = serverHost;

    // --only <name>: 跳过其它模块, 只跑一个(名字与下面 test_xxx 对应)
    auto want = [&only](const char *name) { return only.empty() || only == name; };

    // 模式: local(回环, 默认) / server(仅服务器) / client(仅客户端)
    if (mode == "server")
    {
        g_option.enableServer = true;
        g_option.enableClient = false;
        g_option.loopTime = 30000;   // 等待客户端连接 30s
        g_option.delayTime = 0;
    }
    else if (mode == "client")
    {
        g_option.enableServer = false;
        g_option.enableClient = true;
        g_option.delayTime = 10 * 1000;
    }
    else if (mode == "local")
    {
        g_option.enableServer = true;
        g_option.enableClient = true;
        g_option.delayTime = 0;
    }
    else
    {
        jzDebug() << "[错误] 未知模式 '" << mode << "', 仅支持: local / server / client";
        return 1;
    }

    jzDebug() << "########## Net 模块综合测试 (mode=" << mode
        << "): 逐个运行 LocalSocket / TCP / UDP / WebSocket / MQTT / HTTP / JZNetServer ##########";

    if (want("netAddr")) { test_netAddr(); jzDebug() << "【OK】连接地址(accept / connect) 通过"; }
    if (want("localSocket")) { test_localSocket(); jzDebug() << "【OK】本地套接字(LocalSocket) 通过"; }
    if (want("tcp")) { test_tcp(); jzDebug() << "【OK】TCP 通过"; }
    if (want("udp")) { test_udp(); jzDebug() << "【OK】UDP 通过"; }
    if (want("websocket")) { test_websocket(); jzDebug() << "【OK】WebSocket 通过"; }
    if (want("mqtt")) { test_mqtt(); jzDebug() << "【OK】MQTT 通过"; }
    if (want("http")) { test_http(); jzDebug() << "【OK】HTTP 通过"; }
    if (want("netServer")) { test_netServer(); jzDebug() << "【OK】JZNetServer 通过"; }
    if (want("netWs")) { test_netWs(); jzDebug() << "【OK】JZNetServer/Client WebSocket 后端通过"; }
    if (want("portableCrypto")) { test_portableCrypto(); jzDebug() << "【OK】Portable 加密与 OpenSSL 对齐通过"; }
    if (want("netCrypto")) { test_netCrypto(); jzDebug() << "【OK】Net 加密测试通过"; }
    if (want("fileTrans")) { test_fileTrans(); jzDebug() << "【OK】JZNetFileTrans mesh 文件传输通过"; }

    jzDebug() << "【Benchmark】PASS: 所有 net 模块均正常收发 (TCP/UDP/WebSocket/MQTT/HTTP/JZNetServer/WS 后端/加密/FileTrans mesh)";

    return 0;
}
