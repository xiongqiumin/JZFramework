// JZCoSemaphore.cpp
#include "JZCoSemaphore.h"
#include "JZCo.h"
#include "JZDebug.h"
#include "JZElapsedTimer.h"
#include "JZTimer.h"

JZCoSemaphore::JZCoSemaphore(int n)
    : m_count(n)
{
}

JZCoSemaphore::~JZCoSemaphore()
{
}

int JZCoSemaphore::available() const
{
    return m_count;
}

bool JZCoSemaphore::tryAcquire(int n)
{
    if (n <= 0)
        return true;

    if (m_count >= n) {
        m_count -= n;
        return true;
    }
    return false;
}

bool JZCoSemaphore::doAcquire(int n, int timeout)
{
    if (n <= 0)
        return true;

    JZElapsedTimer t;
    if (timeout >= 0)
        t.start();

    while (true)
    {
        // 统一在这里复查并扣减: release 只负责唤醒, 不预扣, 避免双重扣减
        if (m_count >= n)
        {
            m_count -= n;
            return true;
        }

        int remain = timeout;
        if (timeout >= 0)
        {
            remain = timeout - (int)t.elapsed();
            if (remain <= 0)
                return false;
        }

        JZCoCoroutine* co = g_scheduler->currentCoroutine();
        if (!co)
        {
            JZ_ASSERT_X(co, "JZCoSemaphore::acquire 必须在协程中调用");
            return false;
        }

        auto pending = std::make_shared<bool>(true);
        m_waitList.push(WaitNode(co, n, pending));

        JZTimer timer;
        timer.setSingleShot(true);
        if (timeout >= 0)
        {
            connect(&timer.sigTimeout, [co, pending] {
                if (*pending)
                {
                    *pending = false;
                    g_scheduler->resume(co);
                }
            });
            timer.start(remain);
        }
        g_scheduler->yield(co);
        timer.stop();
        removeFromWaitList(co, pending);
    }
}

void JZCoSemaphore::acquire(int n)
{
    doAcquire(n, -1);
}

bool JZCoSemaphore::tryAcquire(int n, int timeout)
{
    if (timeout < 0)
    {
        acquire(n);
        return true;
    }
    return doAcquire(n, timeout);
}

void JZCoSemaphore::release(int n)
{
    if (n <= 0)
        return;

    m_count += n;
    wakeupWaiting();
}

void JZCoSemaphore::wakeupWaiting()
{
    // 只决定唤醒谁, 不扣减 m_count; 用局部 available 维持 FIFO 唤醒上限
    int available = m_count;
    std::vector<JZCoCoroutine*> toResume;
    std::queue<WaitNode> rest;

    while (!m_waitList.empty())
    {
        WaitNode node = m_waitList.front();
        m_waitList.pop();
        if (!*node.pending)
            continue;   // 超时已经触发, 不再重复 resume

        if (available >= node.needCount)
        {
            available -= node.needCount;
            *node.pending = false;
            toResume.push_back(node.co);
        }
        else
        {
            rest.push(node);
        }
    }
    m_waitList.swap(rest);

    if (!toResume.empty())
    {
        JZTimer::singleShot(0, [toResume = std::move(toResume)] {
            for (auto co : toResume)
                g_scheduler->resume(co);
        });
    }
}

void JZCoSemaphore::removeFromWaitList(JZCoCoroutine* co, const std::shared_ptr<bool>& pending)
{
    std::queue<WaitNode> rest;
    while (!m_waitList.empty())
    {
        WaitNode node = m_waitList.front();
        m_waitList.pop();
        if (node.co != co || node.pending != pending)
            rest.push(node);
    }
    m_waitList.swap(rest);
}
