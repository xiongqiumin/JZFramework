#include <cstring>
#include <string>
#include <vector>

#include "JZDebug.h"
#include "JZApplication.h"
#include "JZTimer.h"
#include "JZEventLoop.h"

// ===================== 协程基础库 =====================
#include "JZCo.h"
#include "JZCoMutex.h"
#include "JZCoSemaphore.h"
#include "JZCoCoroutine.h"   // JZCoCondition

// ===================== 测试公用工具 =====================
#include "co_test_common.h"    // CO_TEST_ASSERT (失败即 exit(1))

using namespace std;

// ============ 协程框架基本能力: spawn / wait ============
static void testCoSpawnBasics()
{
    int done = 0;
    vector<JZCoCoroutinePtr> cos;
    for (int i = 0; i < 5; i++)
        cos.push_back(jzco_spawn([&]() { done++; }));
    jzco_waitAll(cos);
    CO_TEST_ASSERT(done == 5, "应完成 5 个协程, 实际=" + to_string(done));
    jzDebug() << "【OK】协程 spawn/wait 基本能力正确";
}

// ============ JZCoMutex: 机械 lock/unlock (无竞争) ============
static void testCoMutexMechanic()
{
    JZCoMutex m;
    for (int i = 0; i < 100; i++)
    {
        m.lock();
        m.unlock();
    }
    CO_TEST_ASSERT(m.tryLock(), "循环结束后应能 tryLock");
    m.unlock();
    jzDebug() << "【OK】JZCoMutex lock/unlock 机械调用稳定";
}

// ============ JZCoMutex: tryLock / JZCoMutexLocker (RAII) ============
static void testCoMutexTryLockAndLocker()
{
    JZCoMutex m;
    CO_TEST_ASSERT(m.tryLock(), "首次 tryLock 应成功");
    CO_TEST_ASSERT(!m.tryLock(), "已锁定时 tryLock 应失败");
    m.unlock();

    {
        JZCoMutexLocker locker(&m);
        CO_TEST_ASSERT(!m.tryLock(), "加锁后 tryLock 应失败");
    }
    CO_TEST_ASSERT(m.tryLock(), "离开作用域后自动解锁, tryLock 应成功");
    m.unlock();

    jzDebug() << "【OK】JZCoMutex::tryLock / JZCoMutexLocker 正确";
}

// ============ JZCoMutex: 阻塞 + 互斥 (等待方直到持有方释放) ============
static void testCoMutexBlocking()
{
    JZCoMutex m;
    bool bGotLock = false;

    // A 先加锁并持有一段时间(让出), 再释放
    auto coA = jzco_spawn([&]() {
        m.lock();
        jzco_sleep(30);    // 持有锁期间让出, 使 B 的 lock() 进入等待
        m.unlock();
    });

    // B 后启动, 尝试加锁: 必须阻塞直到 A 释放
    auto coB = jzco_spawn([&]() {
        m.lock();
        bGotLock = true;    // 只有 A 释放后 B 才能到达这里
        m.unlock();
    });

    jzco_waitAll({coA, coB});
    CO_TEST_ASSERT(bGotLock, "B 应当在 A 释放锁之后才获得锁 (互斥/阻塞正确)");
    jzDebug() << "【OK】JZCoMutex 阻塞+互斥正确 (B 等待 A 释放后获得锁)";
}

// ============ JZCoMutex: 多协程竞争 (持锁让出 + 多个等待者) ============
static void testCoMutexContention()
{
    JZCoMutex m;
    int inCritical = 0;
    int counter = 0;
    vector<JZCoCoroutinePtr> cos;
    for (int i = 0; i < 5; i++)
    {
        cos.push_back(jzco_spawn([&]() {
            m.lock();
            inCritical++;
            CO_TEST_ASSERT(inCritical == 1, "JZCoMutex 互斥失效: 多个协程同时进入临界区");
            counter++;
            jzco_sleep(2);   // 持锁让出, 制造多等待者竞争
            inCritical--;
            m.unlock();
        }));
    }
    jzco_waitAll(cos);
    CO_TEST_ASSERT(counter == 5, "5 个协程均应完成临界区");
    jzDebug() << "【OK】JZCoMutex 多协程竞争互斥正确";
}

