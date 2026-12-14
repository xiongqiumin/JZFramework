// ==================== Android 窗口后端 ====================
//
// 与 browser/JZBrowserWindowBackend.cpp 同构: 平台专属实现放在 android/ 子目录,
// CMake 只在 ANDROID 分支把这些文件编进 JZWidget。
// 状态: 已在 Android 构建(NDK)里验证过; 本机 鏈満 Android SDK 鐜 只有 SDK(打包/签名/adb), 没有 NDK —— 改这里需在带 NDK 的环境复核。
#include "JZAndroidWindowBackend.h"

#include <algorithm>
#include <map>

#include "JZAndroidJni.h"
#include "JZAndroidMainThreadRenderBackend.h"

// jzAndroidWindow* / jzAndroidCanvas* 都声明在 JZAndroidJni 命名空间里。
using namespace JZAndroidJni;
#include "JZDisplayDevice.h"
#include "JZWindow.h"

namespace {

int s_nextHandle = 0;

// handle -> 后端(与 JZBrowserWindowBackend::registry() 同款)。
std::map<int, JZAndroidWindowBackend*>& registry()
{
    static std::map<int, JZAndroidWindowBackend*> m;
    return m;
}

// 窗口类型号(对齐 JZWindow::WindowType 与 Java 侧 windowType 参数)。
int windowTypeOf(JZWindow* w)
{
    return w ? (int)w->windowType() : 0;   // Normal=0 / Popup=1 / Modal=2
}

} // namespace

JZAndroidWindowBackend* jzAndroidBackendOf(int handle)
{
    auto it = registry().find(handle);
    return it == registry().end() ? nullptr : it->second;
}

JZAndroidWindowBackend::JZAndroidWindowBackend() = default;
JZAndroidWindowBackend::~JZAndroidWindowBackend()
{
    if (m_handle)
        registry().erase(m_handle);
}

bool JZAndroidWindowBackend::create(JZWindow* w)
{
    if (!w || m_created)
        return m_created;
    const int cw = std::max(1, w->width());
    const int ch = std::max(1, w->height());
    const float scale = deviceScale(w);

    m_handle = ++s_nextHandle;
    m_w = cw;
    m_h = ch;
    m_window = w;

    // 初始位置: 读 JZWindow 里 moveScreen 记下的屏幕坐标(与 Win32/wasm 后端同款)。
    // 不读的话"先 moveScreen 再 show"的窗口(下拉框/上下文菜单都是这个用法)会先在
    // (0,0) 出现, 之后再没人纠正 —— Java 侧的 setWindowPos 只有 moveScreen 会触发。
    m_x = w->m_hasScreenPos ? w->m_screenX : 0;
    m_y = w->m_hasScreenPos ? w->m_screenY : 0;

    // 通知 Java 建一只 JZSurfaceView(按 windowType 定 z-order 层带, 并一次就位)。
    // create 在业务线程发生(JZWindow::showEvent), 用 env() attach 取 JNIEnv。
    JNIEnv* e = JZAndroidJni::env();
    if (!e)
        return false;
    jzAndroidWindowCreate(e, m_handle, windowTypeOf(w), m_x, m_y, cw, ch);

    // 业务线程 device 装 proxy 后端: doPaint -> proxy -> UI 线程回放。
    JZDisplayDevice* dev = w->device();
    if (!dev)
        return false;
    dev->setScale(scale);
    auto* proxy = new JZAndroidMainThreadRenderBackend();
    proxy->setHandle(m_handle);   // 回放时按这个 handle 找 Surface
    dev->setRenderBackend(proxy);
    dev->init(nullptr, (unsigned)std::lround(cw * scale), (unsigned)std::lround(ch * scale));

    m_created = true;
    registry()[m_handle] = this;
    return m_created;
}

void JZAndroidWindowBackend::destroy(JZWindow*)
{
    if (!m_created)
        return;
    JNIEnv* e = JZAndroidJni::env();
    if (e)
        jzAndroidWindowDestroy(e, m_handle);
    registry().erase(m_handle);
    m_created = false;
    m_handle = 0;
    m_window = nullptr;
}

void JZAndroidWindowBackend::onPlatformDestroyed(JZWindow*) { m_created = false; }
bool JZAndroidWindowBackend::isCreated() const { return m_created; }
void* JZAndroidWindowBackend::handle() const { return m_created ? (void*)(intptr_t)m_handle : nullptr; }

