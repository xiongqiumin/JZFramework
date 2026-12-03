package com.jz.framework;

import android.content.Context;
import android.view.MotionEvent;
import android.view.KeyEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;

// ==================== 一只 JZWindow 对应的 View ====================
//
// 与 browser/jz_browser_bridge.js 的每窗口 <canvas> 同构: C++ createWindow(handle)
// -> JZActivity 建一只本 View 并 add 到 FrameLayout; destroyWindow -> remove。
// 每只 View 有自己的 Surface, 由 JZCanvas2D 按 handle 取来 lock/unlock 回放。
//
// ⚠ 尚未编译验证(NDK/android.jar 未接进本机构建)。
public final class JZSurfaceView extends SurfaceView implements SurfaceHolder.Callback {
    private final int m_handle;

    public JZSurfaceView(Context context, int handle) {
        super(context);
        m_handle = handle;
        getHolder().addCallback(this);
        setFocusable(true);
        setFocusableInTouchMode(true);
    }

    public int handle() { return m_handle; }

    // ---- SurfaceHolder.Callback: 转发给 C++ 按 handle 登记 ----
    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        JZNative.nativeWindowSurfaceCreated(m_handle, holder.getSurface(),
                                            getWidth(), getHeight());
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int w, int h) {
        JZNative.nativeWindowSurfaceChanged(m_handle, w, h);
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        JZNative.nativeWindowSurfaceDestroyed(m_handle);
    }

    // ---- 输入: 带 handle 转发 ----
    @Override
    public boolean onTouchEvent(MotionEvent e) {
        int action;
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:   action = 0; break;
            case MotionEvent.ACTION_UP:     action = 1; break;
            case MotionEvent.ACTION_MOVE:   action = 2; break;
            case MotionEvent.ACTION_CANCEL: action = 3; break;
            default: return false;
        }
        JZNative.nativeTouch(m_handle, action, e.getPointerId(0), e.getX(), e.getY(), e.getEventTime());
        return true;
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent e) {
        JZNative.nativeKey(m_handle, 0, keyCode, e.getMetaState(), String.valueOf(e.getUnicodeChar()));
        return true;
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent e) {
        JZNative.nativeKey(m_handle, 1, keyCode, e.getMetaState(), "");
        return true;
    }
}
