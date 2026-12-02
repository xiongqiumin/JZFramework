#ifndef JZ_WIN32_WINDOW_BACKEND_H_
#define JZ_WIN32_WINDOW_BACKEND_H_
#include "JZWindowBackend.h"

// ==================== Windows 真窗口后端 ====================
// 平台相关的东西全在这里: RegisterClassExW/CreateWindowExW、窗口过程(WndProc)、
// 鼠标抓取(SetCapture)、光标(SetCursor)、DPI、IMM(输入法)、JZWin32Thread 消息循环。
//
// 头文件**零 Win32 类型**: 句柄与 IMC 都以 void* 存, 转换在 .cpp 里做 —— 于是
// "JZWidget 的平台代码"可以一眼看出边界(本文件 + JZVirtualWindowBackend)。
class JZFRAMEWORK_API JZWin32WindowBackend : public JZWindowBackend
{
public:
    JZWin32WindowBackend();
    ~JZWin32WindowBackend() override;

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

    // 踢一下主线程消息循环(GetMessage): 弹层隐藏后 execModal 要立刻返回
    void wakeUp(JZWindow* w) override;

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

    // ---- 拖放 (OLE IDropTarget) ----
    // 窗口创建后登记成系统拖放目标 (外部拖文件/图片进来); 销毁前必须 Revoke。
    // 平台侧的 OLE 回调翻译成 JZDrag*Event 后, 交给 JZWindow 的 dragEnter/dragOver/
    // dragLeave/dragDrop 按控件树分发 (见 JZWindow.cpp)。
    void registerDragAndDrop(JZWindow* w) override;
    void revokeDragAndDrop(JZWindow* w) override;

    // 后台模式: env JZ_GAME_BACKGROUND=1 时窗口照常 create (HWND/device 有效、
    // showEvent/场景循环照常触发), 但不显示、且所有绘制请求丢弃 → 逻辑推进但不画。
    // 实现与注释见 .cpp。
    static bool backgroundMode();
    void onInvalidate(JZWindow* w, const JZRect& rc) override;

    // 缓存的默认输入上下文 (IMC): 窗口创建后**始终保持关联**, 不随焦点断开关联 ——
    // 断开会让输入法把中/英状态重置成默认中文(见 updateImeContext 的说明)。
    void* imeContext() const { return m_imeContext; }

private:
    void* m_hwnd = nullptr;        // HWND (本头文件不引 windows.h)
    void* m_imeContext = nullptr;  // HIMC
    void* m_dropTarget = nullptr;  // IDropTarget 实例 (头文件零 COM 类型)
};

#endif // JZ_WIN32_WINDOW_BACKEND_H_
