// ==================== 浏览器 (WASM) 窗口后端 ====================
//
// 本文件是 JZWidget 的平台代码在浏览器上的边界: DOM 窗口、DOM 事件、IME 代理。
// JZWindow.cpp 一行都不用改 —— 与 JZWin32WindowBackend / JZVirtualWindowBackend
// 走的是同一个 JZWindowBackend 接口。
//
// ⚠ 尚未编译验证(本机没有 emscripten)。落地前需要补这几处接线:
//   1) JZDisplayDevice.cpp 的默认渲染后端:
//        #if defined(__EMSCRIPTEN__)
//        JZRenderBackend* jzCreateRenderBackend() { return new JZCanvas2DBackend(); }
//        #else
//        ... JZD2DBackend ...
//        #endif
//      (本文件的 create() 里已经显式 setRenderBackend, 这里只是让"未装后端"的路径也对)
//   2) JZAbstractTextEdit.cpp 的 nativeHwndOf(): __EMSCRIPTEN__ 下返回 nullptr ——
//      于是 updateIMEWindowPos() 会自动落到 win->setImeWindowPos(...) 这条
//      "没有原生窗口"的路径(与虚拟桌面同一分支), 由本后端的 imeSetPosition 接管。
//   3) JZWindow.cpp 顶部 include 了 JZWin32Thread.h 并直接用它的 wakeUp: wasm 下要
//      换成 __EMSCRIPTEN__ 分支。主循环本身已经不在本文件里 —— JZCore/JZWebThread
//      用 emscripten_set_main_loop 驱动 processEvents + dealPaint, 脏区走
//      jzSchedulePaintOnMainThread() (wasm 实现在 JZWebThread.cpp)。
//   4) JZWidget.cmake 的 EMSCRIPTEN 分支(见该文件末尾)。
#include "JZBrowserWindowBackend.h"

#if defined(__EMSCRIPTEN__)

#include "JZApplication.h"
#include "JZCanvas2DBackend.h"
#include "JZDisplayDevice.h"
#include "JZWebThread.h"
#include "JZImage.h"
#include "JZImeEvent.h"
#include "JZKeyEvent.h"
#include "JZMouseEvent.h"
#include "JZWidget.h"
#include "JZWindow.h"

#include <emscripten/emscripten.h>
#include <emscripten/val.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

using emscripten::val;

namespace {

int s_nextHandle = 0;

// handle -> 后端: JS 回调只带一个整数句柄(避免每帧/每个事件都编解码字符串)。
std::map<int, JZBrowserWindowBackend*>& registry()
{
    static std::map<int, JZBrowserWindowBackend*> m;
    return m;
}

val bridge()
{
    return val::global("JZBrowser");
}

bool bridgeReady()
{
    const val b = bridge();
    return !b.isUndefined() && !b.isNull();
}

JZBrowserWindowBackend* backendOf(int handle)
{
    auto it = registry().find(handle);
    return (it == registry().end()) ? nullptr : it->second;
}

// 返回 std::string: embind 的 val::call 拒绝隐式绑定裸指针
// (wire.h: "Implicitly binding raw pointers is illegal")。
std::string cssCursorName(JZCursorShape shape)
{
    switch (shape) {
    case JZCursorShape::IBeam:        return "text";
    case JZCursorShape::PointingHand: return "pointer";
    case JZCursorShape::SizeHor:      return "ew-resize";
    case JZCursorShape::SizeVer:      return "ns-resize";
    case JZCursorShape::SizeAll:      return "move";
    case JZCursorShape::SizeFDiag:    return "nwse-resize";
    case JZCursorShape::SizeBDiag:    return "nesw-resize";
    case JZCursorShape::Cross:        return "crosshair";
    case JZCursorShape::Forbidden:    return "not-allowed";
    case JZCursorShape::Wait:         return "wait";
    case JZCursorShape::Arrow:
    default:                          return "default";
    }
}

JZMouseEvent::Button toButton(int b)
{
    switch (b) {
    case 1: return JZMouseEvent::LeftButton;
    case 2: return JZMouseEvent::RightButton;
    case 3: return JZMouseEvent::MiddleButton;
    default: return JZMouseEvent::NoButton;
    }
}

} // namespace

