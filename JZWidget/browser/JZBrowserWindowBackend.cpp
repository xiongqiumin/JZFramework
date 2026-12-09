// ==================== 浏览器 (WASM) 窗口后端 ====================
//
// 本文件是 JZWidget 的平台代码在浏览器上的边界: DOM 窗口、DOM 事件、IME 代理。
// JZWindow.cpp 一行都不用改 —— 与 JZWin32WindowBackend / JZVirtualWindowBackend
// 走的是同一个 JZWindowBackend 接口。
//
// 屏幕(设计见 jz_browser_bridge.js 头注释): 页面指定的一块 DOM 区域, 区域左上角 =
// 框架屏幕逻辑坐标原点, 区域是硬边界。三条落地约定:
//   1) create() 把 JZWindow::m_hasScreenPos 当初始位置传给 JS(与 Win32 后端同款), 窗口
//      "一次就位", 不会先出现在区域左上角再跳过去;
//   2) 位置/尺寸是两件事: setScreenPos 只管位置, setClientSize 只管尺寸(旧实现里
//      JS 的 fitWindow 会把 left/top 归零, 已经改掉);
//   3) 区域尺寸变化由 JS 的 ResizeObserver -> jzBrowserResize 投递到 worker, 这里补
//      device->resize(物理像素) 再 windowResized(逻辑), 与 Win32 的 WM_SIZE 同款。
//
// ⚠ 桥是否可用只在**主线程**判断(onMainBridgeReady), 不从 worker 发起"就绪询问":
//   桥的可用性是页面 script 顺序决定的静态事实, 而 worker 里永远没有 JZBrowser 全局;
//   从 worker 问一次的写法(旧 jzBrowserMainReady)在主线程执行时还会自我代理成
//   无限递归(Maximum call stack size exceeded)。
#include "JZBrowserWindowBackend.h"

#if defined(__EMSCRIPTEN__)

#include "JZApplication.h"
#include "JZCanvas2DBackend.h"
#include "JZDisplayDevice.h"
#include "JZMainThreadRenderBackend.h"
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

// worker 侧: 同步调到主线程执行 jzBrowserMain*。字符串指针是 char*, worker 阻塞期间
// 主线程读同一线性内存, 安全(与 JZMainThreadRenderBackend 传 canvasId 同款)。
#define JZ_MAIN_CALL(op, h, a0, a1, d0) \
    MAIN_THREAD_EM_ASM({ _jzBrowserMainCall($0, $1, $2, $3, $4); }, (int)(op), (h), (int)(a0), (int)(a1), (double)(d0))
#define JZ_MAIN_DPR()    MAIN_THREAD_EM_ASM_DOUBLE({ return _jzBrowserMainDpr(); })

// 没有"桥就绪吗"这种跨线程询问: 桥在不在是**页面 script 顺序**决定的静态事实
// (两个桥必须写在 wasm 产物之前), worker 跑 main() 时主线程那批同步 script 早已跑完。
// 建窗失败(返回值 0)本身就表达了"桥不可用", 诊断由主线程侧的 console.error 给出。

val bridge()
{
    return val::global("JZBrowser");
}

// 主线程侧: 桥是否可用只在这里判断(worker 里既看不到 JZBrowser, 也不必问)。
// ⚠ 这个判断只能在主线程做, 而且是"本地事实"; 从 worker 发起询问的写法(旧 jzBrowserMainReady)
//   在主线程执行时又会同步调回主线程, 就是无限递归(Maximum call stack size exceeded)。
bool onMainBridgeReady()
{
    val b = val::global("JZBrowser");
    return !b.isUndefined() && !b.isNull();
}

JZBrowserWindowBackend* backendOf(int handle)
{
    auto it = registry().find(handle);
    return (it == registry().end()) ? nullptr : it->second;
}

// ============================================================================
// worker -> 浏览器主线程代理
// 业务线程跑在 worker(PROXY_TO_PTHREAD), 不能碰 DOM/embind val —— 所有 JZBrowser
// 调用都通过下面的 jzBrowserMain* 落到主线程执行(与 JZMainThreadRenderBackend 的
// jzMain* 同款)。这些函数只由 MAIN_THREAD_EM_ASM 从 worker 同步调, 主线程独占。
// 字符串参数用 char*(UTF-8), 在主线程里转 std::string。
// ============================================================================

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

