#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "JZApplication.h"
#include "JZDebug.h"
#include "JZThread.h"
#include "JZByteArray.h"

#include "JZLocalSocketClient.h"
#include "JZLocalSocketServer.h"
#include "JZLocalSocketThread.h"
#include "JZNetworkRequest.h"

#include "net_test_common.h"

using namespace std;

// ===========================================================================
// 本地套接字(JZLocalSocketServer / JZLocalSocketClient)端到端测试
//
// Windows: 本地 TCP 回环(127.0.0.1:18300 / 18301)
// Linux  : 路径 socket(/tmp/jz_local_socket_test.sock) + 抽象 socket(jz_local_socket_test2)
//
// 验证:
//   1) listen / connectToHost / sigAccept / sigConnected
//   2) 小包往返(对端 write -> 本端 waitForReadyRead + readAll -> 原样回传)
//   3) 大包(1MB)分片: 非阻塞 send 只能发一部分, 剩余必须续发而不是丢
//   4) 多连接隔离: 每条连接只收到自己那条流上的数据
//   5) 对端关闭 -> 接收侧 sigDisconnected 且 isConnected() 复位
//   6) 连不上 -> sigError, isConnected() 为假
//   7) IO 线程空闲自退后再拉起
//
// 全部在单线程(主线程)里用阻塞式接口串起来, 不依赖事件循环。
// 注: 进度日志用 printf + fflush —— jzDebug 走 std::cout, 进程被 kill 时缓冲会丢。
// ===========================================================================
#define TLOG(...) do { printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

namespace
{

#if (JZ_OS == JZ_OS_LINUX)
// 第一组用文件系统路径 socket(名字以 '/' 开头), 第二组用抽象 socket
const char *LOCAL_NAME  = "/tmp/jz_local_socket_test.sock";
const char *LOCAL_URL   = "local:///tmp/jz_local_socket_test.sock";
const char *LOCAL_NAME2 = "jz_local_socket_test2";
const char *LOCAL_URL2  = "local://jz_local_socket_test2";
const char *EXPECT_CLIENT_NAME = "/tmp/jz_local_socket_test.sock";   // client::name() = socket 名
#else
// Windows 走本地 TCP 回环, 名字必须是 "host:port"
const char *LOCAL_NAME  = "127.0.0.1:18300";
const char *LOCAL_URL   = "tcp://127.0.0.1:18300";
const char *LOCAL_NAME2 = "127.0.0.1:18301";
const char *LOCAL_URL2  = "tcp://127.0.0.1:18301";
const char *EXPECT_CLIENT_NAME = "127.0.0.1";                        // client::name() = URL 里的 host
#endif

// 信号计数器: 挂到被测对象的信号上, 检查"该响的响、不该响的不响"
class LocalProbe : public JZObject
{
public:
    int accept = 0;
    int connected = 0;
    int disconnected = 0;
    int readyRead = 0;
    int error = 0;
    string lastError;
};

// 在调用者线程泵事件, 直到 cond 成立或超时
template <typename Cond>
bool pumpUntil(Cond cond, int ms = 3000)
{
    int waited = 0;
    for (;;)
    {
        JZApplication::instance()->processEvents();
        if (cond())
            return true;
        if (waited >= ms)
            return false;
        JZThread::msleep(10);
        waited += 10;
    }
}

void expectTrue(bool v, const string &what)
{
    if (!v)
        netReportError("LocalSocket", what);
}

JZNetworkRequest makeRequest(const string &url)
{
    return JZNetworkRequest(url);
}

bool byteArrayEquals(const JZByteArray &data, const char *expect, int len)
{
    if (data.size() != len)
        return false;
    return len == 0 || memcmp(data.constData(), expect, len) == 0;
}

} // namespace