// ==================== 生命周期 ====================

JZBrowserWindowBackend::JZBrowserWindowBackend() = default;

JZBrowserWindowBackend::~JZBrowserWindowBackend()
{
    if (m_handle)
        registry().erase(m_handle);
}

bool JZBrowserWindowBackend::create(JZWindow* w)
{
    if (!w)
        return false;
    if (m_created)
        return true;
    if (!bridgeReady())
        return false;   // JZBrowser 桥没加载: 页面忘了引 jz_browser_bridge.js

    const int cw = std::max(1, w->width());
    const int ch = std::max(1, w->height());
    const float scale = deviceScale(w);

    m_handle = ++s_nextHandle;
    m_cssId = "jz_canvas_" + std::to_string(m_handle);
    m_title = w->title();
    m_w = cw;
    m_h = ch;
    m_window = w;

    val b = bridge();
    if (!b.call<bool>("createWindow", m_handle, m_cssId, m_title, cw, ch, (double)scale))
        return false;

    // 渲染: Canvas2D 后端直接画进这只 canvas 的 2D 上下文。
    // target = canvas 的 DOM id (与 JZCanvas2DBackend::init 的约定一致)。
    JZDisplayDevice* dev = w->device();
    if (!dev) {
        b.call<void>("destroyWindow", m_handle);
        return false;
    }
    dev->setScale(scale);
    dev->setRenderBackend(new JZCanvas2DBackend());
    dev->init((void*)m_cssId.c_str(),
              (unsigned)std::lround((double)cw * scale),
              (unsigned)std::lround((double)ch * scale));

    m_created = true;
    registry()[m_handle] = this;
    b.call<void>("attachEvents", m_handle);
    return true;
}

void JZBrowserWindowBackend::destroy(JZWindow* w)
{
    (void)w;
    if (!m_created)
        return;
    if (m_handle) {
        if (bridgeReady())
            bridge().call<void>("destroyWindow", m_handle);
        registry().erase(m_handle);
    }
    m_created = false;
    m_handle = 0;
    m_visible = false;
}

void JZBrowserWindowBackend::onPlatformDestroyed(JZWindow* w)
{
    // 浏览器侧没有"系统把窗口收走"这回事(标签页卸载时 wasm 已经一起没了),
    // 语义上等价于 destroy, 但不碰 device(它由 JZWindow 持有)。
    destroy(w);
}

bool JZBrowserWindowBackend::isCreated() const
{
    return m_created;
}

void* JZBrowserWindowBackend::handle() const
{
    // 句柄 = canvas id 的字符串指针: **不能当 HWND 用**。
    // 用途只有两个: "平台窗口建了没有"(非空) 与 JZAbstractTextEdit::imeWindowRect 的
    // 前置判断(它要求窗口已创建才肯算候选框位置)。
    return m_created ? static_cast<void*>(const_cast<char*>(m_cssId.c_str())) : nullptr;
}

// ==================== 显隐 / 标题 / 几何 ====================

void JZBrowserWindowBackend::show(JZWindow* w)
{
    (void)w;
    if (!m_created)
        return;
    m_visible = true;
    if (bridgeReady())
        bridge().call<void>("show", m_handle, true);
}

void JZBrowserWindowBackend::hide(JZWindow* w)
{
    (void)w;
    if (!m_created)
        return;
    m_visible = false;
    if (bridgeReady())
        bridge().call<void>("show", m_handle, false);
}

void JZBrowserWindowBackend::setTitle(JZWindow* w, const std::string& title)
{
    (void)w;
    m_title = title;
    if (m_created && bridgeReady())
        bridge().call<void>("setTitle", m_handle, title);
}

void JZBrowserWindowBackend::setClientSize(JZWindow* w, int cw, int ch)
{
    if (!m_created || !w || !w->device())
        return;
    m_w = std::max(1, cw);
    m_h = std::max(1, ch);
    const float s = w->device()->scale();
    if (bridgeReady())
        bridge().call<void>("setClientSize", m_handle, m_w, m_h, (double)s);

    // canvas.width/height 变了 -> 渲染目标按物理像素重建
    w->device()->resize((int)std::lround((double)m_w * s),
                        (int)std::lround((double)m_h * s));
    w->update();
}

