// =============================================================================
// JZScreen —— 浏览器(WASM)实现
//
// 浏览器里"屏幕"就是视口, 没有多显示器/任务栏/物理坐标:
//   · 只有一块屏 (count() == 1), 几何 = window.innerWidth/innerHeight (逻辑像素);
//   · DPI = 96 * devicePixelRatio (JZBrowser 桥给);
//   · 截屏拿不到浏览器窗口外的内容 —— grabScreen/grabWindow 返回空图,
//     要截本框架的窗口请用 JZWidget::grab()(走 canvas 自己那一路)。
//
// 与 JZScreen.cpp(Windows)是同一组函数的两份实现: wasm 构建里不编那个文件。
// =============================================================================
#if defined(__EMSCRIPTEN__)

#include "JZScreen.h"
#include "JZDebug.h"

#include <emscripten/val.h>

using emscripten::val;

// Windows 侧这份 Info 里是 HMONITOR/RECT/UINT; 浏览器侧只需要逻辑几何 + DPR。
struct JZScreen::Info
{
    int index = 0;
    bool primary = true;
    double w = 0;      // 逻辑像素
    double h = 0;
    double dpr = 1.0;
};

static bool hasBrowserBridge()
{
    val b = val::global("JZBrowser");
    return !b.isUndefined() && !b.isNull();
}

static double dprValue()
{
    val b = val::global("JZBrowser");
    if (b.isUndefined() || b.isNull())
        return 1.0;
    return b.call<double>("devicePixelRatio");
}

static double viewportW()
{
    val w = val::global("window");
    if (w.isUndefined() || w.isNull())
        return 800.0;
    return w["innerWidth"].as<double>();
}

static double viewportH()
{
    val w = val::global("window");
    if (w.isUndefined() || w.isNull())
        return 600.0;
    return w["innerHeight"].as<double>();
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
    m_info->w = viewportW();
    m_info->h = viewportH();
    m_info->dpr = dprValue();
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

JZRect JZScreen::geometry() const
{
    if (!m_info)
        return JZRect();
    return JZRect(0, 0, (int)m_info->w, (int)m_info->h);
}

JZRect JZScreen::availableGeometry() const
{
    // 浏览器没有任务栏概念: 工作区 = 视口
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
    return (float)(m_info ? m_info->dpr : dprValue());
}

JZImage JZScreen::grabScreen() const
{
    // 浏览器不允许截取窗口以外的内容; 本框架窗口请用 JZWidget::grab()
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
    return (float)(96.0 * dprValue());
}

#endif  // __EMSCRIPTEN__
