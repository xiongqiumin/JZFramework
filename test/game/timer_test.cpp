// JZFixedTimer 快跑模式自检: setFastMode(true) 承载"全力跑", dt 仍按 interval 算。
#include "JZFixedTimer.h"
#include "JZApplication.h"
#include "JZThread.h"

#include <cstdio>

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what)
{
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

class TimerProbe : public JZObject
{
public:
    int ticks = 0;
    int errors = 0;
};

// 泵事件循环 ms 毫秒, 让定时器的 postEvent 投递被处理。
void pump(int ms)
{
    JZElapsedTimer t;
    t.start();
    while (t.nsecsElapsed() < (int64_t)ms * 1000000LL) {
        if (jzApp) jzApp->processEvents();
    }
}

} // namespace

int test_game_timer()
{
    // 1) 固定步: 16ms × 200ms ≈ 12 帧 (允许一定误差, 只看没跑飞)。
    TimerProbe probe;
    JZFixedTimer fixed(&probe);
    connect(&fixed.sigTimeout, &probe, [&probe]() { ++probe.ticks; });
    connect(&fixed.sigError,   &probe, [&probe](int) { ++probe.errors; });
    fixed.start(16, 30);
    pump(200);
    fixed.stop();
    check(probe.ticks >= 5 && probe.ticks <= 30, "fixed timer runs at wall-clock pace");
    check(probe.errors == 0, "fixed timer has no fall-behind error");

    // 2) 快跑: 同样 200ms 应跑远超固定步的帧数, 且不触发落后停机。
    TimerProbe fastProbe;
    JZFixedTimer fast(&fastProbe);
    connect(&fast.sigTimeout, &fastProbe, [&fastProbe]() { ++fastProbe.ticks; });
    connect(&fast.sigError,   &fastProbe, [&fastProbe](int) { ++fastProbe.errors; });
    fast.setFastMode(true);
    fast.start(16, 30);              // interval 仍是 16 → dt 照旧 1000/60
    check(fast.interval() == 16, "fast mode keeps interval for dt");
    pump(200);
    fast.stop();
    std::printf("timer_test: fixed=%d fast=%d ticks in 200ms "
                "(fast = synchronous pump upper bound; real exec() is gated by message wait)\n",
                probe.ticks, fastProbe.ticks);
    check(fast.fastMode(), "fast mode flag is set");
    check(fastProbe.ticks > probe.ticks * 2, "fast timer runs much more than fixed step");
    check(fastProbe.errors == 0, "fast timer never reports fall-behind");

    // 3) 重入保护: 槽里跑嵌套事件循环(模拟 RL 的 waitLoop), 不应递归触发同一 timer。
    //    没有保护时这里会栈溢出或帧数暴涨; 有保护时 frameCount 与 emit 数严格一致。
    TimerProbe reProbe;
    JZFixedTimer reTimer(&reProbe);
    int reEnters = 0;
    connect(&reTimer.sigTimeout, &reProbe, [&]() {
        ++reProbe.ticks;
        if (++reEnters == 1 && jzApp)
            jzApp->processEvents();   // 嵌套事件循环: 可能重投本 timer 的 tick
    });
    reTimer.setFastMode(true);
    reTimer.start(16, 30);
    pump(120);
    reTimer.stop();
    check(reProbe.ticks > 0, "reentrant timer still emits ticks");
    check(reTimer.frameCount() == reProbe.ticks,
          "no nested tick slipped through (frameCount == emit count)");
    check(reProbe.errors == 0, "reentrant timer has no fall-behind error");

    std::printf("timer_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
