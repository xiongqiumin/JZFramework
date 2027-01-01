#ifndef JZ_LINUX_WINDOW_BACKEND_H_
#define JZ_LINUX_WINDOW_BACKEND_H_
#include "JZWindowBackend.h"

// ==================== Linux / headless 窗口后端 ====================
//
// 与 JZWin32WindowBackend / JZBrowserWindowBackend / JZAndroidWindowBackend 同构:
// JZWindow 只持"一个后端", 平台动作全在这里, 框架语义一份出。
//
// 平台映射 (headless):
//   · 窗口   = 一个 JZWindowBackend 对象 + 一块 CPU 离屏帧缓冲 (没有 X11/Wayland);
//   · create -> device()->initOffscreen(w*scale, h*scale);
//   · show   -> doPaint(rect()) 出首帧 (之后脏区经 runOnObject 排到窗口线程画);
//   · 取帧   -> device()->snapshot(img) (帧缓冲就在本进程内存里, 随时可读);
//   · 坐标   = 恒等 (屏幕逻辑坐标 == 客户区逻辑坐标 + 窗口位置);
//   · IME/光标/抓取/模态/拖放 = 空实现 (没有原生窗口可挂)。
//
// 与 JZVirtualWindowBackend (binary/virtual_device) 的差别: 那个挂在"虚拟桌面"上,
// 帧要推给桌面合成; 这个就是 JZWidget 模块在 Linux 上的**默认后端** —— 窗口自己
// 就是终端, show 之后画面只存在于帧缓冲里, grab()/AI 截图照常工作。
class JZLinuxWindowBackend : public JZWindowBackend
{
public:
    JZLinuxWindowBackend();
    ~JZLinuxWindowBackend() override;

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

    // 脏区 -> runOnObject 排到窗口所属线程画 (见 onInvalidate 的说明)。
    void onInvalidate(JZWindow* w, const JZRect& rc) override;
    void wakeUp(JZWindow* w) override;

private:
    bool m_created = false;
    // 句柄 = 后端对象自己 (与虚拟桌面的"句柄=窗口对象"同款思路:
    // nativeHandle() 非空即"平台窗口已建")。
    JZWindow* m_window = nullptr;
    int m_x = 0;
    int m_y = 0;
};

#endif // JZ_LINUX_WINDOW_BACKEND_H_