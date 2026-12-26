#include "JZSemaphore.h"

JZSemaphore::JZSemaphore(int n) 
    :m_count(n) 
{
}

JZSemaphore::~JZSemaphore()
{
    // Qt 的 QWaitCondition 析构时也是先唤醒所有 waiter 再销毁,
    // 否则阻塞在 acquire 的线程会在析构后继续摸已销毁的 mutex/cv。
    // 注意: 唤醒 != 条件满足 —— waiter 被放走后会重检 m_count, 不够就再睡回去,
    // 所以析构只负责"把当前挂着的 waiter 叫醒一次", 计数是否够由调用方负责
    // (与 Qt 语义一致)。没有 waiter 时这是一次空操作。
    m_cv.notify_all();
}

void JZSemaphore::acquire(int n)
{
    JZMutexLocker lock(&m_mutex);
    m_cv.wait(lock, [this, n]()->bool {
        return m_count >= n; 
    });
    m_count -= n;
}

int JZSemaphore::available() const
{
    JZMutexLocker lock(&m_mutex);
    return m_count;
}

void JZSemaphore::release(int n)
{
    {
        JZMutexLocker lock(&m_mutex);
        m_count += n;
    }
    // notify_all 而不是循环 n 次 notify_one:
    //   · 语义更准 —— "计数变多了, 让等着的人自己重检", 不必猜该唤醒几个;
    //   · 不会因 notify_one 唤醒的 waiter 重检失败(计数被别的 acquire 抢走)而白跑一趟;
    //   · n 很大时不再产生 n 次系统调用。
    // 代价是惊群: 唤醒后条件不满足的人会重新睡回去。信号量的 waiter 通常很少, 划得来。
    m_cv.notify_all();
}

bool JZSemaphore::tryAcquire(int n)
{
    JZMutexLocker lock(&m_mutex);
    if (m_count >= n)
    {
        m_count -= n;
        return true;
    }
    return false;
}

bool JZSemaphore::tryAcquire(int n, int timeout)
{
    JZMutexLocker lock(&m_mutex);
    if (timeout < 0)
    {
        // 永久等待: 与 acquire() 同语义, 别把 -1 当成 duration 传给 wait_for
        m_cv.wait(lock, [this, n]()->bool { return m_count >= n; });
        m_count -= n;
        return true;
    }
    if (m_cv.wait_for(lock, timeout, [this, n]()->bool { return m_count >= n; }))
    {
        m_count -= n;
        return true;
    }
    return false;
}