void JZBrowserWindowBackend::setScreenPos(JZWindow* w, int x, int y)
{
    (void)w;
    m_x = x;
    m_y = y;
    if (m_created && bridgeReady())
        bridge().call<void>("setScreenPos", m_handle, x, y);
}

// ==================== 坐标换算 ====================
// 浏览器里"屏幕逻辑坐标"就是视口 CSS 坐标; devicePixelRatio 只影响渲染分辨率,
// 不影响坐标(与框架"坐标恒为逻辑像素"的口径一致)。

JZPoint JZBrowserWindowBackend::clientToScreen(JZWindow* w, const JZPoint& pt) const
{
    (void)w;
    if (!m_created || !bridgeReady())
        return pt;
    val r = bridge().call<val>("clientToScreen", m_handle, pt.x(), pt.y());
    if (r.isUndefined() || r.isNull())
        return pt;
    return JZPoint(r["x"].as<int>(), r["y"].as<int>());
}

JZPoint JZBrowserWindowBackend::screenToClient(JZWindow* w, const JZPoint& pt) const
{
    (void)w;
    if (!m_created || !bridgeReady())
        return pt;
    val r = bridge().call<val>("screenToClient", m_handle, pt.x(), pt.y());
    if (r.isUndefined() || r.isNull())
        return pt;
    return JZPoint(r["x"].as<int>(), r["y"].as<int>());
}

float JZBrowserWindowBackend::deviceScale(JZWindow* w) const
{
    (void)w;
    if (!bridgeReady())
        return 1.0f;
    const double d = bridge().call<double>("devicePixelRatio");
    return (d > 0.0) ? (float)d : 1.0f;
}

bool JZBrowserWindowBackend::containsScreenPoint(JZWindow* w, int x, int y) const
{
    (void)w;
    if (!m_created)
        return false;
    const JZPoint p = screenToClient(nullptr, JZPoint(x, y));
    return p.x() >= 0 && p.y() >= 0 && p.x() < m_w && p.y() < m_h;
}

// ==================== 窗口状态 ====================

void JZBrowserWindowBackend::setTop(JZWindow* w, bool on)
{
    (void)w;
    if (m_created && bridgeReady())
        bridge().call<void>("setTop", m_handle, on);
}

// 浏览器里没有"最小化/最大化"的原生窗口状态: 页面里 canvas 的位置尺寸由框架自己管。
// 这三个入口按"显示/隐藏"近似, 真正的最大化需要页面宿主给容器(后续按需补)。
void JZBrowserWindowBackend::showMinimized(JZWindow* w)
{
    hide(w);
}

void JZBrowserWindowBackend::showMaximized(JZWindow* w)
{
    show(w);
}

void JZBrowserWindowBackend::showNormal(JZWindow* w)
{
    show(w);
}

void JZBrowserWindowBackend::activate(JZWindow* w)
{
    (void)w;
    if (!m_created || !bridgeReady())
        return;
    // 只把焦点交给 textarea; "窗口获得焦点"由 JS 的 focus 事件回流(setWindowFocus)
    bridge().call<void>("activate", m_handle);
}

void JZBrowserWindowBackend::updateCursor(JZWindow* w)
{
    if (!m_created || !w || !bridgeReady())
        return;

    // 与 Windows 同一套取值顺序: 拖拽抓取中的控件优先, 否则光标下的最深控件, 兜底窗口。
    JZWidget* target = w->mouseGrabber()
        ? w->mouseGrabber()
        : (m_hasMouse ? w->hitTest(w->mapToGlobal(m_lastMouse)) : nullptr);
    if (!target)
        target = w;

    // 全屏蒙版期间: 蒙版下方一律默认箭头(不露出下层控件的光标)
    if (w->inputGate() && w->inputGate()->isVisible() && target != w->inputGate()) {
        bool inGate = false;
        for (JZWidget* p = target; p; p = p->parentWidget()) {
            if (p == w->inputGate()) { inGate = true; break; }
        }
        if (!inGate)
            target = w;
    }

    bridge().call<void>("setCursor", m_handle, cssCursorName(target->cursor().shape()));
}

