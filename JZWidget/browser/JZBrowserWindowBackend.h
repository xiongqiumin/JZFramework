#ifndef JZ_BROWSER_WINDOW_BACKEND_H_
#define JZ_BROWSER_WINDOW_BACKEND_H_
#include "JZWindowBackend.h"

#include <string>

// ==================== 浏览器 (WASM) 窗口后端 ====================
//
// 与 JZWin32WindowBackend / JZVirtualWindowBackend 同构: JZWindow 只持"一个后端",
// 平台动作全在这里, 框架语义(命中/焦点/绘制调度)仍由 JZWindow 一份出。
//
// 平台映射:
//   · 窗口      = 页面里的一只 <canvas> (id 由本后端生成, 同时作为 JZCanvas2DBackend 的 target)
//   · 渲染      = JZCanvas2DBackend (CanvasRenderingContext2D), 在 create 时装进 device
//   · 主循环    = JZCore/JZWebThread (emscripten_set_main_loop): 每帧 processEvents
//                 + dealPaint, 脏区经 jzSchedulePaintOnMainThread 合并到主线程 ——
//                 与 Windows 的 JZWin32Thread::processAndPaint 结构完全一致,
//                 本后端不自己起 rAF 循环
//   · 鼠标/键盘 = DOM pointer/key 事件 -> JZMouseEvent / JZKeyEvent
//   · 输入法    = 一块透明 <textarea> 承接焦点与 IME(浏览器负责候选窗/组字),
//                 composition 事件 -> JZImeEvent; 组字串仍由 JZAbstractTextEdit 自绘
//   · 拖放/模态 = 未实现 (浏览器侧拖放走 DnD API, 模态用输入蒙版, 都不是本版范围)
//
// ⚠ 本文件尚未编译验证(本机无 emscripten)。配套改动见 .cpp 头部"接线清单"。
//
// 注意: 与 JZCanvas2DBackend 一样刻意不加 JZFRAMEWORK_API —— 它只进 wasm 产物。
class JZBrowserWindowBackend : public JZWindowBackend
{
public:
    JZBrowserWindowBackend();
    ~JZBrowserWindowBackend() override;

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

    // 浏览器里没有"阻塞的模态循环": 返回 0 即可, 由调用方决定后续流程。
    int    execModal(JZWindow* w, bool disableOwner) override;
    JZImage grabClient(JZWindow* w) override;

    // ---- 输入法 (IME) ----
    void imeAssociate(JZWindow* w) override;
    void imePrepare(JZWindow* w, int fontPixelSize) override;
    void imeCancel(JZWindow* w) override;
    void imeUpdateUi(JZWindow* w, bool show) override;
    void imeSetPosition(JZWindow* w, const JZRect& lineRect, const JZPoint& candPos) override;

    // ---- 重绘 ----
    // 不覆写 onInvalidate / onPainted: 基类默认实现就是"把脏区排给主线程"
    // (jzSchedulePaintOnMainThread)。wasm 下那个函数投给 JZWebThread, 由它的
    // rAF 主循环统一 processEvents + dealPaint —— 与 Windows 同一条路。
    // canvas 是直接绘制的, onPainted 无事可做。

    int handleId() const { return m_handle; }
    JZWindow* window() const { return m_window; }

    // 最近一次鼠标按下/移动的客户区逻辑坐标 (DOM 事件没有 GetCursorPos, updateCursor 要用)
    void setLastMousePos(const JZPoint& p) { m_lastMouse = p; m_hasMouse = true; }

private:
    bool m_created = false;
    int  m_handle = 0;             // 与 JS 之间的窗口句柄(自增整数, 免去每帧字符串编解码)
    std::string m_cssId;           // canvas 的 DOM id / JZCanvas2DBackend 的 target
    std::string m_title;

    JZWindow* m_window = nullptr;
    int  m_x = 0;
    int  m_y = 0;
    int  m_w = 0;
    int  m_h = 0;
    bool m_visible = true;
    bool m_hasFocus = false;
    bool m_imeEnabled = true;
    JZPoint m_lastMouse;
    bool m_hasMouse = false;
    bool m_captured = false;       // 仅供诊断: DOM 抓取由 JS 的 pointer capture 负责
};

#endif // JZ_BROWSER_WINDOW_BACKEND_H_
