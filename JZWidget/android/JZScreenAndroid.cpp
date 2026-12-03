// =============================================================================
// JZScreen —— Android 实现 (占位骨架)
//
// 与 browser/JZScreenBrowser.cpp 同构: 同一组 JZScreen 函数的 Android 版,
// Android 构建不编 JZScreen.cpp(Windows)那个文件。
//
// 落地时的平台映射 (待实现):
//   · 屏幕几何 = Java DisplayMetrics 经 JNI 给出 (widthPixels/heightPixels/density);
//   · DPI      = density * 160 (Android 的 density 是相对 160dpi 的比例);
//   · 截屏     = 本进程窗口用 JZWidget::grab()/PixelCopy, 整屏截图 Android 10+ 要
//                 MediaProjection 授权, 占位阶段直接返回空图。
//
// ⚠ 当前所有查询返回默认值, 未编译验证。
// =============================================================================
#if defined(__ANDROID__)

#include "JZScreen.h"

// Windows 侧 Info 里是 HMONITOR/RECT/UINT; Android 侧只需逻辑几何 + density。
struct JZScreen::Info
{
    int index = 0;
    bool primary = true;
    int w = 0;      // 逻辑像素
    int h = 0;
    float density = 1.0f;
};

JZScreen::JZScreen() {}
JZScreen::JZScreen(int) {}

bool JZScreen::isValid() const { return false; }
int JZScreen::index() const { return -1; }
std::string JZScreen::name() const { return std::string(); }
bool JZScreen::isPrimary() const { return false; }

JZRect JZScreen::geometry() const { return JZRect(); }
JZRect JZScreen::availableGeometry() const { return JZRect(); }

float JZScreen::logicalDotsPerInch() const { return 96.0f; }
float JZScreen::physicalDotsPerInch() const { return 96.0f; }
float JZScreen::devicePixelRatio() const { return 1.0f; }

JZImage JZScreen::grabScreen() const { return JZImage(); }

int JZScreen::count() { return 0; }
JZScreen JZScreen::primaryScreen() { return JZScreen(); }
JZScreen JZScreen::screenAt(const JZPoint&) { return JZScreen(); }

JZImage JZScreen::grabWindow(void*) { return JZImage(); }
float JZScreen::logicalDpiFor(void*) { return 96.0f; }

#endif // __ANDROID__
