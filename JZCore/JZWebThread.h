#ifndef JZ_WEB_THREAD_H_
#define JZ_WEB_THREAD_H_
#include <atomic>
#include <vector>

#include "JZRect.h"
#include "JZThread.h"

class JZWindow;

// ==================== 浏览器 (WASM) 业务线程 ====================
//
// wasm 固定双线程(-sPROXY_TO_PTHREAD): 本类 run() 在 worker 线程**阻塞等待**
// (无事件/定时器/脏区时挂在条件变量上, 不轮询), 浏览器主线程只做 DOM 与 Canvas 回放。
// ⚠ 阻塞只在 worker 成立 —— 主线程不能阻塞, 否则 DOM 事件/回放全部饿死。
//
// 一轮 = processEvents(定时器/事件队列) + dealPaint(脏区), 与 JZWin32Thread 同构。
// 渲染: 业务线程的后端是 JZMainThreadRenderBackend(见 JZWidget/browser), render() 把
// JZLayer 交给主线程并**同步等待**它画完 —— 业务线程在渲染期间阻塞, JZLayer 不会被
// 并发改写, 不需要双缓冲/锁/drawList 序列化(同一 wasm 实例, 共享线性内存)。
class JZFRAMEWORK_API JZWebThread : public JZThread
{
public:
    JZWebThread();
    ~JZWebThread() override;

    // 事件/脏区投递后叫醒阻塞中的 waitForWork。
    void wakeUp() override;

    // 脏区 (与 JZWin32Thread::invalidate 同名同语义): 同窗口脏区合并,
    // 由本轮 dealPaint 统一绘制。
    void invalidate(JZWindow* window, const JZRect& rc);
    void dealPaint();

    // 一轮循环体: 全量处理框架事件 + 提交脏区绘制 (与 JZWin32Thread 同名)。
    void processAndPaint();

protected:
    void run() override;
    // 阻塞等到三类唤醒源之一: 事件队列非空 / 最近定时器到期 / 脏区或 wakeUp。
    // 与 JZThread::waitEvents() 同构, 但把 m_paintTask 也纳入唤醒条件。
    void waitForWork();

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
