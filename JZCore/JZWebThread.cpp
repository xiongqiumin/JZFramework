#include "JZWebThread.h"

#if defined(__EMSCRIPTEN__)

#include <chrono>
#include <thread>

#include "JZApplication.h"
#include "JZMutex.h"
#include "JZWindow.h"

JZWebThread::JZWebThread()
    : JZThread(JZObject::MainThreadInit())
{
}

JZWebThread::~JZWebThread() = default;

void JZWebThread::wakeUp()
{
    // 单线程: 没有阻塞等待的循环要唤醒。多线程: 业务线程在 2ms 轮询里自然醒来。
    // 保留标记仅用于诊断。
    m_wakePending = true;
}

void JZWebThread::invalidate(JZWindow* window, const JZRect& rc)
{
    // 同窗口脏区合并; 任务在本轮 dealPaint 中统一绘制并清空
    JZMutexLocker lock(&m_mutex);
    for (auto& t : m_paintTask) {
        if (t.window == window) {
            t.rc = t.rc.united(rc);
            return;
        }
    }
    m_paintTask.push_back({ window, rc });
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

void JZWebThread::run()
{
#if defined(__EMSCRIPTEN_PTHREADS__)
    // 多线程(-pthread + PROXY_TO_PTHREAD): 本函数跑在 worker 线程, 可以阻塞。
    // doPaint -> 后端 render -> 同步等主线程回放, 天然形成"渲染完成才出下一帧"的背压。
    while (m_running) {
        processAndPaint();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
#else
    // 单线程: 不能阻塞。逻辑由宿主每帧驱动(JS rAF -> jzBrowserFrame -> processAndPaint),
    // 于是 exec() 立刻返回 0。
    (void)0;
#endif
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