void JZBrowserWindowBackend::setCapture(JZWindow* w, bool on)
{
    // DOM 侧不需要显式抓取: pointerdown 时 JS 自己 setPointerCapture(保证拖出画布还能收到
    // move/up), pointerup 释放。这里只记录状态供诊断, 不做平台调用。
    (void)w;
    m_captured = on;
}

// ==================== 模态 / 取帧 ====================

int JZBrowserWindowBackend::execModal(JZWindow* w, bool disableOwner)
{
    // wasm 跑在浏览器主线程上, 不能阻塞(阻塞会把渲染与输入一起冻住)。
    // 模态语义改由 JZWindow::setInputGate(全屏蒙版) + 页面内状态机实现, 这里直接返回。
    (void)w;
    (void)disableOwner;
    return 0;
}

JZImage JZBrowserWindowBackend::grabClient(JZWindow* w)
{
    if (!m_created || !bridgeReady())
        return JZImage();

    val px = bridge().call<val>("grabPixels", m_handle);
    if (px.isUndefined() || px.isNull())
        return JZImage();

    // canvas 的像素是**物理像素**(CSS 尺寸 × dpr); grabClient 的契约是客户区一帧,
    // 这里按物理尺寸返回(与 Windows 的抓屏同口径: 抓回来的是屏幕像素)。
    const int pw = (int)std::lround((double)m_w * deviceScale(w));
    const int ph = (int)std::lround((double)m_h * deviceScale(w));
    std::vector<uint8_t> rgba = emscripten::convertJSArrayToNumberVector<uint8_t>(px);
    if ((int)rgba.size() < pw * ph * 4)
        return JZImage();
    return JZImage::fromRGBA(rgba.data(), pw, ph);
}

// ==================== 输入法 (IME) ====================
// 与 Windows 的分工完全相反: 那边是控件拿 IMC 自己画组字、自己给 CANDIDATEFORM;
// 浏览器里**候选窗/组字输入法 UI 全归浏览器**, 我们只负责:
//   · 用透明 textarea 承接焦点(把焦点位置告诉浏览器),
//   · 把 composition 事件翻成 JZImeEvent(组字串仍由 JZAbstractTextEdit 自绘)。
void JZBrowserWindowBackend::imeAssociate(JZWindow* w)
{
    (void)w;
    if (!m_created || !bridgeReady())
        return;
    bridge().call<void>("imeAttach", m_handle);
}

void JZBrowserWindowBackend::imePrepare(JZWindow* w, int fontPixelSize)
{
    (void)w;
    if (!m_created || !bridgeReady())
        return;
    // 字号决定 textarea 的 caret 高度 -> 浏览器据此拉开候选窗与输入行的间距
    bridge().call<void>("imeSetFont", m_handle, fontPixelSize);
}

void JZBrowserWindowBackend::imeCancel(JZWindow* w)
{
    (void)w;
    if (!m_created || !bridgeReady())
        return;
    bridge().call<void>("imeCancel", m_handle);
}

void JZBrowserWindowBackend::imeUpdateUi(JZWindow* w, bool show)
{
    (void)w;
    if (!m_created || !bridgeReady())
        return;
    m_imeEnabled = show;
    // show=false: 焦点不接受输入法(焦点在按钮/列表上)。浏览器无法"关掉输入法",
    // 但可以把代理 textarea 挪出视口 -> 候选窗跟着落到屏幕外, 键盘事件仍不丢。
    bridge().call<void>("imeSetEnabled", m_handle, show);
}

void JZBrowserWindowBackend::imeSetPosition(JZWindow* w, const JZRect& lineRect,
                                            const JZPoint& candPos)
{
    (void)w;
    (void)candPos;   // 浏览器按 textarea 的 caret 自己摆候选窗, 只需要"输入行"这块矩形
    if (!m_created || !bridgeReady())
        return;
    // lineRect 是**屏幕逻辑坐标**(JZAbstractTextEdit::imeWindowRect 给的),
    // 在浏览器里就是视口 CSS 坐标 -> textarea 用 position:fixed 直接照搬。
    bridge().call<void>("imeSetPosition", m_handle,
                        lineRect.left(), lineRect.top(),
                        lineRect.width(), lineRect.height());
}