void JZAndroidWindowBackend::show(JZWindow*)
{
    if (!m_created) return;
    if (JNIEnv* e = JZAndroidJni::env())
        jzAndroidWindowShow(e, m_handle, true);
}
void JZAndroidWindowBackend::hide(JZWindow*)
{
    if (!m_created) return;
    if (JNIEnv* e = JZAndroidJni::env())
        jzAndroidWindowShow(e, m_handle, false);
}
void JZAndroidWindowBackend::setTitle(JZWindow*, const std::string&) {}

void JZAndroidWindowBackend::setClientSize(JZWindow* w, int cw, int ch)
{
    if (!m_created) return;
    m_w = cw;
    m_h = ch;
    JNIEnv* e = JZAndroidJni::env();
    if (e)
        jzAndroidWindowSetSize(e, m_handle, cw, ch);
    if (w && w->device())
        w->device()->resize(cw, ch);
    if (w) w->update();
}

void JZAndroidWindowBackend::setScreenPos(JZWindow*, int x, int y)
{
    m_x = x;
    m_y = y;
    if (!m_created) return;
    if (JNIEnv* e = JZAndroidJni::env())
        jzAndroidWindowSetPos(e, m_handle, x, y);
}

JZPoint JZAndroidWindowBackend::clientToScreen(JZWindow*, const JZPoint& pt) const
{
    return JZPoint(pt.x() + m_x, pt.y() + m_y);
}
JZPoint JZAndroidWindowBackend::screenToClient(JZWindow*, const JZPoint& pt) const
{
    return JZPoint(pt.x() - m_x, pt.y() - m_y);
}
float JZAndroidWindowBackend::deviceScale(JZWindow*) const { return 1.0f; }
bool JZAndroidWindowBackend::containsScreenPoint(JZWindow*, int x, int y) const
{
    return x >= m_x && x < m_x + m_w && y >= m_y && y < m_y + m_h;
}

void JZAndroidWindowBackend::setTop(JZWindow*, bool on)
{
    if (!m_created) return;
    if (JNIEnv* e = JZAndroidJni::env())
        jzAndroidWindowSetTop(e, m_handle, on);
}
void JZAndroidWindowBackend::showMinimized(JZWindow*) {}
void JZAndroidWindowBackend::showMaximized(JZWindow*) {}
void JZAndroidWindowBackend::showNormal(JZWindow*) {}

// 激活 = 抬到最上 + 把键盘焦点交给这只 View(Java 侧 activate)。
// 焦点回流由 JZSurfaceView.onFocusChanged -> nativeWindowFocus -> JZWindow::setWindowFocus
// 完成(等价 Win32 的 WM_SETFOCUS), 于是 isActiveWindow()/activeWindow() 才有真值。
void JZAndroidWindowBackend::activate(JZWindow*)
{
    if (!m_created) return;
    if (JNIEnv* e = JZAndroidJni::env())
        jzAndroidWindowActivate(e, m_handle);
}
void JZAndroidWindowBackend::updateCursor(JZWindow*) {}
void JZAndroidWindowBackend::setCapture(JZWindow*, bool) {}

// 模态非阻塞(对齐 wasm): Android 的 UI 线程不能被挡住(Choreographer 要继续回放),
// 业务线程在 exec() 里靠 JZWindow 的输入 gate + 状态机等待 dialog hide。
int JZAndroidWindowBackend::execModal(JZWindow*, bool) { return 0; }
JZImage JZAndroidWindowBackend::grabClient(JZWindow*) { return JZImage(); }

void JZAndroidWindowBackend::imeAssociate(JZWindow*) {}
void JZAndroidWindowBackend::imePrepare(JZWindow*, int) {}
void JZAndroidWindowBackend::imeCancel(JZWindow*) {}
void JZAndroidWindowBackend::imeUpdateUi(JZWindow*, bool) {}
void JZAndroidWindowBackend::imeSetPosition(JZWindow*, const JZRect&, const JZPoint&) {}

// ==================== 默认后端工厂 (Android 版) ====================
JZWindowBackend* jzCreateDefaultWindowBackend()
{
    return new JZAndroidWindowBackend();
}

