// wasm 双线程入口: 与 main.cpp 同构 —— 业务在 worker(app.exec() 阻塞),
// 浏览器主线程只做 DOM/Canvas 回放。构建带 -sPROXY_TO_PTHREAD, main() 本身就在 worker。
//   · 屏幕: 页面指定的一块区域(jz_browser_bridge.js 的 setScreenArea, 默认整块视口),
//           区域左上角 = 屏幕逻辑坐标原点; 本文件的窗口尺寸取区域尺寸, 再留出边距;
//   · 窗口: 区域 -> JZWindow 逻辑尺寸 + moveScreen 在区域内摆位;
//   · 循环: JZWebThread::run() 在 worker 上 processEvents + dealPaint(阻塞, 不轮询);
//   · 渲染: JZMainThreadRenderBackend 把 JZLayer 交给主线程回放。
//
// ⚠ 三个尺寸别混:
//   逻辑尺寸(JZWindow::width/height, DIP)  → 布局/坐标/游戏逻辑用它, 浏览器里 = 区域 CSS 像素;
//   物理尺寸(canvas.width/height)          → 逻辑 × devicePixelRatio, 决定清晰度;
//   CSS 显示尺寸(canvas.style.*)           → 恒等于逻辑尺寸(1:1), 不做整体缩放。
//
// 构建要点(见 cmake/wasm.cmake):
//   · -sPROXY_TO_PTHREAD -sPTHREAD_POOL_SIZE=4, 页面需 COOP/COEP;
//   · 模块宏与库一致(-DHAS_JZWidget/...), 否则类布局不一致会越界写。
#include <emscripten.h>

#include <algorithm>
#include <cstdio>

#include "JZApplication.h"
#include "JZFont.h"
#include "JZFontMetrics.h"
#include "JZLabel.h"
#include "JZScreen.h"
#include "main_window.h"

static JZApplication* g_app = nullptr;
static MainWindow* g_window = nullptr;

// 屏幕区域 -> 窗口逻辑尺寸。
// JZScreen(wasm 实现) 已按"页面指定区域"读几何, 且是经主线程读的(worker 上没有 DOM)。
// 默认让窗口**铺满整个区域**(尺寸 = 区域尺寸, 位置 (0,0)): 不铺满就会在右侧/下方露出空白,
// 看着像"窗口比屏幕小"。区域内偏移是后续 moveScreen 才做的事(弹层/自定位窗口),
// 主窗口铺满才是正常形态; 也正因为没调 moveScreen, 后端 create 时会把 followArea 置真,
// 区域尺寸变化时窗口自动跟着变。
static void syncScreenSize()
{
    if (!g_window)
        return;
    JZScreen screen(0);
    if (!screen.isValid())
        return;
    JZRect g = screen.geometry();
    g_window->resize(std::max(1, g.width()), std::max(1, g.height()));
}

int main(int argc, char* argv[])
{
    (void)argc;
    (void)argv;

    // main() 已在 worker: JZApplication ctor 把 JZWebThread attach 到该 worker,
    // exec() -> JZWebThread::run() 阻塞循环, 不再需要 emscripten_set_main_loop。
    JZApplication app;
    g_app = &app;

    g_window = new MainWindow();
    syncScreenSize();            // 必须在 show() 之前: 窗口一次就按最终尺寸/位置创建

    // emoji 自检(仅 wasm 样例): 浏览器不嵌 Twemoji 图集, emoji 由 Canvas2D 的 fillText
    // 直接按系统字形的彩色位图画出来 —— 这条标签用来肉眼确认"是彩色, 不是单色轮廓"。
    JZLabel* emojiProbe = new JZLabel(g_window);
    emojiProbe->setText("emoji: 😀 👍 ❤️ 🚀 🎉");
    emojiProbe->setStyleSheet("font-size: 24px; color: #fff;");
    emojiProbe->setGeometry(24, 200, 420, 40);
    emojiProbe->show();
    emojiProbe->raise();

    g_window->show();

    // 字体度量自检: 窗口创建后 JZMainThreadRenderBackend::init 已注册 Canvas TextMetrics
    // 引擎(见 browser/JZCanvas2DFontEngine.cpp)。"iiiiiiiiii" 在 16px 下真实宽度约 35px,
    // 而 estimateWidth 会按 0.55em 估成 80px —— 日志里是前者就说明引擎生效了。
    {
        const JZFont f(16);
        printf("[font] i10=%d  cjk4=%d  height=%d asc=%d desc=%d\n",
               JZFontMetrics::textWidth("iiiiiiiiii", f),
               JZFontMetrics::textWidth("中文排版", f),
               JZFontMetrics::textHeight(f),
               JZFontMetrics::ascent(f),
               JZFontMetrics::descent(f));
    }

    // 区域尺寸变化由 jz_browser_bridge.js 的 ResizeObserver 监听 -> jzBrowserResize 投递到 worker;
    // 只有"尺寸跟随区域"的窗口(followArea)会跟着变 —— 本窗口显式 moveScreen 过, 宿主自己管。

    int rc = app.exec();
    delete g_window;
    g_window = nullptr;
    g_app = nullptr;
    return rc;
}
