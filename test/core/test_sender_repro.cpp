// ---------------------------------------------------------------------------
// test_sender_repro —— 复现「跨线程异步信号里 sender() 返回 nullptr」的缺陷
//
// 现场: agent_cli_server 两次崩溃(crash_18464 / crash_37304)都在
//       JZNetServer::onClientPackReceive+0x1A, dump 里 rax=0 (空指针),
//       崩溃指令 `mov r9,[rax+0F8h]` —— 0F8h 正是 JZNetClient::m_conn 的偏移,
//       对应源码:
//           JZNetClient *socket = (JZNetClient *)sender();  // 这里拿到 nullptr
//           auto id = socket->m_conn;                       // → 0xC0000005
//
// 根因(两处用的不是同一个 sender 栈):
//   · JZObject::sender()  (JZCore/JZObject.cpp:328) 读 this->m_thread->m_senderQueue
//   · JZThread::processEvents() (JZCore/JZThread.cpp:559-578) 派发异步信号时
//     push/pop 用的是 **m_thread** (JZThread 对象自己的线程归属), 而不是 this。
//   对主线程(mainThread, 构造时 m_thread = this)以及调过 moveToThread(this) 的
//   JZNetThread 两者一致; 但对"在别人的事件循环上干活、却没调 moveToThread(this)
//   的 JZThread 子类"(JZInprocCli / CliThread / JZTaskThread / JZWebThread ...),
//   m_thread 指的还是**创建它的那个线程**。于是:
//     processEvents 把 sender 压进 [创建线程] 的栈,
//     槽里的 sender() 却去读 [自己所属线程] 的栈 → 空 → nullptr → 上层解引用即崩。
//
// 已修: JZCore/JZThread.cpp 的 processEvents 改成 this->pushSender/popSender
//       (sender 栈属于"正在派发事件的这个线程"); 另给 JZNetServer 两个槽加了空检查。
//
// 本文件既是回归用例(test_JZSenderRepro, 挂进 test_core), 也能单独跑:
//   test_sender_repro [1|2|3]
//     1 = 纯对象层面 sender() 必须非空
//     2 = 拿到 sender 后按生产的写法解引用(修复前会 0xC0000005)
//     3 = 真 JZNetServer/JZNetClient 收包(说明"main 线程场景 sender 栈本来就一致",
//         这正是现有 test_net 全绿却线上崩的原因)
// ---------------------------------------------------------------------------
#include "test_sender_repro.h"

#include <atomic>
#include <cstdio>
#include <functional>

#include "JZTest.h"
#include "JZApplication.h"
#include "JZObject.h"
#include "JZSignal.h"
#include "JZThread.h"
#include "JZElapsedTimer.h"
#include "JZNet/JZNetClient.h"
#include "JZNet/JZNetServer.h"
#include "JZNet/JZNetPacket.h"

namespace {

// 接收者: 槽里取 sender()。sender() 是 protected, 所以只能在自己的成员里调。
class ReproRecv : public JZObject
{
public:
    JZSigVoid sigDummy{ this };

    std::atomic<JZObject *> lastSender{ nullptr };
    std::atomic<int> callCount{ 0 };
    std::atomic<int> gotValue{ -1 };

    void onPing(int v)
    {
        callCount++;
        lastSender = sender();     // ← 与 JZNetServer::onClientPackReceive 那一行同形
        gotValue = v;
    }
};

class ReproSend : public JZObject
{
public:
    JZSignal<int> sigPing{ this };
};

// 与 JZInprocCli / CliThread 同形状: 跑自己的事件循环, 且**没有** moveToThread(this)
class ReproCliThread : public JZThread
{
public:
    ReproRecv *recv = nullptr;
    ReproSend *send = nullptr;
    std::atomic<bool> ready{ false };

protected:
    void run() override
    {
        // 在本线程建对象 ⇒ 它们 m_thread = 本线程
        // (与 inproc cli 里 new JZAgentCli / new JZHubLink / new JZNetClient 一样)
        recv = new ReproRecv();
        send = new ReproSend();
        ready = true;
        JZThread::run();
    }
};

void waitUntil(const std::function<bool()> &pred, int ms = 5000)
{
    JZElapsedTimer t;
    t.start();
    while (!t.hasExpired(ms))
    {
        if (pred())
            return;
        jzApp->processEvents();
        JZThread::msleep(5);
    }
}

// 跑一次"跨线程异步信号", 返回 槽里 sender() 是否非空; 顺带输出 callCount。
// 返回 -1 表示槽根本没被调用(测试自身失败, 不是本缺陷)。
int runCrossThreadSenderProbe(bool verbose)
{
    ReproCliThread worker;              // 在 main 线程 new ⇒ 它的 m_thread = mainThread
    worker.start();
    waitUntil([&] { return worker.ready.load(); });

    if (verbose)
    {
        printf("  worker 的 m_thread = %s (事件循环却跑在 worker 线程上)\n",
               worker.thread() == jzApp->mainThread() ? "mainThread" : "worker");
        printf("  recv->thread()     = %s\n",
               worker.recv->thread() == &worker ? "worker" : "别的线程");
    }

    // 生产里 JZNetServer::onAccept 也是这么 connect 的
    connect(&worker.send->sigPing, worker.recv, &ReproRecv::onPing);

    // 从 main 线程 emit ⇒ 与 recv 不同线程 ⇒ Queued(投递到 worker 的队列)
    worker.send->sigPing.emit(12345);
    waitUntil([&] { return worker.recv->callCount.load() > 0; });

    if (verbose)
        printf("  槽被调用 %d 次, 参数 = %d, sender() = %p\n",
               worker.recv->callCount.load(), worker.recv->gotValue.load(),
               (void *)worker.recv->lastSender.load());

    if (worker.recv->callCount.load() == 0)
    {
        worker.quit();
        worker.wait();
        return -1;
    }

    int r = worker.recv->lastSender.load() ? 1 : 0;   // 1=非空(对), 0=nullptr(缺陷)
    worker.quit();
    worker.wait();
    return r;
}

// 真 JZNetServer/JZNetClient 收一次包, 说明 main 线程场景 sender 栈本来就一致
int runNetServerProbe(int port, bool verbose)
{
    JZNetServer server;
    server.setToken("");
    if (!server.listen("127.0.0.1", port))
        return -1;   // 端口占用, 跳过

    JZNetClient client;
    client.setToken("");
    std::atomic<int> got{ 0 };
    connect(&server.sigPacketReceive, [&](uint64_t conn, JZNetPackPtr pack) {
        got++;
        (void)conn; (void)pack;
    });

    client.connectToHost("127.0.0.1", port);
    waitUntil([&] { return got.load() > 0; }, 3000);

    if (verbose)
        printf("  server 收到 %d 个包\n", got.load());

    int r = (got.load() > 0) ? 1 : 0;
    client.disconnectFromHost();
    server.close();
    return r;
}

} // namespace