extern "C" {

// 主线程: 像素比 / 建窗。返回值经 MAIN_THREAD_EM_ASM_INT/DOUBLE 带回 worker。
EMSCRIPTEN_KEEPALIVE double jzBrowserMainDpr()
{
    const double d = bridge().call<double>("devicePixelRatio");
    return d > 0.0 ? d : 1.0;
}

// 建窗失败(桥没加载/页面写错顺序)在这里给出一次性诊断, 不再单独做"就绪询问"。
EMSCRIPTEN_KEEPALIVE int jzBrowserMainCreate(int handle, const char* cssId, const char* title,
                                             int w, int h, double scale,
                                             int x, int y, int follow)
{
    if (!onMainBridgeReady()) {
        val console = val::global("console");
        if (!console.isUndefined() && !console.isNull()) {
            console.call<void>("error", std::string(
                "JZBrowser: jz_browser_bridge.js 没加载(bridge 必须写在 wasm 产物之前)"));
        }
        return 0;
    }
    return bridge().call<bool>("createWindow", handle, std::string(cssId ? cssId : ""),
                               std::string(title ? title : ""), w, h, scale,
                               x, y, follow != 0) ? 1 : 0;
}

// 无返回值的统一入口: op = 方法编号, 参数用 int 槽传(字符串另走下面两个专用入口)。
// 这样 worker 只需一个 MAIN_THREAD_EM_ASM 调用点, 不必为每个方法写 EM_ASM 块。
enum JzBrowserMainOp {
    JZ_BM_Destroy = 0, JZ_BM_AttachEvents, JZ_BM_Show, JZ_BM_Hide,
    JZ_BM_SetClientSize, JZ_BM_SetScreenPos, JZ_BM_SetTop, JZ_BM_Activate,
    JZ_BM_ImeAttach, JZ_BM_ImeSetFont, JZ_BM_ImeCancel, JZ_BM_ImeSetEnabled,
    JZ_BM_SetCursor
};

EMSCRIPTEN_KEEPALIVE void jzBrowserMainCall(int op, int handle,
                                            int a0, int a1, double d0)
{
    if (!onMainBridgeReady())
        return;
    switch (op) {
    case JZ_BM_Destroy:      bridge().call<void>("destroyWindow", handle); break;
    case JZ_BM_AttachEvents: bridge().call<void>("attachEvents", handle); break;
    case JZ_BM_Show:         bridge().call<void>("show", handle, true); break;
    case JZ_BM_Hide:         bridge().call<void>("show", handle, false); break;
    case JZ_BM_SetClientSize:bridge().call<void>("setClientSize", handle, a0, a1, d0); break;
    case JZ_BM_SetScreenPos: bridge().call<void>("setScreenPos", handle, a0, a1); break;
    case JZ_BM_SetTop:       bridge().call<void>("setTop", handle, a0 != 0); break;
    case JZ_BM_Activate:     bridge().call<void>("activate", handle); break;
    case JZ_BM_ImeAttach:    bridge().call<void>("imeAttach", handle); break;
    case JZ_BM_ImeSetFont:   bridge().call<void>("imeSetFont", handle, a0); break;
    case JZ_BM_ImeCancel:    bridge().call<void>("imeCancel", handle); break;
    case JZ_BM_ImeSetEnabled:bridge().call<void>("imeSetEnabled", handle, a0 != 0); break;
    case JZ_BM_SetCursor:    bridge().call<void>("setCursor", handle, std::string((const char*)(intptr_t)a0)); break;
    default: break;
    }
}

// 带 std::string 的两个: setTitle / imeSetPosition(后者全是 int, 用通用入口不便, 单列)。
EMSCRIPTEN_KEEPALIVE void jzBrowserMainSetTitle(int handle, const char* title)
{
    if (onMainBridgeReady())
        bridge().call<void>("setTitle", handle, std::string(title ? title : ""));
}

EMSCRIPTEN_KEEPALIVE void jzBrowserMainImeSetPos(int handle, int x, int y, int w, int h)
{
    if (onMainBridgeReady())
        bridge().call<void>("imeSetPosition", handle, x, y, w, h);
}

// 坐标换算: 主线程算好写回 worker 传进来的指针(共享线性内存, 同步调用期间有效)。
EMSCRIPTEN_KEEPALIVE void jzBrowserMainMapPoint(int handle, int x, int y, int toScreen, int* out)
{
    if (!onMainBridgeReady()) { out[0] = x; out[1] = y; return; }
    const char* name = toScreen ? "clientToScreen" : "screenToClient";
    val r = bridge().call<val>(name, handle, x, y);
    if (r.isUndefined() || r.isNull()) { out[0] = x; out[1] = y; return; }
    out[0] = r["x"].as<int>();
    out[1] = r["y"].as<int>();
}

// 抓像素: 主线程拿到 JS 数组, 写进 worker 给的缓冲(容量由调用方按 pw*ph*4 给足)。
EMSCRIPTEN_KEEPALIVE int jzBrowserMainGrab(int handle, uint8_t* dst, int cap)
{
    if (!onMainBridgeReady())
        return 0;
    val px = bridge().call<val>("grabPixels", handle);
    if (px.isUndefined() || px.isNull())
        return 0;
    std::vector<uint8_t> rgba = emscripten::convertJSArrayToNumberVector<uint8_t>(px);
    if ((int)rgba.size() > cap)
        return 0;
    std::memcpy(dst, rgba.data(), rgba.size());
    return (int)rgba.size();
}

} // extern "C"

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

    const int cw = std::max(1, w->width());
    const int ch = std::max(1, w->height());
    const float scale = deviceScale(w);

    m_handle = ++s_nextHandle;
    m_cssId = "jz_canvas_" + std::to_string(m_handle);
    m_title = w->title();
    m_w = cw;
    m_h = ch;
    m_window = w;

    // 初始位置: 与 Win32 后端同款(create 里读 m_hasScreenPos, 一次就位) ——
    // 否则"先 moveScreen 再 show"的窗口会先出现在区域左上角再跳过去。
    // 坐标是**区域坐标**(区域左上角 = 0,0), DOM 侧直接当 left/top 用。
    m_x = w->m_hasScreenPos ? w->m_screenX : 0;
    m_y = w->m_hasScreenPos ? w->m_screenY : 0;

    // 尺寸跟随屏幕区域: 顶层普通窗口, 且宿主没有显式摆过位置(摆过的位置/尺寸归宿主管)。
    // 弹层(有父窗口)不跟 —— 区域只是边界, 不替弹层决定尺寸。
    const bool follow = !w->parentWidget() && !w->m_hasScreenPos
                        && w->windowType() == JZWindow::Normal;

    // 主线程建 DOM canvas(挂进屏幕区域容器); worker 阻塞期间 m_cssId/m_title 的 char* 有效。
    const int ok = MAIN_THREAD_EM_ASM_INT({
        return _jzBrowserMainCreate($0, $1, $2, $3, $4, $5, $6, $7, $8);
    }, m_handle, m_cssId.c_str(), m_title.c_str(), cw, ch, (double)scale,
       m_x, m_y, follow ? 1 : 0);
    if (!ok)
        return false;

    // 渲染: worker 侧装 proxy 后端, 它把 JZLayer 经 MAIN_THREAD_EM_ASM 交给主线程的
    // JZDisplayDevice(JZCanvas2DBackend) 回放 —— DOM/canvas 2D 只在主线程碰。
    JZDisplayDevice* dev = w->device();
    if (!dev) {
        JZ_MAIN_CALL(JZ_BM_Destroy, m_handle, 0, 0, 0);
        return false;
    }
    dev->setScale(scale);
    dev->setRenderBackend(new JZMainThreadRenderBackend(m_cssId));
    dev->init((void*)m_cssId.c_str(),
              (unsigned)std::lround((double)cw * scale),
              (unsigned)std::lround((double)ch * scale));

    m_created = true;
    registry()[m_handle] = this;
    JZ_MAIN_CALL(JZ_BM_AttachEvents, m_handle, 0, 0, 0);
    return true;
}

