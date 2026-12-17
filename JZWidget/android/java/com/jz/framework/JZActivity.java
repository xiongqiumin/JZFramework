package com.jz.framework;

import android.app.Activity;
import android.os.Bundle;
import android.os.Looper;
import android.util.DisplayMetrics;
import android.view.Choreographer;
import android.view.View;
import android.view.WindowManager;
import android.widget.FrameLayout;

import java.util.HashMap;
import java.util.Map;

// ==================== 宿主 Activity: 容纳多只 JZWindow View ====================
//
// 等价于 wasm 的 document.body: 每只 JZWindow 是一只 JZSurfaceView(对应一只 canvas),
// addView 到 FrameLayout 实现 z-order。主循环由 Choreographer 驱动(不阻塞 UI 线程)。
//
// 窗口 View 的创建/销毁由 C++ 经 JZNative.nativeWindowCreated/Destroyed 主动调,
// 本类只管 View 树; 业务内容(MainWindow 等)在 C++ 侧。
//
// 状态: 已在 Android 构建(NDK)里验证过。本机 鏈満 Android SDK 鐜 只有 SDK(打包/签名/adb), 没有 NDK —— 改这里需在带 NDK 的环境复核。
public final class JZActivity extends Activity implements Choreographer.FrameCallback {
    private static JZActivity s_instance;
    public static JZActivity instance() { return s_instance; }

