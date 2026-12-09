#ifndef JZ_BROWSER_WINDOW_BACKEND_H_
#define JZ_BROWSER_WINDOW_BACKEND_H_
#include "JZWindowBackend.h"

#include <string>

// ==================== 浏览器 (WASM) 窗口后端 ====================
//
// 与 JZWin32WindowBackend / JZVirtualWindowBackend 同构: JZWindow 只持"一个后端",
// 平台动作全在这里, 框架语义(命中/焦点/绘制调度)仍由 JZWindow 一份出。
//
// 平台映射(wasm 固定双线程 -sPROXY_TO_PTHREAD):
//   · 窗口      = 页面里的一只 <canvas> (id 由本后端生成); DOM 只在浏览器主线程碰
//   · 平台调用  = worker 经 MAIN_THREAD_EM_ASM -> jzBrowserMain* 代理到主线程
//   · 渲染      = worker 侧 JZMainThreadRenderBackend, 把 JZLayer 交给主线程回放
//                 (主线程的 JZDisplayDevice 默认 = JZCanvas2DBackend)
//   · 主循环    = JZCore/JZWebThread 在 worker 上阻塞 run(): processEvents + dealPaint
//   · 输入      = DOM 事件回调在主线程, postEvent/runOnObject 投递到业务线程(本文件 JS 回调入口)
//   · 鼠标/键盘 = DOM pointer/key 事件 -> JZMouseEvent / JZKeyEvent
//   · 输入法    = 一块透明 <textarea> 承接焦点与 IME(浏览器负责候选窗/组字),
//                 composition 事件 -> JZImeEvent; 组字串仍由 JZAbstractTextEdit 自绘
//   · 拖放/模态 = 未实现 (浏览器侧拖放走 DnD API, 模态用输入蒙版, 都不是本版范围)
//
// 屏幕: 页面指定的一块 DOM 区域(jz_browser_bridge.js 的 setScreenArea), 区域左上角 =
// 框架屏幕逻辑坐标原点; canvas 建在区域里, 区域是硬边界(overflow:hidden)。
// 窗口位置 = 区域坐标, create 时按 JZWindow 的 m_hasScreenPos 一次就位(与 Win32 后端同款)。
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
    // 不覆写 onInvalidate / onPainted: 基类默认实现把脏区排给 jzSchedulePaintOnMainThread,
    // 投给 worker 上的 JZWebThread; dealPaint 再经 JZMainThreadRenderBackend 到主线程画。
    // canvas 在回放后才更新, onPainted 无事可做。

    int handleId() const { return m_handle; }
    JZWindow* window() const { return m_window; }

    // 最近一次鼠标按下/移动的客户区逻辑坐标 (DOM 事件没有 GetCursorPos, updateCursor 要用)
    void setLastMousePos(const JZPoint& p) { m_lastMouse = p; m_hasMouse = true; }

    // 屏幕区域尺寸变化时(DOM 侧已改, 框架逻辑尺寸随之改)同步后端缓存的客户区尺寸:
    // containsScreenPoint / grabClient 用的都是这两个值。
    void syncClientSize(int cw, int ch) { m_w = cw > 0 ? cw : 1; m_h = ch > 0 ? ch : 1; }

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