// ============ JZCoSemaphore: 计数 + 阻塞/唤醒 + 超时 ============
static void testCoSemaphore()
{
    JZCoSemaphore sem(0);
    CO_TEST_ASSERT(sem.available() == 0, "初始 available 应为 0");
    CO_TEST_ASSERT(!sem.tryAcquire(1), "资源不足时 tryAcquire 应失败");

    int consumerDone = 0;
    auto consumer = jzco_spawn([&]() {
        sem.acquire(2);           // 阻塞直到累计获得 2 个资源
        consumerDone = 1;
    });
    auto producer = jzco_spawn([&]() {
        jzco_sleep(20); sem.release(1);
        jzco_sleep(20); sem.release(1);
    });
    jzco_waitAll({consumer, producer});

    CO_TEST_ASSERT(consumerDone == 1, "消费者未被唤醒 (信号量阻塞/唤醒失败)");
    CO_TEST_ASSERT(sem.available() == 0, "消费后 available 应为 0, 实际=" + to_string(sem.available()));

    // 计数语义
    JZCoSemaphore s2(0);
    s2.release(3);
    CO_TEST_ASSERT(s2.available() == 3, "release(3) 后 available 应为 3");
    CO_TEST_ASSERT(!s2.tryAcquire(5), "请求超过可用量应失败");
    CO_TEST_ASSERT(s2.tryAcquire(2), "请求未超量应成功");
    CO_TEST_ASSERT(s2.available() == 1, "消费 2 后 available 应为 1, 实际=" + to_string(s2.available()));

    // 超时获取: 始终不释放, 应超时返回 false
    JZCoSemaphore s3(0);
    auto t = jzco_spawn([&]() {
        bool ok = s3.tryAcquire(1, 50);
        CO_TEST_ASSERT(!ok, "超时应返回 false");
    });
    jzco_waitAll({t});

    jzDebug() << "【OK】JZCoSemaphore 计数/阻塞/唤醒/超时正确";
}

// ============ JZCoSemaphore: 带超时获取的令牌计数 ============
static void testCoSemaphoreTimedAcquire()
{
    // release(1) 唤醒 tryAcquire(1, ms): 只应扣减 1 次, 获取成功且计数归零
    {
        JZCoSemaphore sem(0);
        bool ok = false;
        auto consumer = jzco_spawn([&]() { ok = sem.tryAcquire(1, 1000); });
        auto producer = jzco_spawn([&]() { jzco_sleep(20); sem.release(1); });
        jzco_waitAll({consumer, producer});
        CO_TEST_ASSERT(ok, "release(1) 应使 tryAcquire(1, ms) 成功");
        CO_TEST_ASSERT(sem.available() == 0, "令牌不应被双重扣减");
    }
    // release(2) 唤醒 tryAcquire(1, ms): 消费 1 个后应剩 1 个
    {
        JZCoSemaphore sem(0);
        bool ok = false;
        auto consumer = jzco_spawn([&]() { ok = sem.tryAcquire(1, 1000); });
        auto producer = jzco_spawn([&]() { jzco_sleep(20); sem.release(2); });
        jzco_waitAll({consumer, producer});
        CO_TEST_ASSERT(ok, "release(2) 应使 tryAcquire(1, ms) 成功");
        CO_TEST_ASSERT(sem.available() == 1, "剩余令牌应为 1, 实际=" + to_string(sem.available()));
    }
    jzDebug() << "【OK】JZCoSemaphore 超时获取的令牌计数正确";
}

