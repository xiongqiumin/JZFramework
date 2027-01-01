// ==================== Linux / headless 窗口后端 ====================
// 见 JZLinuxWindowBackend.h 的说明。每个动作与 JZWin32WindowBackend 一一对应,
// 只是落到"CPU 离屏帧缓冲"而不是 Win32:
//   create -> device()->initOffscreen(物理尺寸)   (而不是 CreateWindowExW)
//   show   -> doPaint(rect()) 出首帧              (而不是 ShowWindow)
//   取帧   -> device()->snapshot(img)             (而不是抓屏)
//   输入法/光标/抓取/模态/拖放 -> 没有原生窗口可挂 (空实现)
#include "JZLinuxWindowBackend.h"

#include <algorithm>

#include "JZDisplayDevice.h"
#include "JZWindow.h"
#include "JZScreen.h"
#include "JZThread.h"      // runOnObject: 把脏区投到窗口自己的线程; execModal 自泵事件
#include "JZEventLoop.h"   // JZEventLoop (friend JZThread): execModal 的模态循环
#include "JZTimer.h"       // 模态循环的隐藏轮询/30s 兜底定时器
#include "JZApplication.h" // jzApp / currentThread (execModal 的模态循环)

JZLinuxWindowBackend::JZLinuxWindowBackend() = default;

JZLinuxWindowBackend::~JZLinuxWindowBackend() = default;

// 句柄 = 后端对象自己: "平台窗口建了没有"由它回答 (非空 = 已建)。
void* JZLinuxWindowBackend::handle() const
{
    return m_created ? (void*)this : nullptr;
}

bool JZLinuxWindowBackend::create(JZWindow* w)
{
    if (!w || !w->device())
        return false;
    if (m_created)
        return true;

    // 渲染缩放: 默认 1 (headless 没有系统 DPI; 虚拟屏 DPI 可经 JZ_SCREEN_DPI 配)。
    // ⚠ 与 Win32 同款: 已显式 setDeviceScale 过 (m_scaleExplicit) 就保留那种缩放,
    //   create 不能把它覆盖成 1 —— 否则弹层跟随 owner 缩放的显式设置会丢。
    if (!w->m_scaleExplicit)
        w->device()->setScale(deviceScale(w));
    const float s = w->device()->scale() > 0.0f ? w->device()->scale() : 1.0f;

    // 离屏帧缓冲尺寸 = **物理**像素 (= 逻辑尺寸 * scale), 与真窗口后端
    // (init(hwnd, cw*scale, ch*scale)) 同一口径。
    const int cw = w->width() > 0 ? w->width() : 320;
    const int ch = w->height() > 0 ? w->height() : 240;
    w->device()->initOffscreen((int)(cw * s + 0.5f), (int)(ch * s + 0.5f));

    // 初始位置: 读 JZWindow 里 moveScreen 记下的屏幕坐标 (与 Android/wasm 后端同款),
    // 否则"先 moveScreen 再 show"的弹层会落在 (0,0)。
    m_x = w->m_hasScreenPos ? w->m_screenX : 0;
    m_y = w->m_hasScreenPos ? w->m_screenY : 0;
    m_window = w;
    m_created = true;
    return true;
}

void JZLinuxWindowBackend::destroy(JZWindow* w)
{
    // 契约与 JZVirtualWindowBackend::destroy / WM_DESTROY 一致: 平台窗口没了必须通知
    // 框架 (nativeDestroyed -> m_windowCreated=false + onPlatformDestroyed), 否则
    // close() 之后再 show() 会因 m_windowCreated 仍为真而不重新 createWindow()。
    // close() 路径先调 destroy 再... 这里直接通知一次 (onPlatformDestroyed 只清本后端状态)。
    const bool wasCreated = m_created;
    m_created = false;
    m_window = nullptr;
    if (wasCreated && w)
        w->nativeDestroyed();
}

void JZLinuxWindowBackend::onPlatformDestroyed(JZWindow* w)
{
    (void)w;
    m_created = false;
}

bool JZLinuxWindowBackend::isCreated() const
{
    return m_created;
}

// 显示 = 出首帧。headless 没有"上屏", 帧就在帧缓冲里, grab()/AI 截图随时可读。
void JZLinuxWindowBackend::show(JZWindow* w)
{
    if (!m_created || !w)
        return;
    w->doPaint(w->rect());
}