// ==================== 重绘调度 ====================
// 这里**不**维护脏区: 基类 JZWindowBackend::onInvalidate 会调
// jzSchedulePaintOnMainThread()(wasm 版在 JZCore/JZWebThread.cpp), 脏区进主线程的
// paint task, 由 rAF 主循环的 dealPaint() 统一 doPaint —— 与 Windows 完全同一条路。
// 只有一点不同: canvas 是同步直接绘制的, 没有交换链要提交(所以 onPainted 也无需覆写)。

// ==================== JS 回调入口 ====================
// 全部返回 int: 0 = 没处理, 1 = 已处理。
// 键盘的返回值会被 JS 用来决定是否 e.preventDefault() —— 这正是"控件认了就吞掉
// 浏览器默认行为(光标移动/退格/焦点跳转), 不认就交给浏览器产生字符"的那条分界线,
// 与 Windows 上 WM_KEYDOWN -> DefWindowProc -> WM_CHAR 的语义一致。
extern "C" {

EMSCRIPTEN_KEEPALIVE int jzBrowserMouse(int handle, int type, int button,
                                        int gx, int gy, int lx, int ly,
                                        int wheel, int mods)
{
    JZBrowserWindowBackend* b = backendOf(handle);
    if (!b || !b->window())
        return 0;
    JZWindow* w = b->window();
    b->setLastMousePos(JZPoint(lx, ly));

    JZMouseEvent::MouseType mt;
    switch (type) {
    case 0:  mt = JZMouseEvent::Press;   break;
    case 1:  mt = JZMouseEvent::Release; break;
    case 2:  mt = JZMouseEvent::Move;    break;
    case 3:  mt = JZMouseEvent::Wheel;   break;
    default: return 0;
    }

    JZMouseEvent ev(mt, toButton(button), JZPoint(gx, gy), JZPoint(lx, ly),
                    wheel, (uint32_t)mods);
    return w->onWindowProcess(&ev) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int jzBrowserKey(int handle, unsigned key, int mods,
                                      int press, int repeat)
{
    JZBrowserWindowBackend* b = backendOf(handle);
    if (!b || !b->window())
        return 0;
    JZWindow* w = b->window();

    // key 由 JS 直接给 DOM 的 keyCode —— 数值与 Win32 VK_* 一致(见 JZKeyEvent.h)
    JZKeyEvent ev((uint32_t)key, (uint32_t)mods, std::string(), repeat != 0);
    if (!press)
        ev.setPress(false);
    return w->onWindowProcess(&ev) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int jzBrowserText(int handle, const char* utf8)
{
    JZBrowserWindowBackend* b = backendOf(handle);
    if (!b || !b->window() || !utf8 || !*utf8)
        return 0;
    // 直接键入的字符(含粘贴): 与 Windows 的 WM_CHAR 同形 —— JZKeyEvent, text 非空
    JZKeyEvent ev(0, JZKeyEvent::NoModifier, std::string(utf8), false);
    return b->window()->onWindowProcess(&ev) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int jzBrowserIme(int handle, int flags, const char* comp,
                                      const char* result, int cursor)
{
    JZBrowserWindowBackend* b = backendOf(handle);
    if (!b || !b->window())
        return 0;

    JZImeEvent ev(flags);
    if (comp)
        ev.setCompString(comp);
    if (result)
        ev.setResultString(result);
    if (cursor >= 0 && ev.hasFlag(JZImeEvent::CursorPos))
        ev.setCompCursor(cursor);
    return b->window()->onWindowProcess(&ev) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int jzBrowserFocus(int handle, int got)
{
    JZBrowserWindowBackend* b = backendOf(handle);
    if (!b || !b->window())
        return 0;
    // 与 WM_SETFOCUS / WM_KILLFOCUS 同一条路: 框架语义(焦点控件进出/IMC 重算)只有一份
    b->window()->setWindowFocus(got != 0);
    return 1;
}

EMSCRIPTEN_KEEPALIVE int jzBrowserResize(int handle, int cw, int ch)
{
    JZBrowserWindowBackend* b = backendOf(handle);
    if (!b || !b->window())
        return 0;
    b->window()->windowResized(cw, ch);
    return 1;
}

// ⚠ 这里**没有**"每帧驱动"的入口: 主循环在框架里(JZCore/JZWebThread 用
//   emscripten_set_main_loop 驱动 processEvents + dealPaint), JS 不参与循环,
//   只负责 DOM 事件转发。这样 wasm 与 Windows 的循环结构完全对称。

} // extern "C"

// ==================== 默认后端工厂 (wasm 版) ====================
// 与 JZWin32WindowBackend.cpp 里的同名函数互斥(CMake 按平台二选一)。
JZWindowBackend* jzCreateDefaultWindowBackend()
{
    return new JZBrowserWindowBackend();
}

// 注: jzSchedulePaintOnMainThread() 的 wasm 实现在 JZCore/JZWebThread.cpp ——
// 它属于"主线程"而不是"窗口后端"(与 Windows 版放在 JZWin32WindowBackend.cpp
// 是对称的: 两边都跟着各自的线程实现走)。

#else // !__EMSCRIPTEN__

// 非 wasm 构建里本文件为空实现(与 JZCanvas2DBackend.cpp 同款), 免得被误加进
// Windows 源列表时链接报"纯虚函数未覆盖"。

JZBrowserWindowBackend::JZBrowserWindowBackend() = default;
JZBrowserWindowBackend::~JZBrowserWindowBackend() = default;

bool JZBrowserWindowBackend::create(JZWindow*) { return false; }
void JZBrowserWindowBackend::destroy(JZWindow*) {}
void JZBrowserWindowBackend::onPlatformDestroyed(JZWindow*) {}
bool JZBrowserWindowBackend::isCreated() const { return false; }
void* JZBrowserWindowBackend::handle() const { return nullptr; }
void JZBrowserWindowBackend::show(JZWindow*) {}
void JZBrowserWindowBackend::hide(JZWindow*) {}
void JZBrowserWindowBackend::setTitle(JZWindow*, const std::string&) {}
void JZBrowserWindowBackend::setClientSize(JZWindow*, int, int) {}
void JZBrowserWindowBackend::setScreenPos(JZWindow*, int, int) {}
JZPoint JZBrowserWindowBackend::clientToScreen(JZWindow*, const JZPoint& pt) const { return pt; }
JZPoint JZBrowserWindowBackend::screenToClient(JZWindow*, const JZPoint& pt) const { return pt; }
float JZBrowserWindowBackend::deviceScale(JZWindow*) const { return 1.0f; }
bool JZBrowserWindowBackend::containsScreenPoint(JZWindow*, int, int) const { return false; }
void JZBrowserWindowBackend::setTop(JZWindow*, bool) {}
void JZBrowserWindowBackend::showMinimized(JZWindow*) {}
void JZBrowserWindowBackend::showMaximized(JZWindow*) {}
void JZBrowserWindowBackend::showNormal(JZWindow*) {}
void JZBrowserWindowBackend::activate(JZWindow*) {}
void JZBrowserWindowBackend::updateCursor(JZWindow*) {}
void JZBrowserWindowBackend::setCapture(JZWindow*, bool) {}
int  JZBrowserWindowBackend::execModal(JZWindow*, bool) { return 0; }
JZImage JZBrowserWindowBackend::grabClient(JZWindow*) { return JZImage(); }
void JZBrowserWindowBackend::imeAssociate(JZWindow*) {}
void JZBrowserWindowBackend::imePrepare(JZWindow*, int) {}
void JZBrowserWindowBackend::imeCancel(JZWindow*) {}
void JZBrowserWindowBackend::imeUpdateUi(JZWindow*, bool) {}
void JZBrowserWindowBackend::imeSetPosition(JZWindow*, const JZRect&, const JZPoint&) {}

// 与 windows/JZWin32WindowBackend.cpp 末尾的工厂对称:
// JZWindow 构造时经它拿到"当前平台的默认窗口后端"。
// ⚠ 浏览器构建必须定义它, 否则未定义符号会在运行期变成 abort/表越界
//   (createWindow 一调就崩, 表现为 "table index is out of bounds")。
JZWindowBackend* jzCreateDefaultWindowBackend()
{
    return new JZBrowserWindowBackend();
}

#endif // __EMSCRIPTEN__
