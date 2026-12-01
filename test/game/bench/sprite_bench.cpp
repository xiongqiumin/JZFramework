// sprite_bench: JZSprite/JZSpriteLayer 容量基准 (无 ECS 现状实测)。
// 测量四件事: 创建(堆分配) / 更新(forEach 遍历) / 碰撞查询(forEachOverlap) /
// 绘制(离屏 image, 与窗口同一条 draw task 管线)。
// 输出纯 ASCII (PowerShell 重定向读日志只认 ASCII)。
//
// 两种模式:
//   默认(离屏): JZPainter(JZImage) -> D2D 的 WIC 位图渲染目标 (CPU 软件光栅),
//              测"任务提交+回放"的 CPU 成本, 不代表窗口 GPU 路径。
//   --windowed: 真窗口 + HwndRenderTarget (GPU), 端到端一帧的成本 —— 真实游戏路径。
//              用法: sprite_bench.exe --windowed --n 1000 --mode 0|1|2|3|4
//              mode 4 = 自定义 shader 批 (注册函数拿到 D2D target, 直接画 1000 个椭圆)
//              --no-vsync = 窗口目标用 IMMEDIATELY, 不按 60Hz 等待 (对照用)
#include "JZGameScene.h"
#include "JZLayer.h"
#include "JZDrawTask.h"
#include "JZSpriteLayer.h"
#include "JZSprite.h"
#include "JZSpriteItems.h"
#include "JZImage.h"
#include "JZPainter.h"
#include "JZPainterEvent.h"
#include "JZColor.h"
#include "JZApplication.h"
#include "JZWindow.h"
#include "JZWidget.h"
#include "JZDisplayDevice.h"
#include "JZRenderBackend.h"
#include "JZD2DBackend.h"

#include <d2d1.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

static double nowMs()
{
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

static JZPixmap makeGlowTexture(const JZColor& core, const JZColor& halo, int size)
{
    JZImage img = JZImage::create(size, size);
    {
        JZPainter p(img);
        const int r = size / 2;
        for (int i = 3; i >= 1; --i) {
            const double t = (double)i / 3.0;
            const int rr = (int)(r * t);
            JZColor c = halo;
            c.setRgba(c.red(), c.green(), c.blue(), (uint8_t)(30 + 60 * (1.0 - t)));
            p.fillEllipse(r - rr, r - rr, rr * 2, rr * 2, c);
        }
        const int cr = size / 5;
        p.fillEllipse(r - cr, r - cr, cr * 2, cr * 2, core);
    }
    return JZPixmap::fromImage(img);
}

struct Row {
    int n = 0;
    double createMs = 0;   // 创建 N 个 (含 N 次堆分配)
    double updateMs = 0;   // 一次全量 forEach 更新
    double queryMs = 0;    // 一次 forEachOverlap (200x200 查询框)
    double drawMs = 0;     // 一帧绘制 (离屏 800x600)
    double perSpriteUs = 0;
};

// 注册到 JZD2DBackend 的自定义 shader。
// D2D1.0 没有 GPU 可编程管线, 所以这里拿到的是 D2D target + 原始输入;
// 函数自己用 D2D 接口画元素 (这里是椭圆), 与普通图元走同一套变换/裁剪。
static const JZShaderId kBenchVertexShader = 100;

struct BenchEllipse
{
    JZRect area;
    JZColor color;
};

static void benchVertexShader(ID2D1RenderTarget* rt, const char* in)
{
    if (!rt || !in)
        return;

    int count = 0;
    std::memcpy(&count, in, sizeof(int));
    const char* p = in + sizeof(int);

    ID2D1SolidColorBrush* brush = nullptr;
    if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush)) || !brush)
        return;

    for (int i = 0; i < count; ++i) {
        BenchEllipse e;
        std::memcpy(&e, p + (size_t)i * sizeof(BenchEllipse), sizeof(BenchEllipse));
        const float a = (float)e.color.alpha() / 255.0f;
        brush->SetColor(D2D1::ColorF(
            (float)e.color.red() / 255.0f,
            (float)e.color.green() / 255.0f,
            (float)e.color.blue() / 255.0f, a));

        const float cx = (float)e.area.x() + (float)e.area.width() * 0.5f;
        const float cy = (float)e.area.y() + (float)e.area.height() * 0.5f;
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy),
                                      (float)e.area.width() * 0.5f,
                                      (float)e.area.height() * 0.5f), brush);
    }
    brush->Release();
}

