// =============================================================================
// JZScreen —— 浏览器(WASM)实现
//
// 屏幕 = 页面**指定的一块区域**(JZBrowser.setScreenArea; 没指定时 = 整块视口):
//   · 只有一块屏 (count() == 1), 几何 = 区域的 CSS 尺寸(逻辑像素);
//   · 区域左上角就是框架"屏幕逻辑坐标"的原点 —— 与 Windows 的虚拟桌面坐标同一口径,
//     所以 JZWindow::moveScreen(x,y) 在浏览器里就是"区域内偏移";
//   · DPI = 96 * devicePixelRatio (JZBrowser 桥给);
//   · 截屏拿不到区域以外的东西 —— grabScreen/grabWindow 返回空图,
//     要截本框架的窗口请用 JZWidget::grab()(走 canvas 自己那一路)。
//
// ⚠ 业务对象都住在 worker(-sPROXY_TO_PTHREAD), 那里没有 DOM/window, JZBrowser 也只
//   存在于主线程 —— 所以几何与 DPR 一律经 MAIN_THREAD_EM_ASM 到主线程读。直接
//   val::global("window") 在 worker 上是 undefined, 会静默读成默认 800x600。
//
// 与 JZScreen.cpp(Windows)是同一组函数的两份实现: wasm 构建里不编那个文件。
// =============================================================================
#if defined(__EMSCRIPTEN__)

#include "JZScreen.h"
#include "JZDebug.h"

#include <emscripten/emscripten.h>
#include <emscripten/val.h>

using emscripten::val;

// Windows 侧这份 Info 里是 HMONITOR/RECT/UINT; 浏览器侧只需要逻辑几何 + DPR。
struct JZScreen::Info
{
    int index = 0;
    bool primary = true;
    double w = 0;      // 逻辑像素(区域 CSS 尺寸)
    double h = 0;
    double dpr = 1.0;
};

// ============================================================================
// 主线程侧: 这些函数只由 MAIN_THREAD_EM_ASM 从 worker 调, 也只有这里能碰 DOM。
// ============================================================================
extern "C" {

// 区域矩形: out = { left, top, width, height }(视口 CSS 坐标)。
// 桥没加载时退回视口(= 页面还没引入 jz_browser_bridge.js)。
EMSCRIPTEN_KEEPALIVE void jzBrowserMainScreenArea(int* out)
{
    int x = 0, y = 0, w = 800, h = 600;
    val b = val::global("JZBrowser");
    if (b.isUndefined() || b.isNull()) {
        val win = val::global("window");
        if (!win.isUndefined() && !win.isNull()) {
            w = (int)win["innerWidth"].as<double>();
            h = (int)win["innerHeight"].as<double>();
        }
    } else {
        val r = b.call<val>("screenArea");
        if (!r.isUndefined() && !r.isNull()) {
            x = (int)r["left"].as<double>();
            y = (int)r["top"].as<double>();
            w = (int)r["width"].as<double>();
            h = (int)r["height"].as<double>();
        }
    }
    out[0] = x;
    out[1] = y;
    out[2] = w > 0 ? w : 800;
    out[3] = h > 0 ? h : 600;
}

EMSCRIPTEN_KEEPALIVE double jzBrowserMainScreenDpr()
{
    val b = val::global("JZBrowser");
    if (b.isUndefined() || b.isNull())
        return 1.0;
    const double d = b.call<double>("devicePixelRatio");
    return d > 0.0 ? d : 1.0;
}

} // extern "C"

// ============================================================================
// worker 侧: 同步问主线程(窗口创建/定位时才走, 不在渲染热路径上)
// ============================================================================
static void readScreenArea(double& w, double& h)
{
    int out[4] = { 0, 0, 800, 600 };
    MAIN_THREAD_EM_ASM({ _jzBrowserMainScreenArea($0); }, out);
    w = out[2] > 0 ? (double)out[2] : 800.0;
    h = out[3] > 0 ? (double)out[3] : 600.0;
}

static double readDpr()
{
    const double d = MAIN_THREAD_EM_ASM_DOUBLE({ return _jzBrowserMainScreenDpr(); });
    return d > 0.0 ? d : 1.0;
}

JZScreen::JZScreen()
{
}

JZScreen::JZScreen(int index)
{
    if (index != 0)
        return;   // 浏览器只有一块屏

    m_info = std::make_shared<Info>();
    m_info->index = 0;
    m_info->primary = true;
    readScreenArea(m_info->w, m_info->h);
    m_info->dpr = readDpr();
}

bool JZScreen::isValid() const
{
    return m_info != nullptr;
}

int JZScreen::index() const
{
    return m_info ? m_info->index : -1;
}

std::string JZScreen::name() const
{
    return m_info ? std::string("browser") : std::string();
}

bool JZScreen::isPrimary() const
{
    return m_info && m_info->primary;
}

// 屏幕几何 = 区域的逻辑尺寸。原点恒为 (0,0): 对外只暴露区域坐标系,
// 区域自己在页面里摆哪儿是页面的事(见 jz_browser_bridge.js 的 areaRect)。
JZRect JZScreen::geometry() const
{
    if (!m_info)
        return JZRect();
    return JZRect(0, 0, (int)m_info->w, (int)m_info->h);
}

JZRect JZScreen::availableGeometry() const
{
    // 浏览器没有任务栏概念: 工作区 = 区域
    return geometry();
}

float JZScreen::logicalDotsPerInch() const
{
    return (float)(96.0 * devicePixelRatio());
}

float JZScreen::physicalDotsPerInch() const
{
    return (float)(96.0 * devicePixelRatio());
}

float JZScreen::devicePixelRatio() const
{
    return (float)(m_info ? m_info->dpr : readDpr());
}

JZImage JZScreen::grabScreen() const
{
    // 浏览器不允许截取区域以外的内容; 本框架窗口请用 JZWidget::grab()
    jzWarning() << "JZScreen::grabScreen: 浏览器环境不支持整屏截图";
    return JZImage();
}

int JZScreen::count()
{
    return 1;
}

JZScreen JZScreen::primaryScreen()
{
    return JZScreen(0);
}

JZScreen JZScreen::screenAt(const JZPoint &)
{
    return JZScreen(0);
}

JZImage JZScreen::grabWindow(void *)
{
    jzWarning() << "JZScreen::grabWindow: 浏览器环境不支持抓取原生窗口";
    return JZImage();
}

float JZScreen::logicalDpiFor(void *)
{
    return (float)(96.0 * readDpr());
}

#endif  // __EMSCRIPTEN__
