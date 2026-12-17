// ==================== Android JNI: Java -> C++ 入口 + 渲染同步 ====================
//
// 对称 browser/jz_browser_bridge.js 的"JS 调 C++"方向。多窗口按 handle 路由:
//   · Java 每只 JZSurfaceView 带 handle, 输入/lifecycle native 方法都带 handle;
//   · C++ 用 jzAndroidBackendOf(handle) 找后端 -> 找窗口 -> 投递事件。
//
// 线程模型(与 wasm -pthread 同构):
//   · UI 线程(Choreographer) -> nativeFrame(): 只回放业务线程产出的 JZLayer;
//   · 业务线程(JZAndroidThread)自泵 processEvents + dealPaint, render 时同步等 UI 回放。
//
// 状态: 已在 Android 构建(NDK)里验证过; 本机 鏈満 Android SDK 鐜 只有 SDK(打包/签名/adb), 没有 NDK —— 改这里需在带 NDK 的环境复核。
#include "JZAndroidJni.h"
#include "JZAndroidRenderSync.h"

// 桥函数(含 extern "C" 的那些)声明在 JZAndroidJni 命名空间内, 本文件按非限定名调用。
using namespace JZAndroidJni;

#include <condition_variable>
#include <mutex>

#include "JZAndroidRenderBackend.h"
#include "JZAndroidWindowBackend.h"
#include "JZAndroidThread.h"
#include "JZApplication.h"
#include "JZDebug.h"
#include "JZKeyEvent.h"
#include "JZMouseEvent.h"
#include "JZThread.h"     // runOnObject: 把"激活/焦点回流"投到窗口自己的线程
#include "JZWindow.h"

namespace {

std::mutex g_renderMutex;
std::condition_variable g_renderCv;

// 待回放的一帧: 业务线程提交, UI 线程取走; 仅在 g_renderMutex 下访问。
int     s_pendingHandle = 0;
JZLayer* s_pendingLayer = nullptr;
bool    s_frameDone = false;
float   s_density = 1.0f;

JZWindow* windowOf(int handle)
{
    auto* backend = jzAndroidBackendOf(handle);
    return backend ? backend->window() : nullptr;
}

// UI 线程 -> 业务线程: postEvent 跨线程投递, 生命周期由 JZThread 事件队列接管。
template<class Event>
void postToLogic(JZWindow* w, const Event& ev)
{
    if (w && jzApp)
        jzApp->postEvent(w, new Event(ev));
}

} // namespace

// ==================== 渲染同步 (JZAndroidRenderSync.h) ====================
void jzAndroidSubmitFrame(int handle, JZLayer* layer)
{
    if (!layer)
        return;
    {
        std::unique_lock<std::mutex> lock(g_renderMutex);
        s_pendingHandle = handle;
        s_pendingLayer = layer;
        s_frameDone = false;
    }
    g_renderCv.notify_all();

    std::unique_lock<std::mutex> lock(g_renderMutex);
    g_renderCv.wait(lock, []{ return s_frameDone; });
}

void jzAndroidReplayOnUiThread(void* env, int handle, JZLayer* layer)
{
    if (!layer)
        return;
    jzAndroidRenderLayer(static_cast<JNIEnv*>(env), handle, layer);
}