static void fillShaderBatch(JZByteArray& out, int n)
{
    const int count = n;
    out.resize((int)(sizeof(int) + (size_t)n * sizeof(BenchEllipse)));
    std::memcpy(out.data(), &count, sizeof(int));
    char* p = out.data() + sizeof(int);

    for (int i = 0; i < n; ++i) {
        BenchEllipse e;
        e.area = JZRect((i * 37) % 780, (i * 53) % 570, 20, 20);
        const unsigned t = (unsigned)((i * 29) & 255);
        e.color = JZColor((uint8_t)t, (uint8_t)(255 - t), (uint8_t)((t * 3) & 255), 220);
        std::memcpy(p + (size_t)i * sizeof(BenchEllipse), &e, sizeof(BenchEllipse));
    }
}

// mode: 0=全纹理玉  1=全描边椭圆玉  2=混合(各半)
// 每项测 reps 次取**最小值** (抗机器噪声: 发热/后台负载只会让数字变差, 取 min 逼近"干净"值)
static void runBatch(int n, const JZPixmap& glow, int mode, Row& out)
{
    JZSpriteLayer scene;
    out.n = n;

    double t0 = nowMs();
    for (int i = 0; i < n; i++) {
        const bool tex = (mode == 0) || (mode == 2 && i % 2 == 0);
        JZSprite& s = tex
            ? static_cast<JZSprite&>(scene.create<JZPixmapSprite>())
            : static_cast<JZSprite&>(scene.create<JZEllipseSprite>());
        s.x = (i * 37) % 800;
        s.y = (i * 53) % 600;
        if (tex) {
            static_cast<JZPixmapSprite&>(s).texture = glow;   // shared_ptr 拷贝 = 引用计数 +1
            s.width = 22;
            s.height = 22;
        } else {
            s.width = 14;
            s.height = 14;
            JZEllipseSprite& e = static_cast<JZEllipseSprite&>(s);
            e.color = JZColor(255, 90, 180);
            e.borderColor = JZColor(255, 210, 245);
            e.borderWidth = 1;
        }
    }
    out.createMs = nowMs() - t0;

    // ---- 更新: forEach 全量遍历 + 积分 ----
    {
        double best = 1e30;
        for (int r = 0; r < 5; r++) {
            t0 = nowMs();
            scene.forEach([](JZSprite& s) { s.x += 1.0; s.y += 0.5; });
            const double ms = nowMs() - t0;
            if (ms < best) best = ms;
        }
        out.updateMs = best;
    }

    // ---- 碰撞查询: 一次 forEachOverlap ----
    {
        JZBody body = JZBody::fromCenter(400, 300, 200, 200);
        double best = 1e30;
        for (int r = 0; r < 10; r++) {
            t0 = nowMs();
            long hits = 0;
            scene.forEachOverlap(body, [&](JZSprite&) { hits++; });
            (void)hits;
            const double ms = nowMs() - t0;
            if (ms < best) best = ms;
        }
        out.queryMs = best;
    }

    // ---- 绘制: 离屏 image; 测 5 帧取最小 (离屏合成是常数项, min 屏蔽掉它的抖动) ----
    {
        JZImage img = JZImage::create(800, 600);
        double best = 1e30;
        for (int f = 0; f < 5; f++) {
            t0 = nowMs();
            {
                JZPainter p(img);
                scene.draw(&p);
            }
            const double ms = nowMs() - t0;
            if (ms < best) best = ms;
        }
        out.drawMs = best;
        out.perSpriteUs = out.drawMs * 1000.0 / n;
    }
}

// ==================== 窗口模式: 真后端 + 端到端 ====================
// 只做"画"这一件事: 一个 800x600 的控件, paintEvent 把整个 scene 交出去。
// 不跑消息循环, 直接同步调 device->render() —— 测的就是"生成任务 + 回放 + 上屏"的
// 一帧成本 (窗口的 WM_PAINT 在真游戏里也是同一个入口)。
class BenchView : public JZWidget
{
public:
    explicit BenchView(JZWidget* parent) : JZWidget(parent) {}

