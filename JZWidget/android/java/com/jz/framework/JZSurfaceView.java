package com.jz.framework;

import android.content.Context;
import android.view.GestureDetector;
import android.view.MotionEvent;
import android.view.KeyEvent;
import android.view.ScaleGestureDetector;
import android.view.SurfaceHolder;
import android.view.SurfaceView;

// ==================== 一只 JZWindow 对应的 View ====================
//
// 与 browser/jz_browser_bridge.js 的每窗口 <canvas> 同构: C++ createWindow(handle)
// -> JZActivity 建一只本 View 并 add 到 FrameLayout; destroyWindow -> remove。
// 每只 View 有自己的 Surface, 由 JZCanvas2D 按 handle 取来 lock/unlock 回放。
//
// 输入两条路, 互不影响:
//   · 原始点按  -> JZNative.nativeTouch (C++ 侧就是一次鼠标按下/抬起, 走命中/点击);
//   · 手势      -> 本 View 上的 GestureDetector / ScaleGestureDetector 识别后
//                  JZNative.nativeGesture (C++ 侧是 JZGestureEvent, 走 gestureEvent 分发)。
// 识别器只是"旁听"事件流(不吞), 所以单击既会点按钮, 也会报一次 Tap。
//
// 状态: 已在 Android 构建(NDK)里验证过。本机 E:\libs\android-min 只有 SDK(打包/签名/adb),
// 没有 NDK —— 改这里需在带 NDK 的环境复核。
public final class JZSurfaceView extends SurfaceView implements SurfaceHolder.Callback {
    // 手势种类/阶段: 与 C++ 的 JZGestureEvent::GestureType / GestureState 一一对应
    private static final int GESTURE_TAP        = 0;
    private static final int GESTURE_DOUBLE_TAP = 1;
    private static final int GESTURE_LONG_PRESS = 2;
    private static final int GESTURE_PAN        = 3;
    private static final int GESTURE_FLING      = 4;
    private static final int GESTURE_PINCH      = 5;

    private static final int STATE_STARTED   = 0;
    private static final int STATE_UPDATED   = 1;
    private static final int STATE_FINISHED  = 2;
    private static final int STATE_CANCELLED = 3;

    private final int m_handle;
    private final GestureDetector m_gestures;
    private final ScaleGestureDetector m_scaler;
    private float m_pinchScale = 1f;   // 相对 onScaleBegin 的累计倍数
    private int m_pointerCount = 1;    // 最近一次 MotionEvent 的手指数(ScaleGestureDetector 不暴露)

    // ---- z 序 (由 JZActivity 维护; 对齐 wasm 的 raiseWindow 那套) ----
    // 显示值 = zBand + zOrder; alwaysOnTop 时用 JZActivity 的顶带压住所有窗口。
    // 层带: Normal = 0(主窗口彼此按抬升顺序), Popup/Modal = 1e6(永远在主窗口之上)。
    float zBand = 0f;
    float zOrder = 0f;
    boolean alwaysOnTop = false;

