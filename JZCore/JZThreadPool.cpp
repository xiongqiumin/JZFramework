#include "JZThreadPool.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

JZRunnable::JZRunnable()
{
}

JZRunnable::~JZRunnable()
{
}

#ifdef JZ_OS_STD_THREAD

struct JZThreadPoolJob
{
    JZRunnable *runnable = nullptr;
    std::function<void()> func;
};

class JZThreadPoolPrivate
{
public:
    explicit JZThreadPoolPrivate(int maxThreads)
    {
        if (maxThreads <= 0)
        {
            const unsigned hc = std::thread::hardware_concurrency();
            maxThreads = hc > 1 ? (int)hc : 2;
        }
        m_desiredThreads = maxThreads;
        for (int i = 0; i < maxThreads; ++i)
            spawnWorker();
    }

    ~JZThreadPoolPrivate()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_cv.notify_all();
        for (auto &t : m_workers)
            if (t.joinable())
                t.join();
    }

    void spawnWorker()
    {
        m_workers.emplace_back([this]() { runWorker(); });
        ++m_activeWorkers;
    }

    void start(JZRunnable *runnable, const std::function<void()> &func)
    {
        if (!runnable && !func)
            return;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_stop)
            {
                if (runnable && runnable->autoDelete())
                    delete runnable;
                return;
            }
            JZThreadPoolJob job;
            job.runnable = runnable;
            job.func = func;
            m_queue.push_back(std::move(job));
            ++m_active;
        }
        m_cv.notify_one();
    }

    void runWorker()
    {
        for (;;)
        {
            JZThreadPoolJob job;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this]() {
                    return m_stop || !m_queue.empty() || m_activeWorkers > m_desiredThreads;
                });
                if (m_stop)
                    return;
                // 线程数被调小且队列已空: 该工作线程退休(对象留在 m_workers 等析构 join)
                if (m_queue.empty() && m_activeWorkers > m_desiredThreads)
                {
                    --m_activeWorkers;
                    return;
                }
                job = std::move(m_queue.front());
                m_queue.pop_front();
            }

            if (job.runnable)
            {
                job.runnable->run();
                if (job.runnable->autoDelete())
                    delete job.runnable;
            }
            else if (job.func)
            {
                job.func();
            }

            {
                std::lock_guard<std::mutex> lock(m_mutex);
                --m_active;
            }
            m_doneCv.notify_all();
        }
    }

    int maxThreadCount() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_desiredThreads;
    }

    void setMaxThreadCount(int n)
    {
        if (n <= 0)
            return;
        std::lock_guard<std::mutex> lock(m_mutex);
        const int old = m_desiredThreads;
        m_desiredThreads = n;
        for (int i = old; i < n; ++i)
            spawnWorker();
        m_cv.notify_all();   // 唤醒退休线程
    }

    int activeThreadCount() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_active;
    }

    int waitingThreadCount() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return (int)m_queue.size();
    }

    bool waitForDone(int msecs)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (msecs < 0)
        {
            m_doneCv.wait(lock, [this]() { return m_active == 0; });
            return true;
        }
        return m_doneCv.wait_for(lock, std::chrono::milliseconds(msecs),
                                 [this]() { return m_active == 0; });
    }

    void clear()
    {
        std::deque<JZThreadPoolJob> dropped;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            dropped.swap(m_queue);
            m_active -= (int)dropped.size();
        }
        m_doneCv.notify_all();
        for (auto &job : dropped)
            if (job.runnable && job.runnable->autoDelete())
                delete job.runnable;
    }

    std::vector<std::thread> m_workers;    // 所有创建过的线程对象(析构时统一 join)
    std::deque<JZThreadPoolJob> m_queue;
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;          // 队列有活 / 停止 / 退休
    std::condition_variable m_doneCv;      // m_active 归零
    int m_desiredThreads = 0;
    int m_activeWorkers = 0;               // 当前存活的工作线程数
    int m_active = 0;                      // 正在执行 + 排队中的任务数
    bool m_stop = false;
};

#else  // !JZ_OS_STD_THREAD: 无 std::thread 平台退化为同步执行, 不丢任务

class JZThreadPoolPrivate
{
public:
    void start(JZRunnable *r, const std::function<void()> &f)
    {
        if (r) { r->run(); if (r->autoDelete()) delete r; }
        else if (f) f();
    }
};

#endif

JZThreadPool *JZThreadPool::globalInstance()
{
    static JZThreadPool pool;
    return &pool;
}

JZThreadPool::JZThreadPool(int maxThreadCount)
    : d(new JZThreadPoolPrivate(maxThreadCount))
{
}

JZThreadPool::~JZThreadPool()
{
    delete d;
}

void JZThreadPool::start(JZRunnable *runnable, int /*priority*/)
{
    d->start(runnable, std::function<void()>());
}

void JZThreadPool::start(const std::function<void()> &func, int /*priority*/)
{
    d->start(nullptr, func);
}

int JZThreadPool::maxThreadCount() const
{
#ifdef JZ_OS_STD_THREAD
    return d->maxThreadCount();
#else
    return 1;
#endif
}

void JZThreadPool::setMaxThreadCount(int n)
{
#ifdef JZ_OS_STD_THREAD
    d->setMaxThreadCount(n);
#else
    (void)n;
#endif
}

int JZThreadPool::activeThreadCount() const
{
#ifdef JZ_OS_STD_THREAD
    return d->activeThreadCount();
#else
    return 0;
#endif
}

int JZThreadPool::waitingThreadCount() const
{
#ifdef JZ_OS_STD_THREAD
    return d->waitingThreadCount();
#else
    return 0;
#endif
}

bool JZThreadPool::waitForDone(int msecs)
{
#ifdef JZ_OS_STD_THREAD
    return d->waitForDone(msecs);
#else
    (void)msecs;
    return true;
#endif
}

void JZThreadPool::clear()
{
#ifdef JZ_OS_STD_THREAD
    d->clear();
#endif
}
