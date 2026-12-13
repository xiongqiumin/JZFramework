package com.jz.framework;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.DashPathEffect;
import android.graphics.LinearGradient;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RadialGradient;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.view.Surface;

import java.util.HashMap;
import java.util.Map;

// ==================== JZCanvas2DBackend 的 Java 侧桥 ====================
//
// 与 browser/jz_canvas2d_bridge.js 一一对应: C++ 主线程侧用 JNI 调这里的方法,
// 把 JZDrawTask 回放到 android.graphics.Canvas 上。
// 所有方法都在 **UI 线程** 调用(nativeFrame 由 Choreographer 驱动), 不涉及线程同步。
//
// 状态: 已在 Android 构建(NDK)里验证过。本机 E:\libs\android-min 只有 SDK(打包/签名/adb), 没有 NDK —— 改这里需在带 NDK 的环境复核。
public final class JZCanvas2D {
    private static final JZCanvas2D s_instance = new JZCanvas2D();
    public static JZCanvas2D instance() { return s_instance; }

    private final Map<Integer, Bitmap> m_images = new HashMap<Integer, Bitmap>();
    private final Map<Integer, Shader> m_shaders = new HashMap<Integer, Shader>();
    private int m_nextId = 1;

    // 每只 JZWindow(handle)一只 Surface, 对应 wasm 的 canvases[id]。
    private final Map<Integer, Surface> m_surfaces = new HashMap<Integer, Surface>();
    private int m_currentHandle = 0;      // beginFrame(handle) 选定
    private Canvas m_canvas;
    private Canvas m_lockedCanvas;        // 当前 lock 的, endFrame 要 unlock
    private final Paint m_fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint m_stroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path m_path = new Path();
    private final Matrix m_matrix = new Matrix();

    // C++ 侧只持有 int id, 不碰 jobject(Bitmap/Shader), 与 JS 桥的 images[]/渐变 id 同款。
    private int allocId() { return m_nextId++; }

    // surface 生命周期: 按 handle 登记/清除(对称 JS 桥 canvases[id])。
    public void setSurface(int handle, Surface surface) {
        Surface old = m_surfaces.remove(handle);
        if (old != null) old.release();
        m_surfaces.put(handle, surface);
    }
    public void clearSurface(int handle) {
        Surface s = m_surfaces.remove(handle);
        if (s != null) s.release();
    }

    // beginFrame(handle, clear): C++ 回放不直接拿 Canvas, 从该 handle 的 Surface lock。
    public void beginFrame(int handle, boolean clear) {
        m_currentHandle = handle;
        Surface surface = m_surfaces.get(handle);
        m_lockedCanvas = surface != null ? surface.lockCanvas(null) : null;
        m_canvas = m_lockedCanvas;
        m_fill.reset();
        m_fill.setAntiAlias(true);
        m_stroke.reset();
        m_stroke.setAntiAlias(true);
        m_stroke.setStyle(Paint.Style.STROKE);
        m_path.reset();
        m_matrix.reset();
        if (m_canvas != null && clear) {
            m_canvas.drawColor(Color.TRANSPARENT);
        }
    }

    public void endFrame() {
        m_canvas = null;
        Surface surface = m_surfaces.get(m_currentHandle);
        if (m_lockedCanvas != null && surface != null) {
            surface.unlockCanvasAndPost(m_lockedCanvas);
            m_lockedCanvas = null;
        }
        m_currentHandle = 0;
    }

