#ifndef JZ_FIXED_TIMER_H_
#define JZ_FIXED_TIMER_H_
#include "JZObject.h"
#include "JZElapsedTimer.h"
#include <atomic>
#include <cstdint>

#if defined(_WIN32)
class JZFixedTimerThread;
#endif

// JZFixedTimer: 以固定步长(墙钟间隔)触发 sigTimeout 的定时器。
//
// 与 JZTimer 的区别: JZTimer 每次定时器事件只触发一次, 若事件回路被阻塞
// 或回调耗时超过间隔, 触发频率会自然下降(慢了就慢了)。JZFixedTimer 以"墙钟"
// 为基准, 每当底层定时器唤醒时, 根据真实流逝时间计算应当补发的帧数并连续补帧,
// 从而尽可能维持固定的总触发频率(类似游戏主循环的固定步长)。两者配合: 唤醒偏晚
// 由补帧找回来, 时间不漂移。
//
// 唤醒(仅 Windows 与其它平台不同):
//   · Windows: 全进程**共享一条计时线程**(单例, 见 .cpp 的 JZFixedTimerThread —— 形态对标
//     JZNetThread): 每个 JZFixedTimer 只往它那里登记一个"下次到期时刻", 它在本线程里用
//     高精度可等待定时器 one-shot 睡到最近的那个点到点(CreateWaitableTimerEx +
//     CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, ~0.5ms, 不受系统时钟节拍影响), 到点后把补帧
//     动作**投回各自对象所属线程**执行 ⇒ 线程归宿不变(sigTimeout 仍从你创建它的那个线程
//     发出), 计时线程不碰任何定时器的状态 ⇒ 定时器这边不需要锁。
//     所以 N 个 JZFixedTimer 也只有一条线程、一个定时器句柄, 不是每个实例一条。
//     ⚠ 之所以在 Windows 上单开一条路: SetTimer/WM_TIMER 的唤醒精度依赖**系统时钟
//     节拍**(该节拍是全局的, 会被别的进程的 timeBeginPeriod 改变), 实测同一台机不同
//     时刻能差出 10ms 网格与 1ms 网格两种状态; 高精度定时器不受这个影响。
//   · 其它平台(嵌入式/Linux): 仍由框架定时器驱动(与改造前完全一致, 不引入线程),
//     唤醒精度就是平台时钟粒度 —— 这些平台上 tick 本来就是天花板, 换机制不会更准。
//
// 快跑模式 (setFastMode(true)): "全力跑" —— 每轮消息循环发一帧 sigTimeout, 立刻自排下一拍,
// 不做墙钟对齐 / 补帧 / 落后停机 (那些是固定步模式才有的概念)。interval() 仍是原步长,
// 调用方 dt 照旧按 interval/1000 算 (见 JZGameScene::onLogicTick) —— 只是墙钟上跑得快。
// 用 singleShot(0) 投递而非同一回调里死循环: 保证消息循环还能处理输入/其它事件。
//
// 补帧分批: 单次唤醒最多补 kMaxFramesPerWake(8) 帧就返回消息循环, 欠账没还清时立刻
// 再排一次 —— 于是"补一批 -> 渲染一帧 / 收输入 -> 再补一批", 时间轴仍按墙钟对齐不漂移,
// 不会像原来那样一口气连补 30 帧把窗口冻住。
//
// 防死亡螺旋: 若单次落后帧数超过 maxCatchUp, 认为系统已无法跟上, 立即 stop()
// 并通过 sigError(落后帧数) 上报, 避免无限补帧拖垮系统。(判据按**总欠账**算, 与分批无关)
class JZFRAMEWORK_API JZFixedTimer : public JZObject
{
public:
    JZFixedTimer(JZObject *parent = nullptr);
    virtual ~JZFixedTimer();

    // 以固定间隔 intervalMs(ms) 启动; maxCatchUp 为单次最多补帧数, 超过则停止并触发 sigError。
    void start(int intervalMs);
    void start(int intervalMs, int maxCatchUp);
    void stop();
    void restart();