    private FrameLayout m_root;
    private final Map<Integer, JZSurfaceView> m_views = new HashMap<Integer, JZSurfaceView>();
    private boolean m_running = false;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        s_instance = this;
        getWindow().setFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN,
                             WindowManager.LayoutParams.FLAG_FULLSCREEN);
        m_root = new FrameLayout(this);
        setContentView(m_root);

        DisplayMetrics dm = getResources().getDisplayMetrics();
        m_running = JZNative.nativeInit(dm.density);
        if (m_running) Choreographer.getInstance().postFrameCallback(this);
    }

    @Override
    public void doFrame(long frameTimeNanos) {
        if (!m_running) return;
        JZNative.nativeFrame(frameTimeNanos);
        Choreographer.getInstance().postFrameCallback(this);
    }

    // ---- 退到后台 / 回到前台 ----
    // 只发 jzApp 的休眠/唤醒信号(去重、跨线程投递到业务线程); 不在这里停 timer —— 
    // 主线程 Choreographer 回调在后台本就不派发, 业务线程的 timer 由订阅者自行决定。
    @Override
    protected void onPause() {
        if (m_running) JZNative.nativePause();
        super.onPause();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (m_running) JZNative.nativeResume();
    }

    @Override
    protected void onDestroy() {
        if (s_instance == this) s_instance = null;
        m_running = false;
        Choreographer.getInstance().removeFrameCallback(this);
        JZNative.nativeShutdown();
        m_views.clear();
        m_root = null;
        super.onDestroy();
    }

    // ---- 由 C++ 经 JNI 调用 ----
    // C++ 的窗口后端跑在业务线程, View 操作必须在 UI 线程 —— 统一在这里切。
    private void runOnUi(Runnable r) {
        if (Looper.myLooper() == Looper.getMainLooper()) r.run();
        else runOnUiThread(r);
    }

    // ---- z 序 (对齐 wasm 桥的 raiseWindow) ----
    // 显示值 = 层带 + 抬升序号:
    //   · Normal 层带 = 0         —— 主窗口彼此按"最近一次抬升"排序(等价 DOM 里的 appendChild);
    //   · Popup/Modal 层带 = 1e6  —— 弹层永远压在主窗口之上, 彼此也按抬升排序;
    //   · 置顶 = 2e6              —— 压住所有(对应 wasm 的 zIndex 2147483000)。
    // 旧实现只有"建窗口那一刻"的静态 z(Normal 全 0, 靠 addView 顺序) —— 激活/重新显示
    // 都不会抬升, setTop 关掉还会掉进 Popup 层带里。
    private static final float Z_BAND_POPUP = 1000000f;
    private static final float Z_TOP = 2000000f;
    private int m_zCounter = 0;

    // 抬到本层带的最上面。create / 重新显示 / 激活 都走它(只在 UI 线程调)。
    private void raiseWindow(JZSurfaceView view) {
        if (view == null) return;
        m_root.bringChildToFront(view);
        view.zOrder = ++m_zCounter;
        view.setZ(view.alwaysOnTop ? Z_TOP : view.zBand + view.zOrder);
    }

    // 建窗口。x/y = 初始位置(屏幕像素), 由 C++ 侧给(create 时读 JZWindow 的 moveScreen) ——
    // 与 win32/wasm 后端一样"一次就位", 不会先出现在 (0,0) 再被挪走。
    public void createWindow(final int handle, final int windowType,
                             final int x, final int y, final int w, final int h) {
        runOnUi(new Runnable() { public void run() {
            JZSurfaceView view = new JZSurfaceView(JZActivity.this, handle);
            view.zBand = (windowType == 0) ? 0f : Z_BAND_POPUP;
            FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(w, h);
            lp.gravity = android.view.Gravity.TOP | android.view.Gravity.LEFT;
            view.setLayoutParams(lp);
            view.setX(x);
            view.setY(y);
            m_views.put(handle, view);
            m_root.addView(view);
            raiseWindow(view);   // 后建的默认在最上(与 wasm create 的 raiseWindow 一致)
        }});
    }

    public void destroyWindow(final int handle) {
        runOnUi(new Runnable() { public void run() {
            JZSurfaceView view = m_views.remove(handle);
            if (view != null) m_root.removeView(view);
        }});
    }

    public void showWindow(final int handle, final boolean on) {
        runOnUi(new Runnable() { public void run() {
            JZSurfaceView view = m_views.get(handle);
            if (view == null) return;
            view.setVisibility(on ? View.VISIBLE : View.INVISIBLE);
            if (on) raiseWindow(view);   // 重新显示 = 回到最上
        }});
    }

    public void setWindowSize(final int handle, final int w, final int h) {
        runOnUi(new Runnable() { public void run() {
            JZSurfaceView view = m_views.get(handle);
            if (view == null) return;
            FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams)view.getLayoutParams();
            lp.width = w;
            lp.height = h;
            view.setLayoutParams(lp);
        }});
    }

    public void setWindowPos(final int handle, final float x, final float y) {
        runOnUi(new Runnable() { public void run() {
            JZSurfaceView view = m_views.get(handle);
            if (view == null) return;
            view.setX(x);
            view.setY(y);
        }});
    }

    public void setWindowTop(final int handle, final boolean on) {
        runOnUi(new Runnable() { public void run() {
            JZSurfaceView view = m_views.get(handle);
            if (view == null) return;
            view.alwaysOnTop = on;
            if (on) {
                m_root.bringChildToFront(view);
                view.setZ(Z_TOP);
            } else {
                // 回到**自己的层带**并按最近一次抬升排序(旧实现回落成 1e6+handle,
                // 会把普通窗口卡进 Popup 层带里)
                view.setZ(view.zBand + view.zOrder);
            }
        }});
    }

    // 激活 = 抬到最上 + 把键盘焦点交给这只 View (等价 wasm 的 activate: raiseWindow + focus)。
    // 焦点回流(onFocusChanged -> nativeWindowFocus)之后 C++ 侧 isActiveWindow() 才为真;
    // 系统保证同一时刻只有一只 View 有焦点, 所以"另一只收到失去焦点"是自动的。
    public void activate(final int handle) {
        runOnUi(new Runnable() { public void run() {
            JZSurfaceView view = m_views.get(handle);
            if (view == null) return;
            raiseWindow(view);
            view.requestFocus();
        }});
    }
}