void JZBrowserWindowBackend::destroy(JZWindow* w)
{
    (void)w;
    if (!m_created)
        return;
    if (m_handle) {
        JZ_MAIN_CALL(JZ_BM_Destroy, m_handle, 0, 0, 0);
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
    JZ_MAIN_CALL(JZ_BM_Show, m_handle, 0, 0, 0);
}

void JZBrowserWindowBackend::hide(JZWindow* w)
{
    (void)w;
    if (!m_created)
        return;
    m_visible = false;
    JZ_MAIN_CALL(JZ_BM_Hide, m_handle, 0, 0, 0);
}

void JZBrowserWindowBackend::setTitle(JZWindow* w, const std::string& title)
{
    (void)w;
    m_title = title;
    if (m_created) {
        MAIN_THREAD_EM_ASM({
            _jzBrowserMainSetTitle($0, $1);
        }, m_handle, m_title.c_str());
    }
}

void JZBrowserWindowBackend::setClientSize(JZWindow* w, int cw, int ch)
{
    if (!m_created || !w || !w->device())
        return;
    m_w = std::max(1, cw);
    m_h = std::max(1, ch);
    const float s = w->device()->scale();
    JZ_MAIN_CALL(JZ_BM_SetClientSize, m_handle, m_w, m_h, (double)s);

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
    JZ_MAIN_CALL(JZ_BM_SetScreenPos, m_handle, x, y, 0);
}

// ==================== 坐标换算 ====================
// 浏览器里"屏幕逻辑坐标"就是视口 CSS 坐标; devicePixelRatio 只影响渲染分辨率,
// 不影响坐标(与框架"坐标恒为逻辑像素"的口径一致)。

JZPoint JZBrowserWindowBackend::clientToScreen(JZWindow* w, const JZPoint& pt) const
{
    (void)w;
    if (!m_created)
        return pt;
    int out[2] = { pt.x(), pt.y() };
    MAIN_THREAD_EM_ASM({
        _jzBrowserMainMapPoint($0, $1, $2, 1, $3);
    }, m_handle, pt.x(), pt.y(), out);
    return JZPoint(out[0], out[1]);
}

JZPoint JZBrowserWindowBackend::screenToClient(JZWindow* w, const JZPoint& pt) const
{
    (void)w;
    if (!m_created)
        return pt;
    int out[2] = { pt.x(), pt.y() };
    MAIN_THREAD_EM_ASM({
        _jzBrowserMainMapPoint($0, $1, $2, 0, $3);
    }, m_handle, pt.x(), pt.y(), out);
    return JZPoint(out[0], out[1]);
}

float JZBrowserWindowBackend::deviceScale(JZWindow* w) const
{
    (void)w;
    return (float)JZ_MAIN_DPR();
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
    if (m_created)
        JZ_MAIN_CALL(JZ_BM_SetTop, m_handle, on ? 1 : 0, 0, 0);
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
    if (!m_created)
        return;
    // 只把焦点交给 textarea; "窗口获得焦点"由 JS 的 focus 事件回流(setWindowFocus)
    JZ_MAIN_CALL(JZ_BM_Activate, m_handle, 0, 0, 0);
}

void JZBrowserWindowBackend::updateCursor(JZWindow* w)
{
    if (!m_created || !w)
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

    const std::string cursor = cssCursorName(target->cursor().shape());
    MAIN_THREAD_EM_ASM({
        _jzBrowserMainCall($0, $1, $2, 0, 0);   // JZ_BM_SetCursor, a0 = char* 指针
    }, (int)JZ_BM_SetCursor, m_handle, (int)(intptr_t)cursor.c_str());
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
    if (!m_created)
        return JZImage();

    // canvas 的像素是物理像素(CSS 尺寸 × dpr); grabClient 的契约是客户区一帧。
    const int pw = (int)std::lround((double)m_w * deviceScale(w));
    const int ph = (int)std::lround((double)m_h * deviceScale(w));
    const size_t cap = (size_t)pw * ph * 4;
    std::vector<uint8_t> rgba(cap);
    const int got = MAIN_THREAD_EM_ASM_INT({
        return _jzBrowserMainGrab($0, $1, $2);
    }, m_handle, rgba.data(), (int)cap);
    if (got < (int)cap)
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
    if (!m_created)
        return;
    JZ_MAIN_CALL(JZ_BM_ImeAttach, m_handle, 0, 0, 0);
}

void JZBrowserWindowBackend::imePrepare(JZWindow* w, int fontPixelSize)
{
    (void)w;
    if (!m_created)
        return;
    // 字号决定 textarea 的 caret 高度 -> 浏览器据此拉开候选窗与输入行的间距
    JZ_MAIN_CALL(JZ_BM_ImeSetFont, m_handle, fontPixelSize, 0, 0);
}

void JZBrowserWindowBackend::imeCancel(JZWindow* w)
{
    (void)w;
    if (!m_created)
        return;
    JZ_MAIN_CALL(JZ_BM_ImeCancel, m_handle, 0, 0, 0);
}

void JZBrowserWindowBackend::imeUpdateUi(JZWindow* w, bool show)
{
    (void)w;
    if (!m_created)
        return;
    m_imeEnabled = show;
    // show=false: 焦点不接受输入法(焦点在按钮/列表上)。浏览器无法"关掉输入法",
    // 但可以把代理 textarea 挪出视口 -> 候选窗跟着落到屏幕外, 键盘事件仍不丢。
    JZ_MAIN_CALL(JZ_BM_ImeSetEnabled, m_handle, show ? 1 : 0, 0, 0);
}

void JZBrowserWindowBackend::imeSetPosition(JZWindow* w, const JZRect& lineRect,
                                            const JZPoint& candPos)
{
    (void)w;
    (void)candPos;   // 浏览器按 textarea 的 caret 自己摆候选窗, 只需要"输入行"这块矩形
    if (!m_created)
        return;
    // lineRect 是**屏幕逻辑坐标**(JZAbstractTextEdit::imeWindowRect 给的),
    // 在浏览器里就是视口 CSS 坐标 -> textarea 用 position:fixed 直接照搬。
    MAIN_THREAD_EM_ASM({
        _jzBrowserMainImeSetPos($0, $1, $2, $3, $4);
    }, m_handle, lineRect.left(), lineRect.top(), lineRect.width(), lineRect.height());
}

// ==================== 重绘调度 ====================
// 本后端不维护脏区: 基类 onInvalidate -> jzSchedulePaintOnMainThread()(wasm 版在
// JZCore/JZWebThread.cpp) 把脏区投给 worker 的 JZWebThread; dealPaint 里 doPaint
// 收集 JZLayer, 由 JZMainThreadRenderBackend 交给主线程回放。canvas 没有交换链要提交。

// ==================== JS 回调入口 ====================
// 这些函数由浏览器**主线程**上的 DOM 事件调用, 窗口对象住在 worker —— 一律
// postEvent 投递到业务线程(与 Android 的 JNI nativeTouch/nativeKey 同构),
// 主线程绝不直接碰 JZWindow/控件树。
// ⚠ 返回值: 双线程后无法同步拿到"控件是否处理", 统一返回 1(已接收); JS 侧
//   的 preventDefault 判定需后续改成异步回传/由控件自己处理, 见 jz_browser_bridge.js。

// 主线程 -> worker: 投递事件到窗口所在线程。事件对象由 JZThread 队列接管释放。
template<class Event>
static int postWindowEvent(int handle, const Event& ev)
{
    JZBrowserWindowBackend* b = backendOf(handle);
    if (!b || !b->window() || !jzApp)
        return 0;
    jzApp->postEvent(b->window(), new Event(ev));
    return 1;
}

extern "C" {

EMSCRIPTEN_KEEPALIVE int jzBrowserMouse(int handle, int type, int button,
                                        int gx, int gy, int lx, int ly,
                                        int wheel, int mods)
{
    JZMouseEvent::MouseType mt;
    switch (type) {
    case 0:  mt = JZMouseEvent::Press;   break;
    case 1:  mt = JZMouseEvent::Release; break;
    case 2:  mt = JZMouseEvent::Move;    break;
    case 3:  mt = JZMouseEvent::Wheel;   break;
    default: return 0;
    }
    JZBrowserWindowBackend* b = backendOf(handle);
    if (!b || !b->window())
        return 0;
    JZWindow* w = b->window();
    // 位置记录 + 事件投递都放到 worker 做(主线程不碰后端状态)。
    runOnObject(w, [b, w, mt, button, gx, gy, lx, ly, wheel, mods]() {
        b->setLastMousePos(JZPoint(lx, ly));
        JZMouseEvent ev(mt, toButton(button), JZPoint(gx, gy), JZPoint(lx, ly),
                        wheel, (uint32_t)mods);
        w->onWindowProcess(&ev);
    });
    return 1;
}

EMSCRIPTEN_KEEPALIVE int jzBrowserKey(int handle, unsigned key, int mods,
                                      int press, int repeat)
{
    // key 由 JS 直接给 DOM 的 keyCode —— 数值与 Win32 VK_* 一致(见 JZKeyEvent.h)
    JZKeyEvent ev((uint32_t)key, (uint32_t)mods, std::string(), repeat != 0);
    if (!press)
        ev.setPress(false);
    return postWindowEvent(handle, ev);
}

EMSCRIPTEN_KEEPALIVE int jzBrowserText(int handle, const char* utf8)
{
    if (!utf8 || !*utf8)
        return 0;
    // 直接键入的字符(含粘贴): 与 Windows 的 WM_CHAR 同形 —— JZKeyEvent, text 非空
    JZKeyEvent ev(0, JZKeyEvent::NoModifier, std::string(utf8), false);
    return postWindowEvent(handle, ev);
}

EMSCRIPTEN_KEEPALIVE int jzBrowserIme(int handle, int flags, const char* comp,
                                      const char* result, int cursor)
{
    JZImeEvent ev(flags);
    if (comp)
        ev.setCompString(comp);
    if (result)
        ev.setResultString(result);
    if (cursor >= 0 && ev.hasFlag(JZImeEvent::CursorPos))
        ev.setCompCursor(cursor);
    return postWindowEvent(handle, ev);
}

// 焦点/resize 没有现成 JZEvent 类型, 用 runOnObject 投到窗口所在线程执行。
EMSCRIPTEN_KEEPALIVE int jzBrowserFocus(int handle, int got)
{
    JZBrowserWindowBackend* b = backendOf(handle);
    if (!b || !b->window())
        return 0;
    JZWindow* w = b->window();
    runOnObject(w, [w, got]() { w->setWindowFocus(got != 0); });
    return 1;
}

// 屏幕区域尺寸变化(JS 已把 canvas.width/height 改成新值) -> 同步到框架。
// 与 Win32 的 WM_SIZE 同款: 先按物理像素重建渲染目标, 再改逻辑尺寸 + 重绘。
EMSCRIPTEN_KEEPALIVE int jzBrowserResize(int handle, int cw, int ch)
{
    JZBrowserWindowBackend* b = backendOf(handle);
    if (!b || !b->window())
        return 0;
    JZWindow* w = b->window();
    runOnObject(w, [handle, w, cw, ch]() {
        if (JZDisplayDevice* dev = w->device()) {
            const float s = dev->scale() > 0.0f ? dev->scale() : 1.0f;
            dev->resize((int)std::lround((double)cw * s), (int)std::lround((double)ch * s));
        }
        // 后端缓存尺寸(containsScreenPoint/grabClient 用); 按句柄重查, 避免捕获已析构的后端
        if (JZBrowserWindowBackend* self = backendOf(handle))
            self->syncClientSize(cw, ch);
        w->windowResized(cw, ch);
    });
    return 1;
}

// ⚠ 没有"每帧驱动"入口: 业务循环在 worker 的 JZWebThread::run() 里自身阻塞推进,
//   JS 主线程只做 DOM 事件转发(投递到 worker) + Canvas 回放。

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
