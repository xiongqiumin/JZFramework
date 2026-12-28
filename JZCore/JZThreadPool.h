// JZThreadPool —— Qt 风格的可运行任务线程池
//
// 对应 Qt 的 QRunnable / QThreadPool:
//   · JZRunnable: 抽象任务基类, run() 由工作线程调用; autoDelete 默认 true(run 完自动 delete)。
//   · JZThreadPool: 固定上限的工作线程池, 支持 start(JZRunnable*) 与 start(std::function<void()>)。
//   · globalInstance(): 进程级共享池, 默认线程数 = 硬件并发(至少 2)。
//
// 用法:
//   struct MyTask : JZRunnable { void run() override { ... } };
//   JZThreadPool::globalInstance()->start(new MyTask);
//   JZThreadPool::globalInstance()->start([]() { ... });   //  lambda 重载
//   JZThreadPool::globalInstance()->waitForDone();
//
// ⚠ 工作线程只执行纯 CPU / 不碰调用方共享状态的活; 需要回主线程时用
//   runOnThread(jzApp->mainThread(), ...) 或 runOnObject(...)。
// ⚠ 跨平台: 仅在 JZ_OS_STD_THREAD 平台提供真实实现; 其它平台为安全空实现。
#ifndef JZ_THREAD_POOL_H_
#define JZ_THREAD_POOL_H_

#include <functional>
#include "JZGlobal.h"

class JZFRAMEWORK_API JZRunnable
{
public:
    JZRunnable();
    virtual ~JZRunnable();
    virtual void run() = 0;

    void setAutoDelete(bool autoDelete) { m_autoDelete = autoDelete; }
    bool autoDelete() const { return m_autoDelete; }

private:
    bool m_autoDelete = true;
};

class JZThreadPoolPrivate;

class JZFRAMEWORK_API JZThreadPool
{
public:
    static JZThreadPool *globalInstance();

    explicit JZThreadPool(int maxThreadCount = -1);
    ~JZThreadPool();

    JZThreadPool(const JZThreadPool &) = delete;
    JZThreadPool &operator=(const JZThreadPool &) = delete;

    // 提交一个 runnable(默认 run 完自动 delete; 设 autoDelete=false 则调用方负责回收)。
    // priority 预留给调度, 当前按 FIFO 执行(与 Qt 同签名)。
    void start(JZRunnable *runnable, int priority = 0);
    // 提交一个可调用对象(lambda / std::function)
    void start(const std::function<void()> &func, int priority = 0);

    int maxThreadCount() const;
    void setMaxThreadCount(int maxThreadCount);
    int activeThreadCount() const;   // 正在执行 + 排队中的任务数
    int waitingThreadCount() const;  // 排队中的任务数

    // 等待所有任务结束。msecs<0 表示无限等待; 返回 false 表示超时。
    bool waitForDone(int msecs = -1);
    // 清空尚未开始的任务(按 autoDelete 删除 runnable), 不影响正在执行的任务
    void clear();

private:
    JZThreadPoolPrivate *d;
};

#endif // !JZ_THREAD_POOL_H_
