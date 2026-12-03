// wasm 双线程入口: 与 main.cpp 同构 —— 业务在 worker(app.exec() 阻塞),
// 浏览器主线程只做 DOM/Canvas 回放。构建带 -sPROXY_TO_PTHREAD, main() 本身就在 worker。
//   · 窗口: 视口 -> JZWindow 逻辑尺寸; resize 回调在主线程, 投递到业务线程改尺寸;
//   · 循环: JZWebThread::run() 在 worker 上 processEvents + dealPaint(阻塞, 不轮询);
//   · 渲染: JZMainThreadRenderBackend 把 JZLayer 交给主线程回放。
//
// ⚠ 三个尺寸别混:
//   逻辑尺寸(JZWindow::width/height, DIP)  → 布局/坐标/游戏逻辑用它, 浏览器里 = 视口 CSS 像素;
//   物理尺寸(canvas.width/height)          → 逻辑 × devicePixelRatio, 决定清晰度;
//   CSS 显示尺寸(canvas.style.*)           → 恒等于逻辑尺寸(1:1), 不做整体缩放。
//
// 构建要点(见 cmake/wasm.cmake):
//   · -sPROXY_TO_PTHREAD -sPTHREAD_POOL_SIZE=4, 页面需 COOP/COEP;
//   · 模块宏与库一致(-DHAS_JZWidget/...), 否则类布局不一致会越界写。
#include <emscripten.h>

#include "JZApplication.h"
#include "main_window.h"

static JZApplication* g_app = nullptr;
static MainWindow* g_window = nullptr;

// 业务线程(worker): 同步读视口 CSS 尺寸 —— MAIN_THREAD_EM_ASM_INT 在主线程执行
// JS(那里才有 window 对象), 把 int 返回值带回 worker, 期间 worker 阻塞、主线程不碰业务对象。
static void syncViewportSize()
{
    if (!g_window)
        return;
    int vw = MAIN_THREAD_EM_ASM_INT({ return window.innerWidth || 800; });
    int vh = MAIN_THREAD_EM_ASM_INT({ return window.innerHeight || 600; });
    if (vw < 320) vw = 320;
    if (vh < 240) vh = 240;
    g_window->resize(vw, vh);   // g_window 住在业务线程(worker), 这里就在 worker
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
    syncViewportSize();          // 必须在 show() 之前: 原生窗口一次就按最终尺寸创建
    g_window->show();

    // resize 由 jz_browser_bridge.js 的 window resize 监听 -> jzBrowserResize(handle, w, h)
    // 投递到 worker(见 JZBrowserWindowBackend.cpp), 不用 html5 回调(PROXY_TO_PTHREAD 下会 deadlock)。

    int rc = app.exec();
    delete g_window;
    g_window = nullptr;
    g_app = nullptr;
    return rc;
}