    JZSpriteLayer* scene = nullptr;
    JZPixmap glow;       // mode 1/3 用
    int count = 0;
    int mode = 2;        // 0=空 1=裸 painter 2=完整精灵层 3=仅变换 4=shader 椭圆批
    JZByteArray batchInput;
    JZShaderId batchShader = JZShaderSolid;

protected:
    void paintEvent(JZPainterEvent* event) override
    {
        (void)event;
        JZPainter p(this);
        if (mode == 0)
            return;                       // 只测后端的 clear + Begin/End + Present
        if (mode == 1) {
            for (int i = 0; i < count; i++)
                p.drawPixmap(glow, (i * 37) % 800, (i * 53) % 600, 22, 22);
            return;
        }
        if (mode == 3) {
            for (int i = 0; i < count; i++) {
                p.save();
                p.translate((i * 37) % 800, (i * 53) % 600);
                p.restore();
            }
            return;
        }
        if (mode == 4) {
            if (!batchInput.isEmpty())
                p.drawShader(batchShader, batchInput);
            return;
        }
        if (scene)
            scene->draw(&p);
    }
};

static void fillScene(JZSpriteLayer& scene, const JZPixmap& glow, int n, int mode)
{
    for (int i = 0; i < n; i++) {
        const bool tex = (mode == 0) || (mode == 2 && i % 2 == 0);
        JZSprite& s = tex
            ? static_cast<JZSprite&>(scene.create<JZPixmapSprite>())
            : static_cast<JZSprite&>(scene.create<JZEllipseSprite>());
        s.x = (i * 37) % 800;
        s.y = (i * 53) % 600;
        if (tex) {
            static_cast<JZPixmapSprite&>(s).texture = glow;
            s.width = 22;
            s.height = 22;
        } else {
            s.width = 14;
            s.height = 14;
            JZEllipseSprite& e = static_cast<JZEllipseSprite&>(s);
            e.color = JZColor(255, 90, 180);
            e.borderColor = JZColor(255, 210, 245);
            e.borderWidth = 1;
        }
    }
}

static int runWindowed(int n, int frames, int mode, bool vsync)
{
    const JZPixmap glow = makeGlowTexture(JZColor(220, 250, 255), JZColor(60, 140, 255), 22);

    JZApplication app;
    JZWindow win(800, 600, "sprite_bench (windowed)");

    JZSpriteLayer scene;
    fillScene(scene, glow, n, mode);

    BenchView view(&win);
    view.setGeometry(0, 0, 800, 600);
    view.scene = &scene;
    view.mode = mode;        // 否则永远走默认的 2, --mode 0/1/3 不生效
    fillShaderBatch(view.batchInput, n);
    view.batchShader = kBenchVertexShader;
    view.show();
    win.show();
    app.processEvents();          // 建原生窗口 + 首帧

    JZDisplayDevice* dev = win.device();
    if (!dev) {
        std::printf("[windowed] no device\n");
        return 1;
    }
    dev->setVSyncEnabled(vsync);
    auto* d2dBackend = dynamic_cast<JZD2DBackend*>(dev->renderBackend());
    const bool d2d = d2dBackend != nullptr;
    if (d2dBackend)
        d2dBackend->addShader(kBenchVertexShader, benchVertexShader);
    else
        view.batchShader = JZShaderSolid;
    const float scale = dev->scale();

    // 预热 10 帧 (首次贴图/字体缓存建立), 再测。
    for (int i = 0; i < 10; i++)
        dev->render(&win, win.rect());

    std::vector<double> ms;
    ms.reserve((size_t)frames);
    for (int f = 0; f < frames; f++) {
        const double t0 = nowMs();
        dev->render(&win, win.rect());
        ms.push_back(nowMs() - t0);
    }

    std::sort(ms.begin(), ms.end());
    const double best = ms.front();
    const double p50 = ms[ms.size() / 2];

    std::printf("[windowed] backend=%s dpi=%.2f n=%d mode=%d frames=%d "
                "min=%.2fms p50=%.2fms  min=%.3fus/sprite  budget60fps~=%.0f sprites\n",
                d2d ? "d2d" : "gdi", scale, n, mode, frames,
                best, p50, best * 1000.0 / n, 16700.0 / (best * 1000.0 / n));
    std::fflush(stdout);

    win.close();                  // 走关窗正路 (WM_CLOSE -> notifyWindowClosed -> quit)
    return 0;
}