    bool isActive() const;
    int interval() const;

    // 快跑模式: 忽略墙钟步长/补帧/落后停机, 每轮消息循环发一帧 (后台无渲染时用)。
    // interval() 不变, 调用方 dt 仍按 interval/1000 算。可在 start 前/运行中切换。
    void setFastMode(bool on) { m_fast = on; }
    bool fastMode() const { return m_fast; }

    // 单次最多补帧数(默认 5)。
    void setMaxCatchUp(int frames);
    int maxCatchUp() const;

    // 单次唤醒最多补多少帧 —— 即"补帧分批"的每批大小(默认 4)。
    //   * 一批补完就回消息循环: 渲染能画一帧、输入能被处理, 不会一口气连补 maxCatchUp 帧冻住 UI;
    //   * 欠账没还清时立刻再排一次 tick, 追平速度不受影响, 时间轴仍按墙钟对齐。
    //   * <=0 按 1 处理; 设成 >= maxCatchUp 等于不分批(退化成旧行为)。
    //   * 默认 4 的取法: 一批不该吃掉一个显示帧(16ms)。单帧 update 通常 0.2~1ms, 4 帧约 1~4ms,
    //     给同一次循环里的渲染留足时间; 重场景(2ms/帧)也只占 8ms。想更跟手给 2, 想少画中间态给 8。
    void setMaxFramesPerWake(int frames);
    int maxFramesPerWake() const { return m_maxFramesPerWake; }

    // 累计已发射的帧数(含补帧)。
    int64_t frameCount() const;

jz_signals:
    JZSigVoid sigTimeout;   // 每个固定步长触发一次(可能有连续多次补帧)
    JZSigInt  sigError;     // 落后帧数超过阈值, 停止前触发, 参数为落后帧数

protected:
#if !defined(_WIN32)
    // 非 Windows: 由框架定时器按步长唤醒(与改造前一致), 醒来后补帧。
    virtual void timerEvent(JZTimerEvent *event) override;
#endif

private:
#if defined(_WIN32)
    friend class JZFixedTimerThread;
#endif

    // 补帧。Windows 上由计时线程投回本对象所属线程后执行; 其它平台由 timerEvent 调。
    // 只读原子的 m_interval, 其余成员(m_elapsed/m_nextEmitNs/m_frameCount)只在本线程读写。
    // 一次最多补 kMaxFramesPerWake 帧, 欠账没还清就 scheduleImmediateTick() 续下一批。
    void tick();
    void scheduleImmediateTick();   // 立刻再排一次 tick (补帧分批, 中间留给渲染/输入)

#if !defined(_WIN32)
    int m_timeId;                        // 框架定时器句柄(Windows 走共享计时线程, 无实例成员)
#endif
    std::atomic<int> m_interval;         // 当前步长(ms); 0 = 未启动。计时线程也要读, 故用原子
    std::atomic<uint64_t> m_generation{0}; // 每次成功 start() +1; tick 内重启要中断当前补帧批次
    // 不可重入: sigTimeout 槽里跑嵌套事件循环时, 同一对象可能被再投一次 tick()。
    // 嵌套的那次直接丢弃 —— 墙钟基准 m_nextEmitNs 不变, 欠的帧由外层下一批自然补回。
    // 只在对象所属线程读写 (Windows 计时线程只投递, 不碰本成员), 无需原子/锁。
    bool m_emitting = false;
    int m_maxCatchUp;                    // 单次最多补帧数 (超过则报错停机)
    bool m_fast = false;                 // 快跑模式 (见 setFastMode)
    int m_maxFramesPerWake = 4;          // 补帧分批的每批大小 (见 setMaxFramesPerWake)
    int64_t m_nextEmitNs;                // 下一次应发射的墙钟偏移(纳秒, 相对启动时刻), 不因补帧漂移
    int64_t m_frameCount;                // 已发射帧数
    JZElapsedTimer m_elapsed;
};

#endif // !JZ_FIXED_TIMER_H_
