#ifndef JZ_WEB_THREAD_H_
#define JZ_WEB_THREAD_H_
#include <atomic>
#include <vector>

#include "JZRect.h"
#include "JZThread.h"

class JZWindow;

// ==================== 浏览器 (WASM) 主线程 ====================
//
// 与 JZWin32Thread 同构: 一轮 = processEvents(定时器/事件队列) + dealPaint(脏区)。
// 区别只在"谁泵":
//
//   单线程 wasm (无 -pthread)  : 宿主每帧调 jzBrowserFrame() -> processAndPaint();
//   多线程 wasm (-pthread +
//   PROXY_TO_PTHREAD)          : 本类 run() 在 worker 线程自泵(2ms 轮询),
//                                主线程只做 DOM 与回放。
//
// 渲染在两种模式下都是"业务线程发指令、主线程执行": 多线程时业务线程的后端是
// JZMainThreadRenderBackend(见 JZWidget/browser), render() 里把 JZLayer 指针交给
// 主线程并**同步等待**它画完 —— 于是业务线程在渲染期间阻塞, JZLayer 不会被并发改写,
// 不需要双缓冲/锁, 也不需要对 drawList 做任何序列化(同一 wasm 实例, 共享线性内存)。
class JZFRAMEWORK_API JZWebThread : public JZThread
{
public:
    JZWebThread();
    ~JZWebThread() override;

    // 单线程环境: 没有"睡着的循环"要唤醒 —— 宿主下一帧自然会排空事件队列。
    void wakeUp() override;

    // 脏区 (与 JZWin32Thread::invalidate 同名同语义): 同窗口脏区合并,
    // 由本轮 dealPaint 统一绘制。
    void invalidate(JZWindow* window, const JZRect& rc);
    void dealPaint();

    // 一轮循环体: 全量处理框架事件 + 提交脏区绘制 (与 JZWin32Thread 同名)。
    void processAndPaint();

protected:
    void run() override;

private:
    struct PaintTask
    {
        JZWindow* window;
        JZRect rc;
    };

    std::vector<PaintTask> m_paintTask;
    std::atomic<bool> m_wakePending{ false };
};

#endif // JZ_WEB_THREAD_H_