// ==================== 消融: 后端固定开销 / D2D 本身 / 精灵封装 ====================
// 同一窗口、同一批纹理, 分别测:
//   empty  只 clear + Begin/End + Present
//   xform  save/translate/restore (精灵 draw() 的状态机部分)
//   raw    一次 drawPixmap 任务 + 一次 D2D DrawBitmap (无精灵/无排序)
//   sprite JZSpriteLayer::draw (排序 + 每精灵保存变换 + 虚调用 + 绘制)
static int runAblate(int n, int frames, int fillMode, bool vsync)
{
    const JZPixmap glow = makeGlowTexture(JZColor(220, 250, 255), JZColor(60, 140, 255), 22);

    JZApplication app;
    JZWindow win(800, 600, "sprite_bench (ablate)");

    JZSpriteLayer scene;
    fillScene(scene, glow, n, fillMode);

    BenchView view(&win);
    view.setGeometry(0, 0, 800, 600);
    view.scene = &scene;
    view.glow = glow;
    view.count = n;
    fillShaderBatch(view.batchInput, n);
    view.batchShader = kBenchVertexShader;
    view.show();
    win.show();
    app.processEvents();

    JZDisplayDevice* dev = win.device();
    if (!dev) {
        std::printf("[ablate] no device\n");
        return 1;
    }
    dev->setVSyncEnabled(vsync);
    if (auto* d2d = dynamic_cast<JZD2DBackend*>(dev->renderBackend()))
        d2d->addShader(kBenchVertexShader, benchVertexShader);
    else
        view.batchShader = JZShaderSolid;
    const float scale = dev->scale();

    auto measure = [&](int m) {
        view.mode = m;
        for (int i = 0; i < 10; i++)
            dev->render(&win, win.rect());
        std::vector<double> ms;
        ms.reserve((size_t)frames);
        for (int f = 0; f < frames; f++) {
            const double t0 = nowMs();
            dev->render(&win, win.rect());
            ms.push_back(nowMs() - t0);
        }
        std::sort(ms.begin(), ms.end());
        return ms.front();
    };

    const double empty = measure(0);
    const double xform = measure(3);
    const double raw = measure(1);
    const double sprite = measure(2);
    const double batch = measure(4);

    const double per = 1000.0 / (n > 0 ? n : 1);
    const double rawPer = (raw - empty) * per;
    const double xformPer = (xform - empty) * per;
    const double wrapPer = (sprite - raw) * per;

    std::printf("[ablate] dpi=%.2f n=%d frames=%d fill=mode%d\n", scale, n, frames, fillMode);
    std::printf("  empty   (clear+present)        %8.2f ms\n", empty);
    std::printf("  xform   (save/translate/restore) %8.2f ms   %7.3f us/call\n", xform, xformPer);
    std::printf("  raw     (task + D2D DrawBitmap)  %8.2f ms   %7.3f us/call\n", raw, rawPer);
    std::printf("  sprite  (full wrapper)           %8.2f ms   %7.3f us/sprite\n", sprite, sprite * per);
    std::printf("  batch   (shader 1000 ellipses)   %8.2f ms   %7.3f us/ellipse\n", batch, batch * per);
    std::printf("  => per-call (raw - empty)   = %.3f us\n", rawPer);
    std::printf("  => wrapper  (sprite - raw)  = %.3f us/sprite\n", wrapPer);
    std::printf("  => fixed    (empty)         = %.3f ms/frame\n", empty);
    std::printf("60fps budget: raw %.0f sprites, sprite %.0f sprites\n",
                16700.0 / (rawPer > 0 ? rawPer : 1),
                16700.0 / ((sprite * per) > 0 ? (sprite * per) : 1));
    std::fflush(stdout);

    win.close();
    return 0;
}