    public JZSurfaceView(Context context, int handle) {
        super(context);
        m_handle = handle;
        getHolder().addCallback(this);
        setFocusable(true);
        setFocusableInTouchMode(true);

        m_gestures = new GestureDetector(context, new GestureDetector.SimpleOnGestureListener() {
            // onDown 必须返回 true, 否则后面的 scroll/fling/长按一个都不会来(Android 约定)
            @Override public boolean onDown(MotionEvent e) { return true; }

            @Override public boolean onSingleTapConfirmed(MotionEvent e) {
                reportGesture(GESTURE_TAP, STATE_FINISHED, e.getX(), e.getY(),
                              0, 0, 0, 0, 1f, 1, e.getEventTime());
                return true;
            }

            @Override public boolean onDoubleTap(MotionEvent e) {
                reportGesture(GESTURE_DOUBLE_TAP, STATE_FINISHED, e.getX(), e.getY(),
                              0, 0, 0, 0, 1f, 1, e.getEventTime());
                return true;
            }

            @Override public void onLongPress(MotionEvent e) {
                reportGesture(GESTURE_LONG_PRESS, STATE_FINISHED, e.getX(), e.getY(),
                              0, 0, 0, 0, 1f, 1, e.getEventTime());
            }

            @Override public boolean onScroll(MotionEvent e1, MotionEvent e2, float dx, float dy) {
                // distanceX/Y 是"上一帧 - 当前帧", 位移方向要取反才是"往哪拖"
                reportGesture(GESTURE_PAN, STATE_UPDATED, e2.getX(), e2.getY(),
                              -dx, -dy, 0, 0, 1f, e2.getPointerCount(), e2.getEventTime());
                return true;
            }

            @Override public boolean onFling(MotionEvent e1, MotionEvent e2, float vx, float vy) {
                float tx = (e1 != null) ? (e2.getX() - e1.getX()) : 0f;
                float ty = (e1 != null) ? (e2.getY() - e1.getY()) : 0f;
                reportGesture(GESTURE_FLING, STATE_FINISHED, e2.getX(), e2.getY(),
                              tx, ty, vx, vy, 1f, e2.getPointerCount(), e2.getEventTime());
                return true;
            }
        });
        m_gestures.setIsLongpressEnabled(true);

        m_scaler = new ScaleGestureDetector(context, new ScaleGestureDetector.SimpleOnScaleGestureListener() {
            @Override public boolean onScaleBegin(ScaleGestureDetector d) {
                m_pinchScale = 1f;
                reportGesture(GESTURE_PINCH, STATE_STARTED, d.getFocusX(), d.getFocusY(),
                              0, 0, 0, 0, 1f, m_pointerCount, d.getEventTime());
                return true;
            }

            @Override public boolean onScale(ScaleGestureDetector d) {
                // getScaleFactor() 是"相对上一帧"的增量, 累计成相对手势开始的倍数交给控件
                m_pinchScale *= d.getScaleFactor();
                reportGesture(GESTURE_PINCH, STATE_UPDATED, d.getFocusX(), d.getFocusY(),
                              0, 0, 0, 0, m_pinchScale, m_pointerCount, d.getEventTime());
                return true;
            }

            @Override public void onScaleEnd(ScaleGestureDetector d) {
                reportGesture(GESTURE_PINCH, STATE_FINISHED, d.getFocusX(), d.getFocusY(),
                              0, 0, 0, 0, m_pinchScale, m_pointerCount, d.getEventTime());
            }
        });
    }

    public int handle() { return m_handle; }

    private void reportGesture(int type, int state, float x, float y,
                               float dx, float dy, float vx, float vy,
                               float scale, int pointers, long timeMs) {
        JZNative.nativeGesture(m_handle, type, state, x, y, dx, dy, vx, vy, scale, pointers, timeMs);
    }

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
        // 先喂两个识别器(它们只旁听, 不吞事件), 原始点按仍照旧转给 C++
        m_gestures.onTouchEvent(e);
        m_scaler.onTouchEvent(e);

        int action;
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:   action = 0; break;
            case MotionEvent.ACTION_UP:     action = 1; break;
            case MotionEvent.ACTION_MOVE:   action = 2; break;
            case MotionEvent.ACTION_CANCEL: action = 3; break;
            // 多指按下/抬起: 只给手势识别器(双指缩放), 不当成单点的按/放,
            // 但要返回 true —— 中途返回 false 会让后续整条事件流被父级收走, 缩放就断了。
            case MotionEvent.ACTION_POINTER_DOWN:
            case MotionEvent.ACTION_POINTER_UP:
                return true;
            default: return false;
        }
        JZNative.nativeTouch(m_handle, action, e.getPointerId(0), e.getX(), e.getY(), e.getEventTime());
        return true;
    }

    // 键盘焦点回流: 等价 Win32 的 WM_SETFOCUS/WM_KILLFOCUS。系统保证同一时刻只有一只
    // View 持有焦点, 所以"另一只收到 false"是自动的, 不用自己遍历窗口。
    @Override
    protected void onFocusChanged(boolean gainFocus, int direction, android.graphics.Rect previouslyFocusedRect) {
        super.onFocusChanged(gainFocus, direction, previouslyFocusedRect);
        JZNative.nativeWindowFocus(m_handle, gainFocus);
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