void JZLinuxWindowBackend::hide(JZWindow* w)
{
    (void)w;   // headless: 隐藏不擦帧缓冲 (与真窗口的"留着最后画面"一致)
}

void JZLinuxWindowBackend::setTitle(JZWindow*, const std::string&)
{
    // headless: 标题只存在于 JZWindow::title() (没有标题栏可刷)
}

void JZLinuxWindowBackend::setClientSize(JZWindow* w, int cw, int ch)
{
    if (!m_created || !w || !w->device())
        return;
    // 客户区逻辑尺寸变了: 重建帧缓冲 (物理 = 逻辑 * scale)。
    const float s = w->device()->scale() > 0.0f ? w->device()->scale() : 1.0f;
    w->device()->resize((int)(cw * s + 0.5f), (int)(ch * s + 0.5f));
    // 与 JZVirtualWindowBackend::setClientSize 同款: 立即重画一帧。
    // 只 update() 的话事件进队列 (postEvent), 同步调用 resize() 之后立刻 grab()/render()
    // 读到的还是 resize 前/全黑的缓冲 (实测 painted=0)。
    w->doPaint(w->rect());
}

void JZLinuxWindowBackend::setScreenPos(JZWindow* w, int x, int y)
{
    m_x = x;
    m_y = y;
    (void)w;
}

// 坐标恒等加窗口位置: headless 的"屏幕"就是各窗口自己的客户区拼出来的虚拟桌面。
JZPoint JZLinuxWindowBackend::clientToScreen(JZWindow*, const JZPoint& pt) const
{
    return JZPoint(pt.x() + m_x, pt.y() + m_y);
}

JZPoint JZLinuxWindowBackend::screenToClient(JZWindow*, const JZPoint& pt) const
{
    return JZPoint(pt.x() - m_x, pt.y() - m_y);
}

// 本窗口的渲染缩放 = 虚拟屏的 devicePixelRatio (JZ_SCREEN_DPI / 96, 默认 1)。
// 与真窗口问系统 DPI、虚拟窗口问所在桌面缩放同一层语义。
float JZLinuxWindowBackend::deviceScale(JZWindow*) const
{
    return JZScreen::primaryScreen().devicePixelRatio();
}

bool JZLinuxWindowBackend::containsScreenPoint(JZWindow* w, int x, int y) const
{
    if (!w)
        return false;
    return x >= m_x && x < m_x + w->width() && y >= m_y && y < m_y + w->height();
}

// ---- 窗口状态: headless 全是"记下意图" ----
void JZLinuxWindowBackend::setTop(JZWindow*, bool) {}
void JZLinuxWindowBackend::showMinimized(JZWindow*) {}
void JZLinuxWindowBackend::showMaximized(JZWindow*) {}
void JZLinuxWindowBackend::showNormal(JZWindow*) {}
void JZLinuxWindowBackend::activate(JZWindow*) {}
void JZLinuxWindowBackend::updateCursor(JZWindow*) {}
void JZLinuxWindowBackend::setCapture(JZWindow*, bool) {}

// 模态循环: 泵事件/定时器/脏区绘制, 直到弹层窗口隐藏 (与 JZWin32Thread::execModal 同语义)。
// ⚠ 不能直接返回 0 —— JZMenu::exec 等嵌套模态里"模拟点击"的定时器要靠这里泵出来;
//   非阻塞返回会让 clickLater 的定时器落到外层 app.exec 循环, exec 已经先返回了。
//   headless 没有平台消息循环, 借一个 JZEventLoop 跑 processEvents+waitEvents 循环
//   (JZEventLoop 是 JZThread 的 friend, 能调到 protected 的 processEvents/waitEvents)。
// ⚠ 轮询定时器必须是**周期**定时器 (old 用 singleShot(30) 只查一次: 30ms 后弹层还开着
//   就再也不查, 只能等 30s 兜底才退出 -> test_menu_exec 卡死)。定时器用栈上 JZTimer,
//   函数返回时析构自动 stop, 不会留下悬垂 lambda 在事件循环里。
int JZLinuxWindowBackend::execModal(JZWindow* w, bool)
{
    if (!w || !jzApp)
        return 0;
    if (!w->isVisible())
        return 0;
    JZEventLoop loop;
    // 每 30ms 看一次弹层是否已隐藏 (Esc/点外/选中项/看门狗都会 hidePopup)。
    JZTimer poll;
    poll.setSingleShot(false);
    connect(&poll.sigTimeout, [w, &loop]() {
        if (!w->isVisible())
            loop.quit();
    });
    poll.start(30);
    // 30s 兜底 (没人关也不至于永久挂起)
    JZTimer guard;
    guard.setSingleShot(true);
    connect(&guard.sigTimeout, [&loop]() { loop.quit(); });
    guard.start(30000);
    loop.exec();
    return 0;
}