int main(int argc, char** argv)
{
    {
        int n = 1000, frames = 120, mode = 2;
        bool windowed = false;
        bool ablate = false;
        bool vsync = true;
        for (int i = 1; i < argc; i++) {
            if (std::strcmp(argv[i], "--windowed") == 0)
                windowed = true;
            else if (std::strcmp(argv[i], "--ablate") == 0)
                ablate = true;
            else if (std::strcmp(argv[i], "--no-vsync") == 0)
                vsync = false;
            else if (std::strcmp(argv[i], "--n") == 0 && i + 1 < argc)
                n = std::atoi(argv[++i]);
            else if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc)
                frames = std::atoi(argv[++i]);
            else if (std::strcmp(argv[i], "--mode") == 0 && i + 1 < argc)
                mode = std::atoi(argv[++i]);
        }
        if (ablate)
            return runAblate(n > 0 ? n : 1000, frames > 0 ? frames : 120, mode, vsync);
        if (windowed)
            return runWindowed(n > 0 ? n : 1000, frames > 0 ? frames : 120, mode, vsync);
    }

    const JZPixmap glow = makeGlowTexture(JZColor(220, 250, 255), JZColor(60, 140, 255), 22);

    std::printf("sizeof(JZSprite) = %zu bytes (+ unique_ptr node ~ %zu bytes with malloc overhead)\n",
                sizeof(JZSprite), sizeof(JZSprite) + 16);

    // ---- 微探针放最前面 (干净的分配器/缓存状态; 也各测多次取 min) ----
    // 绕开 JZSprite 机制 (每精灵 save/restore => Push/Pop 任务), 直接推裸图元,
    // 分离"机制开销"与"图元开销"。
    std::printf("--- raw painter probes @10000 (no sprite machinery, min of 5) ---\n");
    {
        JZImage img = JZImage::create(800, 600);
        const int N = 10000;
        double best = 1e30;
        for (int f = 0; f < 5; f++) {
            const double t0 = nowMs();
            {
                JZPainter p(img);
                for (int i = 0; i < N; i++)
                    p.drawPixmap(glow, (i * 37) % 800, (i * 53) % 600, 22, 22);
            }
            const double ms = nowMs() - t0;
            if (ms < best) best = ms;
        }
        // 空 painter: 只构造/析构 (含 renderToImage 的固定开销)。所有 per-call 数字都要减掉它。
        best = 1e30;
        for (int f = 0; f < 5; f++) {
            const double t0 = nowMs();
            {
                JZPainter p(img);
            }
            const double ms = nowMs() - t0;
            if (ms < best) best = ms;
        }
        std::printf("empty painter:   %8.3f ms  (fixed, subtract before dividing by N)\n", best);

        best = 1e30;
        for (int f = 0; f < 5; f++) {
            const double t0 = nowMs();
            {
                JZPainter p(img);
                for (int i = 0; i < N; i++)
                    p.drawPixmap(glow, (i * 37) % 800, (i * 53) % 600, 22, 22);
            }
            const double ms = nowMs() - t0;
            if (ms < best) best = ms;
        }
        std::printf("raw drawPixmap:  %8.2f ms  (%.3f us/call)\n", best, best * 1000.0 / N);

        best = 1e30;
        for (int f = 0; f < 5; f++) {
            const double t0 = nowMs();
            {
                JZPainter p(img);
                for (int i = 0; i < N; i++)
                    p.fillRect((i * 37) % 800, (i * 53) % 600, 14, 14, JZColor(255, 90, 180));
            }
            const double ms = nowMs() - t0;
            if (ms < best) best = ms;
        }
        std::printf("raw fillRect  : %8.2f ms  (%.3f us/call)\n", best, best * 1000.0 / N);

        best = 1e30;
        for (int f = 0; f < 5; f++) {
            const double t0 = nowMs();
            {
                JZPainter p(img);
                for (int i = 0; i < N; i++) {
                    p.save();
                    p.translate((i * 37) % 800, (i * 53) % 600);
                    p.restore();
                }
            }
            const double ms = nowMs() - t0;
            if (ms < best) best = ms;
        }
        std::printf("save/restore : %8.2f ms  (%.3f us/pair)\n", best, best * 1000.0 / N);

        // 单次变换切换: 1 个 Change 任务 + 1 次 apply (只做 SetTransform, 无绘制)。
        best = 1e30;
        for (int f = 0; f < 5; f++) {
            const double t0 = nowMs();
            {
                JZPainter p(img);
                for (int i = 0; i < N; i++) {
                    JZMatrix2D m;
                    m.translate((i * 37) % 800, (i * 53) % 600);
                    p.setTransform(m);
                }
            }
            const double ms = nowMs() - t0;
            if (ms < best) best = ms;
        }
        std::printf("raw setTransform: %8.2f ms  (%.3f us/call)\n", best, best * 1000.0 / N);

        // 同一个矩阵重复设: 若成本只是"内存拷贝", 应该和不同矩阵一样快;
        // 若明显来自 D2D 的批处理刷新, 两者也会一样 —— 用来区分"矩阵值"与"调用次数"。
        best = 1e30;
        for (int f = 0; f < 5; f++) {
            const double t0 = nowMs();
            {
                JZPainter p(img);
                JZMatrix2D same;
                same.translate(10, 10);
                for (int i = 0; i < N; i++)
                    p.setTransform(same);
            }
            const double ms = nowMs() - t0;
            if (ms < best) best = ms;
        }
        std::printf("setTransform(same): %8.2f ms  (%.3f us/call)\n", best, best * 1000.0 / N);

        // 状态结构体拷贝: backend 每次 Push/Pop 都整份拷 StreamState (≈ PushTask 的字段)。
        std::uintptr_t sink = 0;
        (void)sink;
        best = 1e30;
        for (int f = 0; f < 5; f++) {
            JZDrawPushTask src;
            const double t0 = nowMs();
            for (int i = 0; i < N; i++) {
                JZDrawPushTask c = src;
                c.matrix.at(0, 2) = (double)i;
                sink += (std::uintptr_t)&c;
            }
            const double ms = nowMs() - t0;
            if (ms < best) best = ms;
        }
        std::printf("copy PushTask(336B): %8.2f ms  (%.3f us/call)\n", best, best * 1000.0 / N);

        best = 1e30;
        for (int f = 0; f < 5; f++) {
            JZFont src;
            const double t0 = nowMs();
            for (int i = 0; i < N; i++) {
                JZFont c = src;
                sink += (std::uintptr_t)c.size();
            }
            const double ms = nowMs() - t0;
            if (ms < best) best = ms;
        }
        std::printf("copy JZFont:         %8.2f ms  (%.3f us/call)\n", best, best * 1000.0 / N);

        best = 1e30;
        for (int f = 0; f < 5; f++) {
            JZBrush src;
            const double t0 = nowMs();
            for (int i = 0; i < N; i++) {
                JZBrush c = src;
                sink += (std::uintptr_t)c.style();
            }
            const double ms = nowMs() - t0;
            if (ms < best) best = ms;
        }
        std::printf("copy JZBrush:        %8.2f ms  (%.3f us/call)\n", best, best * 1000.0 / N);
        std::fflush(stdout);
    }

    // ---- 任务对象探针: make_shared 与 addTask 的纯 C++ 成本 (不 render) ----
    std::printf("--- task probes @10000 (alloc only, no render, min of 5) ---\n");
    {
        const int N = 10000;
        std::uintptr_t sink = 0;
        std::printf("sizeof: Push=%zu Change=%zu Pixmap=%zu Pop=%zu\n",
                    sizeof(JZDrawPushTask), sizeof(JZDrawChangeTask),
                    sizeof(JZPixmapTask), sizeof(JZDrawPopTask));

        auto probe = [&](const char* name, auto fn) {
            double best = 1e30;
            for (int f = 0; f < 5; ++f) {
                const double t0 = nowMs();
                for (int i = 0; i < N; ++i) {
                    auto p = fn();
                    sink += (std::uintptr_t)p.get();
                }
                const double ms = nowMs() - t0;
                if (ms < best) best = ms;
            }
            std::printf("%-24s %8.2f ms  %7.3f us/call\n", name, best, best * 1000.0 / N);
        };

        probe("make_shared<Push>", [] { return std::make_shared<JZDrawPushTask>(); });
        probe("make_shared<Change>", [] { return std::make_shared<JZDrawChangeTask>(); });
        probe("make_shared<Pixmap>", [] { return std::make_shared<JZPixmapTask>(); });
        probe("make_unique<Pixmap>", [] { return std::make_unique<JZPixmapTask>(); });

        // addTask 的纯 push 成本: 对象预先造好, 计时段只做 move + vector push_back。
        {
            JZLayer layer;
            std::vector<std::shared_ptr<JZDrawTask>> pre;
            pre.reserve((size_t)N);
            for (int i = 0; i < N; ++i)
                pre.push_back(std::make_shared<JZPixmapTask>());
            double best = 1e30;
            for (int f = 0; f < 5; ++f) {
                layer.clearTasks();
                const double t0 = nowMs();
                for (int i = 0; i < N; ++i)
                    layer.addTask(std::move(pre[(size_t)i]));
                const double ms = nowMs() - t0;
                if (ms < best) best = ms;
                for (int i = 0; i < N; ++i)     // 计时之外重新填, 供下一轮
                    pre[(size_t)i] = std::make_shared<JZPixmapTask>();
            }
            std::printf("%-24s %8.2f ms  %7.3f us/call\n", "addTask(move)", best, best * 1000.0 / N);
            layer.clearTasks();
        }
        std::printf("(sink=%llu)\n", (unsigned long long)sink);
        std::fflush(stdout);
    }

    // ---- push/pop 成本拆解: clip 栈 vs SetTransform vs Change ----
    // Painter 构造时带控件 clip, apply() 对每个 Push/Pop/Change 都会
    // PopClip -> SetIdentity -> PushClip -> SetWorld。把 clip 置空就能分离这部分。
    std::printf("--- push/pop breakdown @10000 (min of 5) ---\n");
    {
        const int N = 10000;
        JZImage img = JZImage::create(800, 600);

        auto probe = [&](const char* name, bool clearClip, bool withTranslate) {
            double best = 1e30;
            for (int f = 0; f < 5; ++f) {
                const double t0 = nowMs();
                {
                    JZPainter p(img);
                    if (clearClip)
                        p.setClip(JZRect());       // 空 clip: apply 不再 pop/push 裁剪栈
                    for (int i = 0; i < N; ++i) {
                        p.save();
                        if (withTranslate)
                            p.translate((i * 37) % 800, (i * 53) % 600);
                        p.restore();
                    }
                }
                const double ms = nowMs() - t0;
                if (ms < best) best = ms;
            }
            std::printf("%-34s %8.2f ms  %7.3f us/call\n", name, best, best * 1000.0 / N);
        };

        probe("save+translate+restore (clip on)", false, true);
        probe("save+translate+restore (clip off)", true, true);
        probe("save+restore (clip on)", false, false);
        probe("save+restore (clip off)", true, false);
        std::fflush(stdout);
    }

    std::printf("%8s %11s %11s %11s %13s %13s\n",
                "N", "create(ms)", "update(ms)", "query(ms)", "draw(ms/frame)", "draw(us/sprite)");
    std::printf("--- mixed (half texture / half bordered-ellipse), min of 5 ---\n");
    const int ns[] = { 1000, 5000, 10000, 50000, 100000 };
    Row rows[5];
    for (int i = 0; i < 5; i++) {
        runBatch(ns[i], glow, 2, rows[i]);
        std::printf("%8d %11.2f %11.3f %11.3f %13.2f %13.3f\n",
                    rows[i].n, rows[i].createMs, rows[i].updateMs,
                    rows[i].queryMs, rows[i].drawMs, rows[i].perSpriteUs);
        std::fflush(stdout);
    }

    // 边际绘制成本: 10k -> 100k 的斜率 (消掉离屏每帧合成的常数项)
    const double slope = (rows[4].drawMs - rows[2].drawMs) * 1000.0 / (rows[4].n - rows[2].n);
    std::printf("marginal draw cost = %.3f us/sprite (10k->100k slope)\n", slope);
    std::printf("16.7ms/frame (60fps) budget -> max drawable sprites ~= %.0f\n",
                16700.0 / (slope > 0 ? slope : 1));
    std::printf("100k sprites memory ~= %.1f MB (sprites) + %.1f MB (ptr vector)\n",
                rows[4].n * (sizeof(JZSprite) + 16) / 1048576.0,
                rows[4].n * sizeof(void*) / 1048576.0);

    // ---- 成本拆分 @10k: 纹理玉 vs 描边椭圆玉 ----
    std::printf("--- cost split @10000 (min of 5) ---\n");
    const char* names[] = { "texture only ", "ellipse only ", "mixed        " };
    for (int m = 0; m < 3; m++) {
        Row r;
        runBatch(10000, glow, m, r);
        std::printf("%s draw = %8.2f ms/frame  (%.3f us/sprite)\n",
                    names[m], r.drawMs, r.perSpriteUs);
        std::fflush(stdout);
    }
    return 0;
}