int test_localSocket()
{
    TLOG("########## 本地套接字测试 ##########");

    // ---------------- 1) 建链 ----------------
    LocalProbe srvProbe;
    LocalProbe cliProbe;

    JZLocalSocketServer *server = new JZLocalSocketServer(&srvProbe);
    connect(&server->sigAccept, &srvProbe, [&srvProbe]() { srvProbe.accept++; });
    connect(&server->sigError, &srvProbe, [&srvProbe]() { srvProbe.error++; });

    server->listen(LOCAL_NAME);
    expectTrue(server->isListening(), string("listen 失败: ") + LOCAL_NAME);
    expectTrue(server->serverName() == LOCAL_NAME, "serverName 与 listen 名字不一致");
    TLOG("[1] listen %s OK", LOCAL_NAME);

    JZLocalSocketClient *client = new JZLocalSocketClient(&cliProbe);
    connect(&client->sigConnected, &cliProbe, [&cliProbe]() { cliProbe.connected++; });
    connect(&client->sigDisconnected, &cliProbe, [&cliProbe]() { cliProbe.disconnected++; });
    connect(&client->sigReadyRead, &cliProbe, [&cliProbe]() { cliProbe.readyRead++; });
    connect(&client->sigError, &cliProbe,
            [&cliProbe](const string &msg) { cliProbe.error++; cliProbe.lastError = msg; });

    JZNetworkRequest req = makeRequest(LOCAL_URL);
    TLOG("[1b] url=%s scheme=[%s] host=[%s] path=[%s]", LOCAL_URL,
         req.url().scheme().c_str(), req.url().host().c_str(), req.url().path().c_str());

    client->connectToHost(req);
    expectTrue(client->isConnected(),
               "connectToHost 后 isConnected() 为假 (sigError='" + cliProbe.lastError + "')");
    expectTrue(cliProbe.connected == 1, "sigConnected 未触发(次数=" + to_string(cliProbe.connected) + ")");
    expectTrue(client->waitForConnected(1000), "waitForConnected 超时");
    expectTrue(client->name() == EXPECT_CLIENT_NAME, "client::name() 与期望不符, 实际=" + client->name());
    TLOG("[2] connectToHost OK, sigConnected=%d", cliProbe.connected);

    expectTrue(pumpUntil([&srvProbe]() { return srvProbe.accept >= 1; }),
               "服务端 sigAccept 未触发");
    TLOG("[3] sigAccept=%d", srvProbe.accept);

    JZLocalSocketClient *conn = server->nextPendingConnection();
    expectTrue(conn != nullptr, "nextPendingConnection() 返回空");
    expectTrue(conn->isConnected(), "accept 出来的连接 isConnected() 为假");
    expectTrue(server->nextPendingConnection() == nullptr, "pending 队列里多于一条连接");
    TLOG("[4] nextPendingConnection OK");

    // ---------------- 2) 小包往返 ----------------
    client->write("ping\n", 5);
    expectTrue(conn->waitForReadyRead(3000), "服务端未收到 ping");
    JZByteArray got = conn->readAll();
    expectTrue(byteArrayEquals(got, "ping\n", 5), "服务端收到的数据不符");
    expectTrue(conn->readAll().size() == 0, "readAll 之后缓冲区应为空");
    TLOG("[5] server 收到 %d 字节", got.size());

    conn->write(got.constData(), got.size());   // 原样回传 "ping\n"
    expectTrue(client->waitForReadyRead(3000), "客户端未收到回包");
    JZByteArray back = client->readAll();
    expectTrue(byteArrayEquals(back, "ping\n", 5), "客户端回包内容不符");
    expectTrue(cliProbe.readyRead >= 1, "客户端 sigReadyRead 未触发");
    TLOG("[6] 往返 OK, client sigReadyRead=%d", cliProbe.readyRead);

    // ---------------- 3) 大包(1MB): 非阻塞 send 分片续发 ----------------
    const int BIG = 1024 * 1024;
    vector<char> payload(BIG);
    for (int i = 0; i < BIG; i++)
        payload[i] = (char)((i * 31 + 7) & 0xff);

    client->write(payload.data(), BIG);

    string acc;
    acc.reserve(BIG);
    {
        int waited = 0;
        while ((int)acc.size() < BIG && waited < 10000)
        {
            if (conn->waitForReadyRead(100))
            {
                JZByteArray chunk = conn->readAll();
                if (chunk.size() > 0)
                    acc.append(chunk.constData(), chunk.size());
            }
            waited += 100;
        }
    }
    TLOG("[7] 大包收到 %d / %d 字节", (int)acc.size(), BIG);
    expectTrue((int)acc.size() == BIG,
               "大包字节数不符: 期望 " + to_string(BIG) + " 实际 " + to_string(acc.size()));
    expectTrue(memcmp(acc.data(), payload.data(), BIG) == 0, "大包内容不符(续发丢数据)");

    // ---------------- 4) 多连接隔离 ----------------
    const int N = 4;
    vector<JZLocalSocketClient *> clients;
    vector<JZLocalSocketClient *> conns;
    for (int i = 0; i < N; i++)
    {
        JZLocalSocketClient *c = new JZLocalSocketClient(&cliProbe);
        c->connectToHost(makeRequest(LOCAL_URL));
        expectTrue(c->isConnected(), "第 " + to_string(i) + " 个客户端连接失败");
        clients.push_back(c);
    }
    TLOG("[8] %d 个客户端连接建立", N);

    expectTrue(pumpUntil([&]() { return srvProbe.accept >= 1 + N; }),
               "多连接时 sigAccept 次数不足(" + to_string(srvProbe.accept) + ")");
    for (int i = 0; i < N; i++)
    {
        JZLocalSocketClient *c = server->nextPendingConnection();
        expectTrue(c != nullptr, "第 " + to_string(i) + " 条 pending 连接为空");
        conns.push_back(c);
    }
    TLOG("[9] 取回 %d 条 pending 连接", (int)conns.size());

    for (int i = 0; i < N; i++)
    {
        string msg = "client-" + to_string(i) + "\n";
        clients[i]->write(msg.data(), (int)msg.size());
    }
    for (int i = 0; i < N; i++)
    {
        expectTrue(conns[i]->waitForReadyRead(3000),
                   "第 " + to_string(i) + " 条连接没收到数据");
        JZByteArray data = conns[i]->readAll();
        string expect = "client-" + to_string(i) + "\n";
        expectTrue(byteArrayEquals(data, expect.data(), (int)expect.size()),
                   "第 " + to_string(i) + " 条连接收到的数据串流错乱");
    }
    TLOG("[10] 多连接隔离 OK");

    // ---------------- 5) 对端关闭 -> sigDisconnected ----------------
    TLOG("[11] 关闭一条连接, 观察对端...");
    delete clients[0];   // 主动断开一端: 对端(conns[0])应收到断开通知
    clients.erase(clients.begin());

    expectTrue(pumpUntil([&conns]() { return !conns[0]->isConnected(); }),
               "对端关闭后 conns[0]->isConnected() 仍为真");

    // 其它连接不受影响
    for (int i = 1; i < N; i++)
        expectTrue(conns[i]->isConnected(), "关闭一条连接把其它连接也带下来了");
    TLOG("[12] 断开通知 OK");

    // 关闭后 write 不应崩溃(数据直接丢弃)
    conns[1]->write("after-peer-close\n", 17);

    // ---------------- 6) 连接失败 -> sigError ----------------
    server->close();
    expectTrue(!server->isListening(), "close 之后 isListening() 仍为真");
    TLOG("[13] server->close() OK");

    LocalProbe errProbe;
    JZLocalSocketClient *bad = new JZLocalSocketClient(&errProbe);
    int badDisconnected = 0;
    connect(&bad->sigError, &errProbe,
            [&errProbe](const string &msg) { errProbe.error++; errProbe.lastError = msg; });
    connect(&bad->sigDisconnected, &errProbe, [&badDisconnected]() { badDisconnected++; });
    bad->connectToHost(makeRequest(LOCAL_URL));
    expectTrue(!bad->isConnected(), "端口没人监听, isConnected() 竟为真");
    expectTrue(errProbe.error >= 1, "连接失败未触发 sigError");
    expectTrue(!bad->waitForConnected(200), "waitForConnected 在连接失败时不该返回真");
    TLOG("[14] 连接失败路径 OK, sigError=%d (%s)", errProbe.error, errProbe.lastError.c_str());

    // ---------------- 收尾(逐个显式删, 便于定位析构阶段的卡点) ----------------
    TLOG("[15] delete bad client");
    delete bad;
    TLOG("[16] delete accepted conns");
    for (auto *c : conns)
        delete c;
    conns.clear();
    TLOG("[17] delete 连接中的客户端");
    for (auto *c : clients)
        delete c;
    clients.clear();
    delete client;
    TLOG("[18] delete server");
    delete server;
    TLOG("[19] 析构完毕");

    // ---------------- 7) IO 线程回收后能再拉起(第二章: Linux 上是抽象 socket) ----------------
    // 没有对象可服务时 JZLocalSocketThread 会自行退出(否则常驻线程会让 ~JZApplication 的
    // "线程表必须为空" 断言失败); 这里验证再次使用能把它重新拉起来。
    JZThread::msleep(100);
    LocalProbe srv2Probe;
    int accept2 = 0;
    JZLocalSocketServer *server2 = new JZLocalSocketServer(&srv2Probe);
    connect(&server2->sigAccept, &srv2Probe, [&accept2]() { accept2++; });
    server2->listen(LOCAL_NAME2);
    expectTrue(server2->isListening(), "第二轮 listen 失败");
    JZLocalSocketClient *client2 = new JZLocalSocketClient(&srv2Probe);
    client2->connectToHost(makeRequest(LOCAL_URL2));
    expectTrue(client2->isConnected(), "第二轮连接失败(IO 线程没被重新拉起)");
    expectTrue(pumpUntil([&accept2]() { return accept2 >= 1; }), "第二轮 sigAccept 未触发");
    JZLocalSocketClient *conn2 = server2->nextPendingConnection();
    expectTrue(conn2 != nullptr, "第二轮 nextPendingConnection 为空");
    client2->write("again\n", 6);
    expectTrue(conn2->waitForReadyRead(3000), "第二轮收不到数据");
    JZByteArray got2 = conn2->readAll();
    expectTrue(byteArrayEquals(got2, "again\n", 6), "第二轮数据不符");
    TLOG("[20] IO 线程回收后重新拉起 OK");
    delete conn2;
    delete client2;
    delete server2;
    JZThread::msleep(50);

    TLOG("本地套接字: 建链 / 小包往返 / 1MB 分片 / 多连接隔离 / 断开 / 连接失败 / 线程复用 全部通过");
    return 0;
}
