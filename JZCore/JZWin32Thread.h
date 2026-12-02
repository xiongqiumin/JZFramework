#ifndef JZ_WIN32_THREAD_H_
#define JZ_WIN32_THREAD_H_
#include <vector>
#include <atomic>
#include "JZThread.h"
#include "JZRect.h"
#include "JZWindow.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

// Windows main thread: creates a message-only window and runs the standard
// Windows message loop in run(). All window messages of this thread (JZWindow
// input/render timers) are pumped here; framework events wake the loop via
// wakeUp() posting a custom message.
//
// ============================ 性能提示 (2026-12 实测) ============================
// 这类消息泵适合"UI 线程"：低频、对延迟不敏感、必须收窗口消息。但**不要**把高频
// 网络/事件回调挂在这条线程上 —— 它比条件变量唤醒慢一个数量级。实测数据（同进程、
// 同一套 "net 线程 poll -> 跨线程投递 -> 业务线程 -> 回投 + mg_wakeup" 结构，
// WebSocket 回环 ping-pong）：
//
//     业务线程用 JZThread(条件变量)  : ~4900~6800 TPS (0.15~0.20ms/往返)
//     业务线程用 JZWin32Thread(本类) : ~1300~1700 TPS (0.6~0.75ms/往返)
//     JZNet 实际封装(同结构)         : ~800~1055 TPS
//
// 根因**不是** PostMessage 入队慢，而是"线程真的睡着之后被唤醒"这一步：
//   · 用户态打点(postRead 投递 -> 业务线程取到) : GetMessage 路径 ~50us，cv 路径 ~7us；
//     另一段(postWrite -> net 线程发送)同样代码也从 ~29us 涨到 ~170us（调度连坐）。
//   · std::condition_variable 在 MSVC 上没有"自旋 N 次"这回事：它底层是 Win32 原生
//     CONDITION_VARIABLE（dumpbin msvcp140.dll 可见导入 SleepConditionVariableSRW /
//     WakeConditionVariable / ReleaseSRWLockExclusive，**没有 WaitOnAddress**）。
//     它快在两点：① wait(_Lck, _Pred) 的实现是 `while (!_Pred()) wait(_Lck)` ——
//     通知先到、谓词已满足时**根本不调用 wait()**，全程用户态；② 即便真睡，
//     SleepConditionVariableSRW 的唤醒路径也比消息队列便宜。
//   · 反过来 GetMessage/PeekMessage **无论消息是否已在队列，都必须进内核查询**，
//     单次固化为 ~50us。这也解释了早期"高频互投"基准为何测不出问题：那时消息总在
//     队列里、线程从不真睡，而进内核查队列的成本仍然存在，只是被隐藏了。
//
// 已逐一排除的"参数没设对"：
//   timeBeginPeriod(1)（默认 15.6ms 时钟粒度）、SetThreadPriority(TIME_CRITICAL)、
//   SetPriorityClass(HIGH)、关闭 EcoQoS(PROCESS_POWER_THROTTLING_*)、
//   SetProcessAffinityMask 绑 P-core —— 在 i5-Ultra5 125H(大小核)+平衡电源下**全部无效**。
// 手工加用户态自旋(查事件队列 + YieldProcessor，命中前不进 GetMessage)能把唤醒
// 压到 2~3us，但整体只从 ~1350 涨到 ~2170 TPS（自旋反复抢事件队列的锁，反而干扰
// net 线程），不建议作为常规方案。
//
// 结论：高频投递走 JZThread(m_cv) 这条路。
// 无窗口/纯逻辑/网络服务场景若想让主线程也吃条件变量的红利，做法是：
//   1) JZApplication 构造里把 new JZWin32Thread() 换成 new JZThread(JZObject::MainThreadInit())；
//   2) JZEventLoop::exec() 里对主线程的 (JZWin32Thread*) 强转必须同时改成 dynamic_cast，
//      否则纯 JZThread 主线程下会因访问 JZWin32Thread 成员而崩（0xC0000005）。
// 有窗口的程序不能这么做（窗口消息没人泵）。
// ==============================================================================
class JZFRAMEWORK_API JZWin32Thread : public JZThread
{
public:
    JZWin32Thread();
    ~JZWin32Thread();

    // Wake the message loop by posting a custom message (thread-safe)
    void wakeUp() override;

protected:
    void run() override;         // GetMessage message loop (one-shot timer wakeups)

private:
    struct PaintTask
    {
        JZWindow *window;
        JZRect rc;
    };

    void createMessageWindow();
    void dealPaint();

    // 一轮循环体: 全量处理框架事件 + 提交脏区绘制 (run 与模态循环共用)。
    // 轮首复位唤醒标记: 本轮清空事件队列, 之后新到事件经 wakeUp 重新投递。
    void processAndPaint();

    // run() 与 execModal() 共用的"处理 + 唤醒 + 阻塞"一轮:
    //   processAndPaint() -> 算 gap 并 SetTimer(gap) 唤醒 -> GetMessageW 阻塞等一条
    //   -> PeekMessageW 排空剩余。返回 false 表示收到 WM_QUIT 或线程停止(m_running=false)。
    bool pumpOnce();

public:
    // 合成脏区: JZWindow 收到 invalidate 事件后调这里 (窗口所在主线程),
    // 同窗口脏区合并进 paint task, 由每轮 dealPaint 统一绘制提交。
    // 不主动 wakeUp: 调用发生在 processEvents 派发中, 本轮 dealPaint 紧随其后。
    void invalidate(JZWindow* window, const JZRect& rc);

    int execLoop(JZEventLoop *loop);
    
    // 通用模态循环 (DialogBoxParam 语义): 可见期间泵 Win32 消息 + 处理框架
    // 事件 + 绘制脏区; 禁用/恢复 owner (disableOwner=false 供下拉弹层用,
    // 主窗口保持可用, 外点由弹层鼠标抓取吞掉)。hide() 即退出。
    // 与 run() 共享 processAndPaint 轮体; 可重入 (模态中再开模态独立栈帧)。
    int execModal(JZWindow* window, bool disableOwner = true);

    // Windows 的 modal move/size loop 会暂时接管消息泵, 期间由 WndProc 借这条路
    // 继续排空框架事件并提交脏区绘制 (等价于正常 pumpOnce 的轮首)。
    void pumpFramework();

private:

    static LRESULT CALLBACK msgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void* m_msgHwnd = nullptr;   // message-only window (target of wakeup messages)
    UINT m_wakeupMsg = 0;        // custom WM_APP wakeup message id
    std::atomic<bool> m_wakePending{ false };   // 已有唤醒消息在途 (防重复投递)

    std::vector<PaintTask> m_paintTask;
};

#endif // JZ_WIN32_THREAD_H_