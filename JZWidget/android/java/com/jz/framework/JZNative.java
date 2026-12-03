package com.jz.framework;

// ==================== C++ <-> Java 桥的 native 声明 ====================
//
// 与 browser/jz_browser_bridge.js 同定位: 平台动作的边界。Android 是双向:
//   · Java -> C++: 窗口生命周期、触摸/按键/文本;
//   · C++ -> Java: 窗口 View 管理(create/show/... 由 C++ 主动调) + JZCanvas2D 绘制。
//
// 多窗口: 每只 JZWindow 对应一个 int handle, Java 侧每只窗口有一只 JZSurfaceView;
// 事件都带 handle, C++ 侧按 handle 路由到对应后端(对称 wasm 的 registry())。
// 所有 native 方法都在 **UI 线程** 调用。
//
// ⚠ 尚未编译验证(NDK/android.jar 未接进本机构建)。
public final class JZNative {
    static {
        System.loadLibrary("JZFrameworkAndroid");
    }

    // ---- 应用生命周期 (UI 线程, 只调一次) ----
    public static native boolean nativeInit(float density);
    public static native void nativeFrame(long frameTimeNanos);
    public static native void nativeShutdown();

    // ---- 前后台 (UI 线程, Activity.onPause/onResume 转发) ----
    public static native void nativePause();
    public static native void nativeResume();

    // ---- 窗口生命周期: C++ create/destroy/show 时调用 (UI 线程) ----
    // windowType: 0=Normal, 1=Popup, 2=Modal (对齐 JZWindow::WindowType)
    public static native void nativeWindowCreated(int handle, int windowType, int w, int h, float density);
    public static native void nativeWindowDestroyed(int handle);
    public static native void nativeWindowShow(int handle, boolean on);
    public static native void nativeWindowSetSize(int handle, int w, int h, float density);
    public static native void nativeWindowSetPos(int handle, int x, int y);
    public static native void nativeWindowSetTop(int handle, boolean on);

    // ---- Surface: JZSurfaceView 的 SurfaceHolder.Callback 回调 ----
    public static native void nativeWindowSurfaceCreated(int handle, Object surface, int w, int h);
    public static native void nativeWindowSurfaceChanged(int handle, int w, int h);
    public static native void nativeWindowSurfaceDestroyed(int handle);

    // ---- 输入 (UI 线程 -> C++ 业务线程, 按 handle 路由) ----
    // action: ACTION_DOWN=0 / UP=1 / MOVE=2 / CANCEL=3
    public static native void nativeTouch(int handle, int action, int pointerId, float x, float y, long timeMs);
    public static native void nativeKey(int handle, int action, int keyCode, int metaState, String text);

    // ---- 输入法 (暂空实现, 保留签名) ----
    public static native void nativeIme(int handle, int type, String text, int x, int y);

    private JZNative() {}
}