// ============ JZCoCondition: wait / wakeOne / wakeAll ============
// 注意: 唤醒通过 JZTimer::singleShot 从主上下文发起,
//       避免内联 resume 造成调用协程被孤立 (参考 JZCoSemaphore 的安全做法)
static void testCoCondition()
{
    // ---- wakeOne ----
    {
        JZCoCondition cond;
        int woken = 0;
        vector<JZCoCoroutinePtr> waiters;
        for (int i = 0; i < 2; i++)
            waiters.push_back(jzco_spawn([&]() { cond.wait(); woken++; }));

        jzApp->processEvents();                         // 等两个 waiter 真正进入等待
        JZTimer::singleShot(0, [&]() { cond.wakeOne(); });

        // wakeOne/wakeAll 现在**统一延迟到下一轮**再恢复(协程里和协程外一个语义):
        // 第一次泵只执行 singleShot 里的 wakeOne; 它投出的"恢复事件"是本次调用里才入队的
        // (processEvents 开头快照了本轮要处理的数量) ⇒ 要再泵一轮才轮到 → 这里泵到生效为止(带上限)。
        for (int k = 0; k < 10 && woken == 0; k++)
            jzApp->processEvents();
        CO_TEST_ASSERT(woken == 1, "wakeOne 后应唤醒 1 个, 实际=" + to_string(woken));

        cond.wakeOne();
        // 第二次 wakeOne 同样是延迟恢复; 而 woken 里已经有一个(上一个醒的), jzco_waitAny 会立刻返回
        // ⇒ 这里等**两个 waiter 都跑完**(wakeOne 会把剩下那个也唤醒), 真事件循环会把延迟恢复跑到。
        jzco_waitAll(waiters);
        CO_TEST_ASSERT(woken == 2, "再次 wakeOne 后应唤醒 2 个, 实际=" + to_string(woken));
    }

    // ---- wakeAll ----
    {
        JZCoCondition cond;
        int woken = 0;
        vector<JZCoCoroutinePtr> waiters;
        for (int i = 0; i < 3; i++)
            waiters.push_back(jzco_spawn([&]() { cond.wait(); woken++; }));

        jzApp->processEvents();
        JZTimer::singleShot(0, [&]() { cond.wakeAll(); });
        jzco_waitAll(waiters);
        CO_TEST_ASSERT(woken == 3, "wakeAll 后应唤醒 3 个, 实际=" + to_string(woken));
    }

    jzDebug() << "【OK】JZCoCondition wait/wakeOne/wakeAll 正确";
}

// ============ JZCoCondition: 超时与 wake 同时发生不应重复 resume ============
static void testCoConditionTimeoutWakeRace()
{
    for (int i = 0; i < 20; i++)
    {
        JZCoCondition cond;
        int woken = 0;
        auto waiter = jzco_spawn([&]() { cond.wait(5); woken++; });
        auto waker = jzco_spawn([&]() { jzco_sleep(5); cond.wakeAll(); });
        jzco_waitAll({waiter, waker});
        CO_TEST_ASSERT(woken == 1, "超时与 wake 竞争后 waiter 应恰好恢复一次");
    }
    jzDebug() << "【OK】JZCoCondition 超时/wake 竞争无重复 resume";
}

// ============ jzco_waitAll 超时: 取消内部等待, 不取消未完成任务 ============
static void testCoWaitAllTimeout()
{
    bool longFinished = false;
    auto longCo = jzco_spawn([&]() { jzco_sleep(80); longFinished = true; });

    bool ok = jzco_waitAll({longCo}, 10);
    CO_TEST_ASSERT(!ok, "超时应返回 false");
    CO_TEST_ASSERT(!longCo->isFinish(), "超时不应取消被等待的协程");

    // 内部 wait_all 协程应已结束并释放 co_list 引用:
    // longCo 的持有者只剩测试局部变量与调度器 m_coList (2 个)
    CO_TEST_ASSERT(longCo.use_count() <= 2,
                   "超时后内部等待协程仍持有 co_list, use_count=" + to_string(longCo.use_count()));

    jzco_waitAll({longCo});
    CO_TEST_ASSERT(longFinished, "被等待的协程应继续执行直至完成");
    jzDebug() << "【OK】jzco_waitAll 超时取消内部等待, 未完成任务继续执行";
}

// ============ 桌面平台默认栈: 应能容纳远超 1K 的栈帧 ============
#ifdef JZ_OS_NORMAL
static void testCoDefaultStack()
{
    int ok = 0;
    auto co = jzco_spawn([&]() {
        volatile char buf[8 * 1024];
        memset((void *)buf, 0x5A, sizeof(buf));
        ok = (buf[0] == 0x5A && buf[sizeof(buf) - 1] == 0x5A) ? 1 : 0;
    });
    jzco_waitAll({co});
    CO_TEST_ASSERT(ok == 1, "默认协程栈不足以容纳 8K 栈帧");
    jzDebug() << "【OK】协程默认栈容量正确";
}
#endif

// ===================== 测试入口 (供 test_co.cpp 编排调用) =====================
int test_coBasic()
{
    jzDebug() << "########## 协程基础功能测试 (spawn / mutex / semaphore / condition) ##########";

    testCoSpawnBasics();
#ifdef JZ_OS_NORMAL
    testCoDefaultStack();
#endif
    testCoMutexMechanic();
    testCoMutexTryLockAndLocker();
    testCoMutexBlocking();
    testCoMutexContention();
    testCoSemaphore();
    testCoSemaphoreTimedAcquire();
    testCoCondition();
    testCoConditionTimeoutWakeRace();
    testCoWaitAllTimeout();

    jzDebug() << "========== 协程基础库测试通过 ==========";
    return 0;
}
