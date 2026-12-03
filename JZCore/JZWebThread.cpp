#include "JZWebThread.h"

#if defined(__EMSCRIPTEN__)

#include "JZApplication.h"
#include "JZMutex.h"
#include "JZPlatform.h"
#include "JZWindow.h"

JZWebThread::JZWebThread()
    : JZThread(JZObject::MainThreadInit())
{
}

JZWebThread::~JZWebThread() = default;

void JZWebThread::wakeUp()
{
    m_wakePending = true;
    // 叫醒阻塞中的 waitForWork(业务线程在 worker 上阻塞等事件)。
    m_cv.notify_one();
}

void JZWebThread::invalidate(JZWindow* window, const JZRect& rc)
{
    // 同窗口脏区合并; 任务在本轮 dealPaint 中统一绘制并清空
    JZMutexLocker lock(&m_mutex);
    for (auto& t : m_paintTask) {
        if (t.window == window) {
            t.rc = t.rc.united(rc);
            m_cv.notify_one();
            return;
        }
    }
    m_paintTask.push_back({ window, rc });
    m_cv.notify_one();
}

void JZWebThread::dealPaint()
{
    // 先把本轮任务摘出来再画: doPaint 里可能又产生脏区(同步派发的 invalidate),
    // 那些落到**下一轮**, 不能往正在遍历的容器里塞(迭代器失效)。
    std::vector<PaintTask> tasks;
    {
        JZMutexLocker lock(&m_mutex);
        tasks.swap(m_paintTask);
    }
    for (auto& task : tasks) {
        if (task.window)
            task.window->doPaint(task.rc);   // 收集 drawList -> 后端提交(wasm: 等主线程画完)
    }
}

void JZWebThread::processAndPaint()
{
    m_wakePending = false;
    processEvents();
    dealPaint();
}

void JZWebThread::waitForWork()
{
    // 与 JZThread::waitEvents() 同构: 按最近定时器算出最多等多久, 事件/脏区/wakeUp
    // 任意一个到齐就醒。render() 里本来就会同步等主线程回放(背压), 这里空闲不再空转。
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

void JZWebThread::run()
{
    // 只按多线程(-pthread)写: 现代浏览器都支持 pthread(需 SharedArrayBuffer),
    // 不再保留"单线程 wasm"的退化分支。
    // 本函数跑在 worker 线程的栈上, 可以阻塞 —— render() 里同步等主线程回放完,
    // 天然形成"渲染完成才出下一帧"的背压; 空闲时挂条件变量, 不再 2ms 轮询。
    while (m_running) {
        processAndPaint();
        if (!m_running)
            break;
        waitForWork();
    }
}

// ==================== 默认重绘调度 (wasm 版) ====================
// 与 Windows 版同名同语义(JZWindowBackend.h 声明, Win32 实现在
// JZWidget/windows/JZWin32WindowBackend.cpp): 把脏区排给主线程, 由它的循环统一画。
void jzSchedulePaintOnMainThread(JZWindow* w, const JZRect& rc)
{
    if (!w)
        return;
    if (auto* web = dynamic_cast<JZWebThread*>(jzApp ? jzApp->mainThread() : nullptr))
        web->invalidate(w, rc);
    else
        w->doPaint(rc);   // 没有主线程(退化): 就地画一帧, 与 JZWindow::event 的兜底一致
}

#else // !__EMSCRIPTEN__

// 非 wasm 构建里本文件不参与编译(见 JZCore.cmake 的 EMSCRIPTEN 分支), 这里留空。

#endif // __EMSCRIPTEN__
