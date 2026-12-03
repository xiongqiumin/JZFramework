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
// ⚠ 尚未编译验证(NDK/android.jar 未接进本机构建)。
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

    public void createWindow(final int handle, final int windowType, final int w, final int h) {
        runOnUi(new Runnable() { public void run() {
            JZSurfaceView view = new JZSurfaceView(JZActivity.this, handle);
            FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(w, h);
            float z = windowType == 0 ? 0f : (float)(1000000 + handle);  // Normal 在下, Popup/Modal 在上
            lp.gravity = android.view.Gravity.TOP | android.view.Gravity.LEFT;
            view.setZ(z);
            m_root.addView(view, lp);
            m_views.put(handle, view);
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
            if (view != null) view.setVisibility(on ? View.VISIBLE : View.INVISIBLE);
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
            if (view != null)
                view.setZ(on ? 2000000f : (float)(1000000 + handle));
        }});
    }
}
