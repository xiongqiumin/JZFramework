#include "JZAndroidThread.h"

#if defined(__ANDROID__)

#include <chrono>
#include <thread>

#include "JZApplication.h"
#include "JZMutex.h"
#include "JZWindow.h"

JZAndroidThread::JZAndroidThread()
    : JZThread(JZObject::MainThreadInit())
{
}

JZAndroidThread::~JZAndroidThread() = default;

void JZAndroidThread::wakeUp()
{
    m_wakePending = true;
}

void JZAndroidThread::invalidate(JZWindow* window, const JZRect& rc)
{
    JZMutexLocker lock(&m_mutex);
    for (auto& t : m_paintTask) {
        if (t.window == window) {
            t.rc = t.rc.united(rc);
            return;
        }
    }
    m_paintTask.push_back({ window, rc });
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

void JZAndroidThread::run()
{
    // 与 JZWebThread 一致: 业务线程自泵, 自身可阻塞 —— render() 里同步等 UI 线程
    // 回放完, 天然形成"渲染完成才出下一帧"的背压。
    while (m_running) {
        processAndPaint();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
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

#endif // __ANDROID__
