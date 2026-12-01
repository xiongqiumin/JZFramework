// 窗口/绘制节奏基准 (合并到 test_widget, 不再单独建 exe)。
//
// 用法:
//   test_widget --window-bench [--n 10] [--seconds 3] [--interval 5] [--no-vsync]
//   test_widget --sleep-bench  [--sleep 100] [--iters 20] [--no-vsync]
//
// window-bench: 常驻 N 个空窗口 + JZFixedTimer(interval) 每拍 update 全部窗口,
//               统计每个窗口相邻两次 paintEvent 的间隔。
// sleep-bench : update -> sleep -> doPaint, 观察帧间隔大于刷新周期时 EndDraw
//               是否还会额外阻塞一个 vblank。

#include "JZApplication.h"
#include "JZWindow.h"
#include "JZDisplayDevice.h"
#include "JZFixedTimer.h"
#include "JZPainterEvent.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace {

double benchNowMs()
{
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

class EmptyWindow : public JZWindow
{
public:
    EmptyWindow(int w, int h, const char* title)
        : JZWindow(w, h, title)
    {
    }

protected:
    void paintEvent(JZPainterEvent*) override {}
};

class TimedWindow : public JZWindow
{
public:
    TimedWindow(int w, int h, const char* title)
        : JZWindow(w, h, title)
    {
    }

    bool measuring = false;
    double lastPaintMs = -1.0;
    int paints = 0;
    std::vector<double> intervals;

protected:
    void paintEvent(JZPainterEvent*) override
    {
        const double now = benchNowMs();
        if (measuring && lastPaintMs >= 0.0)
            intervals.push_back(now - lastPaintMs);
        lastPaintMs = now;
        ++paints;
    }
};

struct BenchStats
{
    double min = 0;
    double avg = 0;
    double p50 = 0;
    double max = 0;
    size_t count = 0;
};

BenchStats benchStats(std::vector<double> v)
{
    BenchStats s;
    if (v.empty())
        return s;
    std::sort(v.begin(), v.end());
    s.count = v.size();
    s.min = v.front();
    s.max = v.back();
    s.p50 = v[v.size() / 2];
    double sum = 0;
    for (double x : v)
        sum += x;
    s.avg = sum / (double)v.size();
    return s;
}

} // namespace

int runWindowTimerBench(int argc, char** argv)
{
    int n = 10;
    int seconds = 3;
    int intervalMs = 5;
    bool vsync = true;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--n") == 0 && i + 1 < argc)
            n = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--seconds") == 0 && i + 1 < argc)
            seconds = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--interval") == 0 && i + 1 < argc)
            intervalMs = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--no-vsync") == 0)
            vsync = false;
    }
    n = std::max(1, n);
    seconds = std::max(1, seconds);
    intervalMs = std::max(1, intervalMs);

    JZApplication app;
    std::vector<std::unique_ptr<TimedWindow>> windows;
    windows.reserve((size_t)n);

    for (int i = 0; i < n; ++i) {
        auto w = std::make_unique<TimedWindow>(360, 240, "timer window");
        w->moveScreen(20 + (i % 10) * 34, 20 + (i / 10) * 34);
        w->show();
        windows.push_back(std::move(w));
    }
    app.processEvents();

    for (auto& w : windows) {
        if (JZDisplayDevice* dev = w->device())
            dev->setVSyncEnabled(vsync);
    }

    JZFixedTimer timer;
    double measureStart = 0;
    double measureEnd = 0;
    bool started = false;

    connect(&timer.sigTimeout, &app, [&]() {
        const double now = benchNowMs();
        if (!started) {
            started = true;
            measureStart = now;
            for (auto& w : windows) {
                w->intervals.clear();
                w->paints = 0;
                w->lastPaintMs = -1.0;
                w->measuring = true;
            }
        }
        if (now - measureStart >= (double)seconds * 1000.0) {
            measureEnd = now;
            for (auto& w : windows)
                w->measuring = false;
            timer.stop();
            app.quit();
            return;
        }

        for (auto& w : windows)
            w->update();
    });
    // benchmark 里 update 本身很轻; 首次建窗/首帧可能让计时线程落后几拍,
    // 不要用默认 5 帧上限把定时器停掉。
    timer.setMaxFramesPerWake(16);
    timer.start(intervalMs, 1000);

    app.exec();

    std::vector<double> merged;
    int paints = 0;
    for (auto& w : windows) {
        paints += w->paints;
        merged.insert(merged.end(), w->intervals.begin(), w->intervals.end());
    }
    const BenchStats all = benchStats(std::move(merged));

    std::printf("[window-timer] n=%d interval=%dms duration=%.0fms vsync=%d paints=%d\n",
                n, intervalMs, measureEnd > measureStart ? measureEnd - measureStart : 0.0,
                vsync ? 1 : 0, paints);
    std::printf("  painter-gap: count=%zu min=%.2fms avg=%.2fms p50=%.2fms max=%.2fms\n",
                all.count, all.min, all.avg, all.p50, all.max);
    if (!windows.empty()) {
        std::printf("  window[0]:  paints=%d gaps=%zu", windows[0]->paints, windows[0]->intervals.size());
        if (!windows[0]->intervals.empty()) {
            const size_t m = std::min<size_t>(8, windows[0]->intervals.size());
            std::printf("  first:");
            for (size_t i = 0; i < m; ++i)
                std::printf(" %.1f", windows[0]->intervals[i]);
        }
        std::printf("\n");
    }
    std::fflush(stdout);

    for (auto& w : windows)
        w->close();
    return 0;
}

int runSleepBench(int argc, char** argv)
{
    int sleepMs = 100;
    int iters = 20;
    bool vsync = true;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--sleep") == 0 && i + 1 < argc)
            sleepMs = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--iters") == 0 && i + 1 < argc)
            iters = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--no-vsync") == 0)
            vsync = false;
    }
    sleepMs = std::max(0, sleepMs);
    iters = std::max(1, iters);

    JZApplication app;
    EmptyWindow win(360, 240, "sleep paint");
    win.moveScreen(80, 80);
    win.show();
    app.processEvents();

    if (JZDisplayDevice* dev = win.device())
        dev->setVSyncEnabled(vsync);

    for (int i = 0; i < 3; ++i) {
        win.update();
        std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
        win.doPaint(win.rect());
    }

    std::vector<double> paintMs;
    std::vector<double> starts;
    paintMs.reserve((size_t)iters);
    starts.reserve((size_t)iters);

    for (int i = 0; i < iters; ++i) {
        win.update();
        std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
        const double t0 = benchNowMs();
        win.doPaint(win.rect());
        const double t1 = benchNowMs();
        paintMs.push_back(t1 - t0);
        starts.push_back(t0);
    }

    std::vector<double> gaps;
    for (size_t i = 1; i < starts.size(); ++i)
        gaps.push_back(starts[i] - starts[i - 1]);

    const BenchStats p = benchStats(paintMs);
    const BenchStats g = benchStats(gaps);

    std::printf("[sleep-bench] sleep=%dms iters=%d vsync=%d\n", sleepMs, iters, vsync ? 1 : 0);
    std::printf("  doPaint:  min=%.2f avg=%.2f p50=%.2f max=%.2f ms\n",
                p.min, p.avg, p.p50, p.max);
    std::printf("  start-gap:min=%.2f avg=%.2f p50=%.2f max=%.2f ms\n",
                g.min, g.avg, g.p50, g.max);
    std::fflush(stdout);

    win.close();
    return 0;
}