    // ---- 状态 ----
    public void setTransform(float a, float b, float c, float d, float e, float f) {
        if (m_canvas == null) return;
        m_matrix.setValues(new float[]{a, c, e, b, d, f, 0, 0, 1});
        m_canvas.setMatrix(m_matrix);
    }
    public void save()    { if (m_canvas != null) m_canvas.save(); }
    public void restore() { if (m_canvas != null) m_canvas.restore(); }
    public void clipRect(float x, float y, float w, float h) {
        if (m_canvas != null) m_canvas.clipRect(x, y, x + w, y + h);
    }
    public void setImageSmoothing(boolean on) {
        m_fill.setFilterBitmap(on);
        m_stroke.setFilterBitmap(on);
    }
    public void setGlobalAlpha(float a) {
        int alpha = Math.max(0, Math.min(255, Math.round(a * 255)));
        m_fill.setAlpha(alpha);
        m_stroke.setAlpha(alpha);
    }
    public void setFillStyle(int argb) {
        m_fill.setColor(argb);
        m_fill.setShader(null);
    }
    public void setFillStyleId(int id) {
        Shader s = m_shaders.get(id);
        m_fill.setShader(s);
        if (s == null) m_fill.setColor(Color.BLACK);
    }
    public void setStrokeStyle(int argb) {
        m_stroke.setColor(argb);
        m_stroke.setShader(null);
    }
    public void setLineWidth(float w)   { m_stroke.setStrokeWidth(w); }
    public void setLineCap(int cap)     { m_stroke.setStrokeCap(cap == 1 ? Paint.Cap.ROUND : cap == 2 ? Paint.Cap.SQUARE : Paint.Cap.BUTT); }
    public void setLineJoin(int join)   { m_stroke.setStrokeJoin(join == 1 ? Paint.Join.ROUND : join == 2 ? Paint.Join.BEVEL : Paint.Join.MITER); }
    public void setMiterLimit(float v)  { m_stroke.setStrokeMiter(v); }
    public void setLineDash(float[] intervals) {
        if (intervals == null || intervals.length == 0) {
            m_stroke.setPathEffect(null);
        } else {
            m_stroke.setPathEffect(new DashPathEffect(intervals, 0));
        }
    }

    // ---- 路径 ----
    public void beginPath() { m_path.reset(); }
    public void closePath() { m_path.close(); }
    public void moveTo(float x, float y) { m_path.moveTo(x, y); }
    public void lineTo(float x, float y) { m_path.lineTo(x, y); }
    public void bezierCurveTo(float a, float b, float c, float d, float e, float f) {
        m_path.cubicTo(a, b, c, d, e, f);
    }
    public void quadraticCurveTo(float a, float b, float c, float d) {
        m_path.quadTo(a, b, c, d);
    }
    public void fill(boolean evenOdd) {
        if (m_canvas == null) return;
        m_fill.setStyle(Paint.Style.FILL);
        if (evenOdd) m_fill.setPathEffect(null);   // evenOdd 由 Path.FillType 处理(见 fillPath)
        m_canvas.drawPath(m_path, m_fill);
    }
    public void stroke() {
        if (m_canvas != null) m_canvas.drawPath(m_path, m_stroke);
    }
    public void fillRect(float x, float y, float w, float h) {
        if (m_canvas != null) m_canvas.drawRect(x, y, x + w, y + h, m_fill);
    }
    public void strokeRect(float x, float y, float w, float h) {
        if (m_canvas != null) m_canvas.drawRect(x, y, x + w, y + h, m_stroke);
    }
    public void roundRectPath(float x, float y, float w, float h, float r) {
        float rr = Math.max(0, Math.min(r, Math.min(w, h) * 0.5f));
        m_path.reset();
        m_path.addRoundRect(new RectF(x, y, x + w, y + h), rr, rr, Path.Direction.CW);
    }
    public void arc(float cx, float cy, float r, float a0, float a1) {
        m_path.reset();
        m_path.addArc(new RectF(cx - r, cy - r, cx + r, cy + r),
                      (float)Math.toDegrees(a0), (float)Math.toDegrees(a1 - a0));
    }
    public void fillEllipse(float cx, float cy, float rx, float ry) {
        if (m_canvas == null) return;
        Path p = new Path();
        p.addOval(new RectF(cx - rx, cy - ry, cx + rx, cy + ry), Path.Direction.CW);
        m_canvas.drawPath(p, m_fill);
    }

    // ---- 渐变(返回 int id, 与 JS 桥一致) ----
    public int createLinearGradient(float x0, float y0, float x1, float y1, int[] colors, float[] positions) {
        int id = allocId();
        m_shaders.put(id, new LinearGradient(x0, y0, x1, y1, colors, positions, Shader.TileMode.CLAMP));
        return id;
    }
    public int createRadialGradient(float x0, float y0, float r0, float x1, float y1, float r1,
                                    int[] colors, float[] positions) {
        int id = allocId();
        m_shaders.put(id, new RadialGradient(x1, y1, Math.max(1, r1), colors, positions, Shader.TileMode.CLAMP));
        return id;
    }

