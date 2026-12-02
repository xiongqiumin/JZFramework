// wasm(浏览器) 版入口: 与 main.cpp 的区别只有"窗口从哪来、谁来跑主循环"。
//   · Windows: 窗口尺寸由用户拖拽 => JZWindow::resize; app.exec() 自己转消息循环, 阻塞到退出;
//   · 浏览器 : "窗口"就是视口 => 用 innerWidth/innerHeight 同步逻辑尺寸(见 syncViewportSize),
//              主线程不能阻塞, exec() 立刻返回, 逻辑由宿主每帧驱动
//              (emscripten_set_main_loop -> JZWebThread::processAndPaint)。
//
// ⚠ 三个尺寸别混:
//   逻辑尺寸(JZWindow::width/height, DIP)  → 布局/坐标/游戏逻辑用它, 浏览器里 = 视口 CSS 像素;
//   物理尺寸(canvas.width/height)          → 逻辑 × devicePixelRatio, 决定清晰度;
//   CSS 显示尺寸(canvas.style.*)           → 恒等于逻辑尺寸(1:1), 不做整体缩放。
//   窗口变小 = 逻辑尺寸变小(和 Windows 拖窗口一样), 而不是把 800x600 的画面缩小显示。
//
// 构建要点(不在 CMake 里, 见 shooter 的链接脚本):
//   · 必须与库用**同一组模块宏**(-DHAS_JZWidget/-DHAS_JZCore/...), 否则
//     JZApplication/JZWidget 等类里由宏包住的成员会让两边的布局不一致,
//     new JZApplication() 会分配偏小的对象 → 构造时越界写 → 之后随机踩内存。
#include <emscripten.h>
#include <emscripten/html5.h>   // EmscriptenUiEvent / EMSCRIPTEN_EVENT_TARGET_WINDOW

#include "JZApplication.h"
#include "JZWebThread.h"
#include "main_window.h"

static JZApplication *g_app = nullptr;
static MainWindow *g_window = nullptr;

// 视口(CSS 像素) -> 窗口逻辑尺寸。与 Windows 拖窗口是同一件事。
static void syncViewportSize()
{
    if (!g_window)
        return;
    int vw = EM_ASM_INT({ return window.innerWidth || 800; });
    int vh = EM_ASM_INT({ return window.innerHeight || 600; });
    if (vw < 320) vw = 320;      // 太小布局会崩, 兜个底
    if (vh < 240) vh = 240;
    g_window->resize(vw, vh);
}

static EM_BOOL onBrowserResize(int, const EmscriptenUiEvent *, void *)
{
    syncViewportSize();
    return EM_TRUE;
}

static void frame()
{
    if (auto *web = dynamic_cast<JZWebThread *>(g_app->mainThread()))
        web->processAndPaint();   // 事件 + 定时器 + 脏区重绘(Canvas2D 后端)
}

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    g_app = new JZApplication();

    g_window = new MainWindow();
    syncViewportSize();               // 必须在 show() 之前: 原生窗口一次就按最终尺寸创建
    g_window->show();

    emscripten_set_resize_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, false, onBrowserResize);
    emscripten_set_main_loop(frame, 0, 0);
    return 0;
}
