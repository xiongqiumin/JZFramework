#ifndef JZ_ANDROID_THREAD_H_
#define JZ_ANDROID_THREAD_H_
#include <atomic>
#include <vector>

#include "JZRect.h"
#include "JZThread.h"

class JZWindow;

// ==================== Android 业务线程 ====================
//
// 与 JZWebThread 同构: 一轮 = processEvents(定时器/事件队列) + dealPaint(脏区)。
// 区别在于驱动方式:
//   · wasm (-pthread): JZWebThread 自泵(2ms 轮询) / 宿主每帧调 processAndPaint;
//   · Android         : 本类 run() **阻塞等待**(无事件/定时器/脏区时挂在条件变量上,
//                       不轮询), Java UI 线程由 Choreographer 每帧调 nativeFrame()
//                       —— 那一帧里不跑业务逻辑, 只把 UI 事件投递进来 + 把本线程
//                       产出的 JZLayer 回放上屏(同步等待)。
//
// 渲染链路与 wasm 完全对称:
//   业务线程(本类) doPaint -> JZAndroidMainThreadRenderBackend::render()
//     -> 把 JZLayer 交给 UI 线程并同步等待 -> UI 线程 JZAndroidRenderBackend
//     -> JNI 调 Java JZCanvas2D 回放到 Surface。
// 业务线程在 render() 期间阻塞, JZLayer 不会被并发改写 —— 不需要双缓冲/锁/drawList 序列化。
//
// ⚠ 尚未编译验证(本机无 NDK)。
class JZFRAMEWORK_API JZAndroidThread : public JZThread
{
public:
    JZAndroidThread();
    ~JZAndroidThread() override;

    void wakeUp() override;

    // 脏区: 同窗口合并, 由本轮 dealPaint 统一绘制。
    void invalidate(JZWindow* window, const JZRect& rc);
    void dealPaint();

    // 一轮循环体: 全量处理框架事件 + 提交脏区绘制。
    void processAndPaint();

protected:
    void run() override;
    // 阻塞等到三类唤醒源之一: 事件队列非空 / 最近定时器到期 / 脏区或 wakeUp。
    // 与 JZThread::waitEvents() 同构, 但额外把 m_paintTask 纳入唤醒条件。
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

#endif // JZ_ANDROID_THREAD_H_