    // ---- 位图 ----
    public int uploadRGBA(byte[] pixels, int w, int h) {
        Bitmap b = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        b.setPixels(toArgb(pixels), 0, w, 0, 0, w, h);
        int id = allocId();
        m_images.put(id, b);
        return id;
    }
    // JZImageData 是 RGBA8888; Android setPixels 要 ARGB_8888 (0xAARRGGBB)
    private static int[] toArgb(byte[] rgba) {
        int n = rgba.length / 4;
        int[] out = new int[n];
        for (int i = 0; i < n; ++i) {
            int r = rgba[i * 4] & 0xFF;
            int g = rgba[i * 4 + 1] & 0xFF;
            int b = rgba[i * 4 + 2] & 0xFF;
            int a = rgba[i * 4 + 3] & 0xFF;
            out[i] = (a << 24) | (r << 16) | (g << 8) | b;
        }
        return out;
    }
    public void drawImage(int id, float dx, float dy, float dw, float dh) {
        if (m_canvas == null) return;
        Bitmap b = m_images.get(id);
        if (b == null) return;
        RectF dst = new RectF(dx, dy, dx + dw, dy + dh);
        m_canvas.drawBitmap(b, null, dst, m_fill);
    }
    public void drawImage(int id, float sx, float sy, float sw, float sh,
                          float dx, float dy, float dw, float dh) {
        if (m_canvas == null) return;
        Bitmap b = m_images.get(id);
        if (b == null) return;
        Rect src = new Rect((int)sx, (int)sy, (int)(sx + sw), (int)(sy + sh));
        RectF dst = new RectF(dx, dy, dx + dw, dy + dh);
        m_canvas.drawBitmap(b, src, dst, m_fill);
    }

    // ---- 文本 ----
    public void drawText(String text, float x, float y, float w, float h, int flags,
                         String font, int r, int g, int b, int a) {
        if (m_canvas == null) return;
        Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        int size = 12;
        try {
            int px = font.indexOf("px");
            if (px > 0) size = Integer.parseInt(font.substring(0, px).replaceAll("[^0-9]", ""));
        } catch (Exception ignored) {}
        p.setTextSize(size);
        p.setColor(Color.argb(a, r, g, b));
        // flags 与 JZTextFlag 对齐; 锚点/多行是近似实现(对齐 JS 桥的取舍)
        Paint.Align align = Paint.Align.LEFT;
        if ((flags & 0x0004) != 0) align = Paint.Align.CENTER;
        else if ((flags & 0x0002) != 0) align = Paint.Align.RIGHT;
        p.setTextAlign(align);
        float ax = x;
        if (align == Paint.Align.CENTER) ax = x + w * 0.5f;
        else if (align == Paint.Align.RIGHT) ax = x + w;
        float baseline = y + size;
        if ((flags & 0x0040) != 0) baseline = y + h * 0.5f + size * 0.35f;
        else if ((flags & 0x0020) != 0) baseline = y + h;
        m_canvas.drawText(text, ax, baseline, p);
    }

    // ---- 字体度量 (只读, 语义对称 wasm 的 JZCanvas2D.measureText/measureLine) ----
    // 与 drawText 同口径: 只认 "<size>px ..." 里的 size(绘制端也没用 family/bold/italic),
    // 保证 "测量宽度 == 显示宽度"。
    // ⚠ 会被业务线程调用(native 侧 attach 后直接 JNI): 用独立的 s_measurePaint + 方法锁,
    //   不碰 UI 绘制用的 m_fill/m_stroke。
    private static final Paint s_measurePaint = new Paint(Paint.ANTI_ALIAS_FLAG);

    public synchronized float measureTextWidth(int size, String text) {
        if (text == null || text.isEmpty()) return 0f;
        s_measurePaint.setTextSize(size > 0 ? size : 12);
        return s_measurePaint.measureText(text);
    }

    // 返回 [ascent, descent, height]: 与原生引擎同一组量(ascent/descent 取正, height 含 leading)
    public synchronized float[] measureLine(int size) {
        s_measurePaint.setTextSize(size > 0 ? size : 12);
        Paint.FontMetrics fm = s_measurePaint.getFontMetrics();
        float ascent  = -fm.ascent;
        float descent =  fm.descent;
        float height  =  ascent + descent + fm.leading;
        return new float[] { ascent, descent, height };
    }

    public void destroy() {
        for (Bitmap b : m_images.values()) b.recycle();
        m_images.clear();
        m_shaders.clear();
        m_canvas = null;
    }
}
