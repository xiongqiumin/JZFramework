#ifndef JZ_ANDROID_WINDOW_BACKEND_H_
#define JZ_ANDROID_WINDOW_BACKEND_H_
#include "JZWindowBackend.h"

#include <string>

// ==================== Android 窗口后端 ====================
//
// 与 JZWin32WindowBackend / JZBrowserWindowBackend 同构: JZWindow 只持"一个后端",
// 平台动作全在这里, 框架语义(命中/焦点/绘制调度)仍由 JZWindow 一份出。
//
// 多窗口(对齐 wasm 的 registry()):
//   · 每只 JZWindow 分配一个 int handle, 对应 Java 一只 JZSurfaceView;
//   · create/destroy/show/setSize/setPos/setTop 经 JNI 调 JZActivity 管理 View 树;
//   · 输入事件带 handle, C++ 按 handle 查 backend 投递(见 JZAndroidJniNative.cpp)。
//
// 平台映射:
//   · 窗口      = JZSurfaceView + 它的 Surface;
//   · 渲染      = 业务线程装 JZAndroidMainThreadRenderBackend(proxy), UI 线程回放;
//   · 主循环    = C++ 业务线程自泵; UI 线程 Choreographer 只回放 + 投递输入;
//   · 模态      = execModal 非阻塞(对齐 wasm), 靠 JZWindow 的输入 gate 实现。
//
// 状态: 已在 Android 构建(NDK)里验证过; 本机 E:\libs\android-min 只有 SDK(打包/签名/adb), 没有 NDK —— 改这里需在带 NDK 的环境复核。
// 与 JZBrowserWindowBackend 一样刻意不加
//   JZFRAMEWORK_API —— 它只进 Android 构建, 不进 Windows 的 JZFramework.dll。
class JZAndroidWindowBackend : public JZWindowBackend
{
public:
    JZAndroidWindowBackend();
    ~JZAndroidWindowBackend() override;

    bool create(JZWindow* w) override;
    void destroy(JZWindow* w) override;
    void onPlatformDestroyed(JZWindow* w) override;
    bool isCreated() const override;
    void* handle() const override;

    void show(JZWindow* w) override;
    void hide(JZWindow* w) override;
    void setTitle(JZWindow* w, const std::string& title) override;
    void setClientSize(JZWindow* w, int cw, int ch) override;
    void setScreenPos(JZWindow* w, int x, int y) override;

    JZPoint clientToScreen(JZWindow* w, const JZPoint& pt) const override;
    JZPoint screenToClient(JZWindow* w, const JZPoint& pt) const override;
    float deviceScale(JZWindow* w) const override;
    bool containsScreenPoint(JZWindow* w, int x, int y) const override;

    void setTop(JZWindow* w, bool on) override;
    void showMinimized(JZWindow* w) override;
    void showMaximized(JZWindow* w) override;
    void showNormal(JZWindow* w) override;
    void activate(JZWindow* w) override;
    void updateCursor(JZWindow* w) override;
    void setCapture(JZWindow* w, bool on) override;

    int    execModal(JZWindow* w, bool disableOwner) override;
    JZImage grabClient(JZWindow* w) override;

    void imeAssociate(JZWindow* w) override;
    void imePrepare(JZWindow* w, int fontPixelSize) override;
    void imeCancel(JZWindow* w) override;
    void imeUpdateUi(JZWindow* w, bool show) override;
    void imeSetPosition(JZWindow* w, const JZRect& lineRect, const JZPoint& candPos) override;

    int handleId() const { return m_handle; }
    JZWindow* window() const { return m_window; }

private:
    bool m_created = false;
    int  m_handle = 0;
    JZWindow* m_window = nullptr;
    int m_w = 0;
    int m_h = 0;
    int m_x = 0;
    int m_y = 0;
};

// 按 handle 找后端/窗口(供 JNI 事件路由, 对称 wasm 的 backendOf)。
JZAndroidWindowBackend* jzAndroidBackendOf(int handle);

#endif // JZ_ANDROID_WINDOW_BACKEND_H_
