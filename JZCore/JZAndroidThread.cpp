#include "JZAndroidThread.h"

#include "JZApplication.h"
#include "JZMutex.h"
#include "JZPlatform.h"
#include "JZWindow.h"

JZAndroidThread::JZAndroidThread()
    : JZThread(JZObject::MainThreadInit())
{
}

JZAndroidThread::~JZAndroidThread() = default;

void JZAndroidThread::wakeUp()
{
    m_wakePending = true;
    // 通知阻塞中的 waitForWork: 仅置标志不够, 条件变量的 predicate 要重新求值。
    m_cv.notify_one();
}

void JZAndroidThread::invalidate(JZWindow* window, const JZRect& rc)
{
    JZMutexLocker lock(&m_mutex);
    for (auto& t : m_paintTask) {
        if (t.window == window) {
            t.rc = t.rc.united(rc);
            m_cv.notify_one();   // 已有任务也要叫醒: 这一轮已被摘走时新脏区不能丢
            return;
        }
    }
    m_paintTask.push_back({ window, rc });
    m_cv.notify_one();
}

void JZAndroidThread::dealPaint()
{
    // 先摘出任务再画: doPaint 里可能又产生脏区, 落到下一轮(避免迭代器失效)。
    std::vector<PaintTask> tasks;
    {
        JZMutexLocker lock(&m_mutex);
        tasks.swap(m_paintTask);
    }
    for (auto& task : tasks) {
        if (task.window)
            task.window->doPaint(task.rc);
    }
}

void JZAndroidThread::processAndPaint()
{
    m_wakePending = false;
    processEvents();
    dealPaint();
}

void JZAndroidThread::waitForWork()
{
    // 与 JZThread::waitEvents() 同构: 按最近定时器算出最多等多久, 事件/脏区/wakeUp
    // 任意一个到齐就醒。render() 里本来就会同步等 UI 回放(背压), 这里空闲不再空转。
    int64_t now = JZPlatform::getTickCountMs();
    int64_t wait_ms = 1000;
    {
        JZMutexLocker lock(&m_mutex);
        for (const auto& t : m_timerList) {
            int64_t gap = t.nextTrigger - now;
            if (gap < wait_ms)
                wait_ms = gap;
        }
    }
    if (wait_ms < 0)
        return;               // 已有定时器到期: 立刻回去 processTimers
    if (wait_ms == 0)
        wait_ms = 1;          // 0 间隔定时器: 留 1ms 让出, 避免事件循环忙转

    JZMutexLocker lock(&m_mutex);
    if (!m_running)
        return;
    m_cv.wait_for(lock, (int)wait_ms, [this]() -> bool {
        return !m_running || !m_eventList.empty() || !m_paintTask.empty()
               || m_wakePending.load();
    });
}

void JZAndroidThread::run()
{
    // render() 里同步等 UI 回放完, 天然形成"渲染完成才出下一帧"的背压;
    // 无活时挂在条件变量上, 不再 2ms 轮询。
    while (m_running) {
        processAndPaint();
        if (!m_running)
            break;
        waitForWork();
    }
}

// ==================== 默认重绘调度 (Android 版) ====================
// 声明在 JZWidget/JZWindowBackend.h, 与 Win32/wasm 同名同语义。
void jzSchedulePaintOnMainThread(JZWindow* w, const JZRect& rc)
{
    if (!w)
        return;
    if (auto* android = dynamic_cast<JZAndroidThread*>(jzApp ? jzApp->mainThread() : nullptr))
        android->invalidate(w, rc);
    else
        w->doPaint(rc);   // 没有业务线程(退化): 就地画一帧
}