// 客户区一帧: 读自己窗口的帧缓冲 (snapshot 反预乘成 RGBA8888)。
// ⚠ 帧缓冲的主人是**窗口自己的线程** —— grab() 若发生在别的线程上, 读到的是
//   上一帧; 与真窗口"抓屏总归是最新合成结果"的差别仅此而已, headless 可接受。
JZImage JZLinuxWindowBackend::grabClient(JZWindow* w)
{
    if (!m_created || !w || !w->device())
        return JZImage();
    JZImage img;
    if (!w->device()->snapshot(img))
        return JZImage();
    return img;
}

// 脏区 -> runOnObject 排到**窗口所属线程**画 (参考 JZVirtualWindowBackend::onInvalidate):
// 帧缓冲的主人只有一个线程, 谁也不该在事件派发栈里替它画。headless 没有独立的
// 消息循环线程 —— 窗口线程就是跑 JZWindow 的那个线程, 它的事件循环 (processEvents)
// 每轮会把 runOnObject 排来的 lambda 执行掉, 于是 doPaint 发生在正确线程上。
void JZLinuxWindowBackend::onInvalidate(JZWindow* w, const JZRect& rc)
{
    if (!w)
        return;
    runOnObject(w, [w, rc] { w->doPaint(rc); });
}

void JZLinuxWindowBackend::wakeUp(JZWindow* w)
{
    // 没有阻塞中的模态循环可踢 (execModal 非阻塞); 事件循环若阻塞在 waitEvents,
    // runOnObject 本身就会唤醒它 —— 无事可做。
    (void)w;
}

// ==================== 默认后端工厂 (Linux 版) ====================
// 与 windows/JZWin32WindowBackend.cpp 里的同名函数互斥 (CMake 按平台二选一)。
JZWindowBackend* jzCreateDefaultWindowBackend()
{
    return new JZLinuxWindowBackend();
}

// ==================== Linux 侧缺口入口 ====================
// 1) jzRenderLayerToImage: 与 windows/JZD2DBackend.cpp 同签名, 用软件后端离屏合成。
//    线程级复用一个 JZSoftwareBackend; renderToImage 内部会按 image 尺寸准备目标。
#include "JZSoftwareBackend.h"
#include "JZImage.h"
#include "JZRenderBackend.h"

bool jzRenderLayerToImage(JZImage &image, JZLayer *layer, float scale)
{
    if (image.isNull() || !layer)
        return false;
    const int w = image.width();
    const int h = image.height();
    if (w <= 0 || h <= 0)
        return false;

    // 与 D2D 的 jzRenderLayerToImage 同款: 线程级缓存一个离屏后端 (同尺寸复用,
    // 不每帧 alloc/free 帧缓冲与字体引擎引用); 嵌套合成 (busy) 时另开一次性后端。
    struct OffscreenCache
    {
        JZSoftwareBackend backend;
        int w = 0;
        int h = 0;
        bool busy = false;
    };
    thread_local OffscreenCache cache;
    if (cache.busy) {
        JZSoftwareBackend tmp;
        if (!tmp.init(nullptr, nullptr, (unsigned)w, (unsigned)h))
            return false;
        return tmp.renderToImage(image, layer, scale);
    }
    if (cache.w != w || cache.h != h) {
        if (!cache.backend.init(nullptr, nullptr, (unsigned)w, (unsigned)h))
            return false;
        cache.w = w;
        cache.h = h;
    }
    cache.busy = true;
    const bool ok = cache.backend.renderToImage(image, layer, scale);
    cache.busy = false;
    return ok;
}

// 2) jzSchedulePaintOnMainThread: Linux 没有 Win32 消息循环/线程包装 ——
//    交给 runOnObject 排到窗口所属线程画 (JZLinuxWindowBackend 自己已覆写 onInvalidate,
//    这里给基类 JZWindowBackend::onInvalidate 的默认实现兜底链接)。
void jzSchedulePaintOnMainThread(JZWindow* w, const JZRect& rc)
{
    if (!w)
        return;
    runOnObject(w, [w, rc] { w->doPaint(rc); });
}