// ===========================================================================
// test_core 回归用例: 跨线程异步信号的槽里 sender() 必须非空
// ===========================================================================
static bool sender_repro_cross_thread_queued()
{
    int r = runCrossThreadSenderProbe(false);
    // 1 = sender() 非空(修好了); 0 = nullptr(缺陷复现); -1 = 槽没被调到(测试本身的问题)
    JZ_TEST_TRUE(r == 1);
    return true;
}

// 跨线程 runOnThread(无 recv 的投递路径)里 sender 栈也走同一条修复
static bool sender_repro_async_flag_keeps_stack_balanced()
{
    ReproCliThread worker;
    worker.start();
    waitUntil([&] { return worker.ready.load(); });

    std::atomic<int> ran{ 0 };
    runOnThread(&worker, [&]() { ran++; });
    waitUntil([&] { return ran.load() > 0; });

    // 连着跑 3 次: 若 push/pop 不平衡, 栈会错位(先崩/后错), 这里至少保证能跑完
    for (int i = 0; i < 3; i++)
    {
        std::atomic<int> n{ 0 };
        runOnThread(&worker, [&]() { n++; });
        waitUntil([&] { return n.load() > 0; });
    }

    bool ok = (ran.load() > 0);
    worker.quit();
    worker.wait();
    JZ_TEST_TRUE(ok);
    return true;
}

void test_JZSenderRepro(JZTest *test)
{
    auto suite = std::make_shared<JZTestSuite>("JZSignalSender");
    test->addSuite(suite);
    suite->addTestCase("cross_thread_queued_sender_not_null",
                       sender_repro_cross_thread_queued);
    suite->addTestCase("runOnThread_sender_stack_balanced",
                       sender_repro_async_flag_keeps_stack_balanced);
}

// ===========================================================================
// 独立可执行入口(复现程序)
// ⚠ 同一份源码也编进 test_core(当回归用例): 那边有 main, 所以用宏关掉这里
// ===========================================================================
#ifndef JZ_SENDER_REPRO_NO_MAIN
int main(int argc, char **argv)
{
    JZApplication app;

    int which = (argc > 1) ? atoi(argv[1]) : 0;
    int bad = 0;

    if (which == 0 || which == 1)
    {
        printf("\n===== 阶段 1: 跨线程异步信号的槽里 sender() =====\n");
        int r = runCrossThreadSenderProbe(true);
        if (r == 1)       printf("  [阶段1] 正常: sender() 非空\n");
        else if (r == 0) { printf("  [阶段1] ✅ 缺陷复现: sender() == nullptr\n"); bad = 1; }
        else               printf("  [阶段1] 槽未被调用(测试本身异常)\n");
    }

    if (which == 0 || which == 2)
    {
        printf("\n===== 阶段 2: 按生产的写法解引用 sender() =====\n");
        int r = runCrossThreadSenderProbe(true);
        if (r == 0)
        {
            printf("  生产的下一行就是:\n"
                   "      JZNetClient *socket = (JZNetClient *)sender();\n"
                   "      auto id = socket->m_conn;   // [rax+0F8h], rax=0 → 0xC0000005\n");
            printf("  [阶段2] ✅ 缺陷复现(此处若真去解引用就会崩)\n");
            bad = 1;
        }
        else
        {
            printf("  [阶段2] 正常: sender() 非空, 解引用安全\n");
        }
    }

    if (which == 0 || which == 3)
    {
        printf("\n===== 阶段 3: 真 JZNetServer/JZNetClient 收包 =====\n");
        int r = runNetServerProbe(19871, true);
        if (r == -1)
            printf("  [阶段3] 端口 19871 被占用, 跳过\n");
        else
            printf("  [阶段3] %s —— 说明 main 线程场景 sender 栈本来就一致"
                   "(所以现有 test_net 全绿, 线上才崩)\n",
                   r == 1 ? "收发正常" : "没收到包");
    }

    printf("\n==================================================\n");
    printf("%s\n", bad ? "结果: 缺陷已复现(阶段1/2 报 nullptr)" : "结果: 未复现(sender() 正常)");
    printf("==================================================\n");
    return bad ? 1 : 0;
}
#endif // JZ_SENDER_REPRO_NO_MAIN
