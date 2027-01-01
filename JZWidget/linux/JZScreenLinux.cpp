// =============================================================================
// JZScreen —— Linux / headless 实现
//
// 与 browser/JZScreenBrowser.cpp、android/JZScreenAndroid.cpp 同构: 同一组
// JZScreen 函数的 Linux 版, Linux 构建不编 JZScreen.cpp(Windows)那个文件。
//
// 屏幕 = **虚拟屏**: headless 环境没有 X11/Wayland 可问, 几何与 DPI 取
// 环境变量 (可配置尺寸/DPI, 见下), 缺省 1280x800 @ 96dpi:
//   · JZ_SCREEN_WIDTH / JZ_SCREEN_HEIGHT —— 逻辑像素尺寸;
//   · JZ_SCREEN_DPI —— 逻辑 DPI (devicePixelRatio = DPI / 96);
//   · JZ_SCREEN_NAME —— 屏名 (默认 "linux")。
// 只有一块屏 (count() == 1), 原点恒为 (0,0), 与浏览器/虚拟桌面同口径。
//
// 截屏: 没有合成器可截 —— grabScreen/grabWindow 返回空图, 要截本框架的窗口
// 用 JZWidget::grab() (走窗口后端自己的帧缓冲)。
// =============================================================================
#include "JZScreen.h"

#include "JZPlatform.h"
#include "JZDebug.h"

#include <cstdlib>

namespace {

int envInt(const char* name, int defVal)
{
    const std::string s = JZPlatform::getEnv(name);
    if (s.empty())
        return defVal;
    const int v = std::atoi(s.c_str());
    return v > 0 ? v : defVal;
}

float envDpi(float defVal)
{
    const std::string s = JZPlatform::getEnv("JZ_SCREEN_DPI");
    if (s.empty())
        return defVal;
    const float v = (float)atof(s.c_str());
    return v > 0.0f ? v : defVal;
}

} // namespace

// Windows 侧这份 Info 里是 HMONITOR/RECT/UINT; Linux 侧只需要逻辑几何 + DPI。
struct JZScreen::Info
{
    int index = 0;
    bool primary = true;
    int w = 0;          // 逻辑像素
    int h = 0;
    float dpi = 96.0f;  // 逻辑 DPI
};

JZScreen::JZScreen()
{
}

JZScreen::JZScreen(int index)
{
    if (index != 0)
        return;   // Linux 只有一块虚拟屏

    m_info = std::make_shared<Info>();
    m_info->index = 0;
    m_info->primary = true;
    m_info->w = envInt("JZ_SCREEN_WIDTH", 1280);
    m_info->h = envInt("JZ_SCREEN_HEIGHT", 800);
    m_info->dpi = envDpi(96.0f);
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
    if (!m_info)
        return std::string();
    const std::string n = JZPlatform::getEnv("JZ_SCREEN_NAME");
    return n.empty() ? std::string("linux") : n;
}

bool JZScreen::isPrimary() const
{
    return m_info && m_info->primary;
}

// 屏幕几何 = 虚拟屏的逻辑尺寸, 原点恒为 (0,0)。
JZRect JZScreen::geometry() const
{
    if (!m_info)
        return JZRect();
    return JZRect(0, 0, m_info->w, m_info->h);
}

JZRect JZScreen::availableGeometry() const
{
    // headless 没有任务栏: 工作区 = 整屏
    return geometry();
}

float JZScreen::logicalDotsPerInch() const
{
    return m_info ? m_info->dpi : 96.0f;
}

float JZScreen::physicalDotsPerInch() const
{
    // headless 没有面板: 物理 = 逻辑
    return logicalDotsPerInch();
}

float JZScreen::devicePixelRatio() const
{
    return m_info ? (m_info->dpi / 96.0f) : 1.0f;
}

JZImage JZScreen::grabScreen() const
{
    // headless 没有合成器可截; 本框架窗口请用 JZWidget::grab()
    jzWarning() << "JZScreen::grabScreen: Linux/headless 环境不支持整屏截图";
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

JZScreen JZScreen::screenAt(const JZPoint&)
{
    return JZScreen(0);
}

JZImage JZScreen::grabWindow(void*)
{
    jzWarning() << "JZScreen::grabWindow: Linux/headless 环境不支持抓取原生窗口";
    return JZImage();
}

float JZScreen::logicalDpiFor(void*)
{
    // 框架内 DPI 查询的唯一入口: 虚拟屏只有一块, 直接取它的逻辑 DPI。
    return primaryScreen().logicalDotsPerInch();
}