// ==================== JNI_OnLoad ====================
extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*)
{
    JZAndroidJni::g_vm = vm;
    JNIEnv* e = nullptr;
    if (vm->GetEnv((void**)&e, JNI_VERSION_1_6) != JNI_OK)
        return JNI_ERR;
    if (!JZAndroidJni::initBridge(e))
        jzWarning() << "JNI_OnLoad: JZCanvas2D / JZActivity 桥初始化失败";
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT void JNICALL JNI_OnUnload(JavaVM*, void*)
{
    JZAndroidJni::g_vm = nullptr;
}

// ==================== 应用生命周期 ====================
extern "C" JNIEXPORT jboolean JNICALL
Java_com_jz_framework_JZNative_nativeInit(JNIEnv*, jclass, jfloat density)
{
    s_density = density > 0 ? density : 1.0f;
    if (!jzApp) {
        // JZApplication 构造把 m_mainThread 设为 JZAndroidThread, 构造里 attach 到
        // 当前(UI)线程 —— 这里 detach + start, 让业务线程在自己的 std::thread 跑。
        new JZApplication();
        auto* logic = dynamic_cast<JZAndroidThread*>(jzApp->mainThread());
        if (!logic) {
            jzWarning() << "Android: JZApplication 主线程不是 JZAndroidThread";
            return JNI_FALSE;
        }
        logic->detachStdThread();
        logic->start();
    }
    return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_jz_framework_JZNative_nativeShutdown(JNIEnv*, jclass)
{
    {
        std::unique_lock<std::mutex> lock(g_renderMutex);
        s_pendingLayer = nullptr;
        s_frameDone = true;
    }
    g_renderCv.notify_all();
    if (jzApp) {
        delete jzApp;   // 清理顶层窗口 / 线程 / 后端
        jzApp = nullptr;
    }
}

// ==================== 前后台: Activity.onPause/onResume ====================
// 从 UI 线程进来, 只改 jzApp 的原子标志 + emit; 信号按 AutoConnection 投递到各槽
// 所在线程, 不在这里直接停 timer (业务侧订阅 sigSuspended/sigResumed 自行处理)。
extern "C" JNIEXPORT void JNICALL
Java_com_jz_framework_JZNative_nativePause(JNIEnv*, jclass)
{
    if (jzApp)
        jzApp->notifySuspended();
}

extern "C" JNIEXPORT void JNICALL
Java_com_jz_framework_JZNative_nativeResume(JNIEnv*, jclass)
{
    if (jzApp)
        jzApp->notifyResumed();
}

// ==================== 每帧: UI 线程回放 ====================
extern "C" JNIEXPORT void JNICALL
Java_com_jz_framework_JZNative_nativeFrame(JNIEnv* e, jclass, jlong)
{
    int handle = 0;
    JZLayer* layer = nullptr;
    {
        std::unique_lock<std::mutex> lock(g_renderMutex);
        handle = s_pendingHandle;
        layer = s_pendingLayer;
        s_pendingLayer = nullptr;
        s_pendingHandle = 0;
    }
    if (layer) {
        jzAndroidReplayOnUiThread(e, handle, layer);
        {
            std::unique_lock<std::mutex> lock(g_renderMutex);
            s_frameDone = true;
        }
        g_renderCv.notify_all();
    }
}

// ==================== 窗口生命周期 (Java -> C++ 登记 surface, 窗口本体由 C++ create) ====================
extern "C" JNIEXPORT void JNICALL
Java_com_jz_framework_JZNative_nativeWindowSurfaceCreated(JNIEnv* e, jclass,
                                                           jint handle, jobject surface, jint, jint)
{
    // 回放时 C++ 传 nullptr canvas, Java JZCanvas2D 从这只 Surface lock/unlock。
    jzAndroidCanvasSetSurface(e, handle, surface);
}

extern "C" JNIEXPORT void JNICALL
Java_com_jz_framework_JZNative_nativeWindowSurfaceChanged(JNIEnv*, jclass,
                                                           jint handle, jint w, jint h)
{
    if (JZWindow* wnd = windowOf(handle))
        wnd->resize(w, h);
}

extern "C" JNIEXPORT void JNICALL
Java_com_jz_framework_JZNative_nativeWindowSurfaceDestroyed(JNIEnv* e, jclass, jint handle)
{
    jzAndroidCanvasClearSurface(e, handle);
    jzAndroidReleaseRenderTarget(handle);   // 窗口没了, 纹理缓存可以丢
}

// ==================== 输入: 按 handle 路由 ====================
extern "C" JNIEXPORT void JNICALL
Java_com_jz_framework_JZNative_nativeTouch(JNIEnv*, jclass,
                                            jint handle, jint action, jint, jfloat x, jfloat y, jlong)
{
    JZMouseEvent::MouseType type;
    JZMouseEvent::Button btn = JZMouseEvent::NoButton;
    switch (action) {
    case 0: type = JZMouseEvent::Press;   btn = JZMouseEvent::LeftButton; break;
    case 1: type = JZMouseEvent::Release; btn = JZMouseEvent::LeftButton; break;
    case 2: type = JZMouseEvent::Move;    break;
    case 3: type = JZMouseEvent::Move;    break;
    default: return;
    }
    JZWindow* w = windowOf(handle);
    if (!w)
        return;

    // 按下即激活: 多窗口叠放时"点谁谁到最上", 并把键盘焦点/IME 交过去
    // (等价 Win32 的 WM_SETFOCUS 回流)。⚠ 这里是 **UI 线程**, 不能在它上面碰窗口对象 ——
    // 投到窗口自己的线程执行; 焦点变化再由 onFocusChanged -> nativeWindowFocus 回流。
    if (action == 0)   // ACTION_DOWN
    {
        JZObjectPointer guard = w->guardPointer();
        runOnObject(guard, [guard]() {
            JZWindow* target = jzobject_cast<JZWindow*>(guard.object());
            if (target)
                target->activateWindow();
        });
    }

    JZMouseEvent ev(type, btn, JZPoint((int)x, (int)y), JZPoint());
    postToLogic(w, ev);
}

// 键盘焦点回流 (JZSurfaceView.onFocusChanged): 与 Win32 的 WM_SETFOCUS/WM_KILLFOCUS 同一个
// 入口 —— isActiveWindow() / JZApplication::activeWindow() / IME 归属都靠它才有真值。
extern "C" JNIEXPORT void JNICALL
Java_com_jz_framework_JZNative_nativeWindowFocus(JNIEnv*, jclass, jint handle, jboolean got)
{
    JZWindow* w = windowOf(handle);
    if (!w)
        return;
    const bool focused = (got == JNI_TRUE);
    JZObjectPointer guard = w->guardPointer();
    runOnObject(guard, [guard, focused]() {
        JZWindow* target = jzobject_cast<JZWindow*>(guard.object());
        if (target)
            target->setWindowFocus(focused);
    });
}

// 手势: Java 侧 GestureDetector / ScaleGestureDetector 识别后的**高层语义**, 与 nativeTouch
// 同一条投递路(postToLogic) —— 落到业务线程后由 JZWindow::dispatchGesture 按位置命中控件,
// 沿父链冒泡到有人 accept 为止。type/state 的取值对齐 JZGestureEvent 与 JZNative.java 的常量。
// ⚠ 不能用 JZWidget::nativeEvent 接这条消息: 那口子是"未翻译的原生消息 + 同步返回值",
//   而手势在 UI 线程识别、控件状态在业务线程, 只能异步投递(见 JZGestureEvent.h 的说明)。
extern "C" JNIEXPORT void JNICALL
Java_com_jz_framework_JZNative_nativeGesture(JNIEnv*, jclass,
                                             jint handle, jint type, jint state,
                                             jfloat x, jfloat y, jfloat dx, jfloat dy,
                                             jfloat vx, jfloat vy, jfloat scale,
                                             jint pointers, jlong)
{
    JZGestureEvent::GestureType gestureType;
    switch (type) {
    case 0: gestureType = JZGestureEvent::Tap;       break;
    case 1: gestureType = JZGestureEvent::DoubleTap; break;
    case 2: gestureType = JZGestureEvent::LongPress; break;
    case 3: gestureType = JZGestureEvent::Pan;       break;
    case 4: gestureType = JZGestureEvent::Fling;     break;
    case 5: gestureType = JZGestureEvent::Pinch;     break;
    default: return;
    }

    JZGestureEvent::GestureState gestureState;
    switch (state) {
    case 0: gestureState = JZGestureEvent::Started;   break;
    case 1: gestureState = JZGestureEvent::Updated;   break;
    case 2: gestureState = JZGestureEvent::Finished;  break;
    case 3: gestureState = JZGestureEvent::Cancelled; break;
    default: return;
    }

    // 坐标口径与 nativeTouch 一致(本后端 deviceScale 恒为 1, 即 View 的物理像素)
    JZGestureEvent ev(gestureType, JZPoint((int)x, (int)y), gestureState, (int)pointers);
    ev.setTranslation(JZPointF(dx, dy));   // 位移/速度保留小数: 高密度屏上一次增量常 < 1px
    ev.setVelocity(JZPointF(vx, vy));
    ev.setScale(scale);
    postToLogic(windowOf(handle), ev);
}

extern "C" JNIEXPORT void JNICALL
Java_com_jz_framework_JZNative_nativeKey(JNIEnv*, jclass,
                                         jint handle, jint action, jint keyCode, jint, jstring)
{
    JZKeyEvent ev((uint32_t)keyCode, 0, std::string(), false);
    if (action == 1)
        ev.setPress(false);
    postToLogic(windowOf(handle), ev);
}

extern "C" JNIEXPORT void JNICALL
Java_com_jz_framework_JZNative_nativeIme(JNIEnv*, jclass, jint, jint, jstring, jint, jint)
{
    // 占位: Android 输入法经 InputConnection 接入时再补 JZImeEvent 翻译。
}

