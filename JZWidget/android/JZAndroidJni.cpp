// ==================== Android JNI 桥: C++ -> Java (JZCanvas2D) ====================
//
// 对称 wasm 的 emscripten::val::call: 那里用 val 调 JS 桥, 这里用 JNI 调 Java 桥。
// 本文件只做"方法代理"; native 方法入口(Java -> C++)在 JZAndroidJniNative.cpp。
//
// 状态: 已在 Android 构建(NDK)里验证过; 本机 鏈満 Android SDK 鐜 只有 SDK(打包/签名/adb), 没有 NDK —— 改这里需在带 NDK 的环境复核。
#include "JZAndroidJni.h"

#include <cmath>
#include <cstring>
#include <vector>

namespace JZAndroidJni {

JavaVM* g_vm = nullptr;
bool loaded() { return g_vm != nullptr; }

JNIEnv* env()
{
    if (!g_vm)
        return nullptr;
    JNIEnv* e = nullptr;
    if (g_vm->GetEnv((void**)&e, JNI_VERSION_1_6) == JNI_OK)
        return e;                 // 本线程已 attach(UI 线程 / 已 attach 的业务线程)
    if (g_vm->AttachCurrentThread(&e, nullptr) != JNI_OK)
        return nullptr;
    return e;                     // 调用方用完需 detachCurrentThread()
}

void detachCurrentThread()
{
    if (g_vm)
        g_vm->DetachCurrentThread();
}

namespace {

// 缓存 jclass/methodID: JNI 的 FindClass/GetMethodID 每次调用开销高, 且 FindClass
// 在**非 Java 回调线程**上用的是 system classloader, 找不到 app 里的类 —— 所以
// 必须在 JNI_OnLoad(有 JNIEnv 且 classloader 正确)里一次性取好全局引用。
struct Canvas2DMethods
{
    jclass cls = nullptr;
    jmethodID instance = nullptr;

#define JZ_JNI_METHOD(name, sig) jmethodID name = nullptr;
    JZ_JNI_METHOD(setSurface,        "(ILandroid/view/Surface;)V")
    JZ_JNI_METHOD(clearSurface,      "(I)V")
    JZ_JNI_METHOD(beginFrame,        "(IZ)V")
    JZ_JNI_METHOD(endFrame,          "()V")
    JZ_JNI_METHOD(setTransform,      "(FFFFFF)V")
    JZ_JNI_METHOD(save,              "()V")
    JZ_JNI_METHOD(restore,           "()V")
    JZ_JNI_METHOD(clipRect,          "(FFFF)V")
    JZ_JNI_METHOD(setImageSmoothing, "(Z)V")
    JZ_JNI_METHOD(setGlobalAlpha,    "(F)V")
    JZ_JNI_METHOD(setFillStyle,      "(I)V")
    JZ_JNI_METHOD(setFillStyleId,    "(I)V")
    JZ_JNI_METHOD(setStrokeStyle,    "(I)V")
    JZ_JNI_METHOD(setLineWidth,      "(F)V")
    JZ_JNI_METHOD(setLineCap,        "(I)V")
    JZ_JNI_METHOD(setLineJoin,       "(I)V")
    JZ_JNI_METHOD(setMiterLimit,     "(F)V")
    JZ_JNI_METHOD(setLineDash,       "([F)V")
    JZ_JNI_METHOD(beginPath,         "()V")
    JZ_JNI_METHOD(closePath,         "()V")
    JZ_JNI_METHOD(moveTo,            "(FF)V")
    JZ_JNI_METHOD(lineTo,            "(FF)V")
    JZ_JNI_METHOD(bezierCurveTo,     "(FFFFFF)V")
    JZ_JNI_METHOD(quadraticCurveTo,  "(FFFF)V")
    JZ_JNI_METHOD(fill,              "(Z)V")
    JZ_JNI_METHOD(stroke,            "()V")
    JZ_JNI_METHOD(fillRect,          "(FFFF)V")
    JZ_JNI_METHOD(strokeRect,        "(FFFF)V")
    JZ_JNI_METHOD(roundRectPath,     "(FFFFF)V")
    JZ_JNI_METHOD(arc,               "(FFFFF)V")
    JZ_JNI_METHOD(fillEllipse,       "(FFFF)V")
    JZ_JNI_METHOD(createLinearGradient, "(FFFF[I[F)I")
    JZ_JNI_METHOD(createRadialGradient, "(FFFFFF[I[F)I")
    JZ_JNI_METHOD(uploadRGBA,        "([BII)I")
    JZ_JNI_METHOD(drawImage,         "(IFFFF)V")
    JZ_JNI_METHOD(drawImageSrc,      "(IFFFFFFFF)V")
    JZ_JNI_METHOD(drawText,          "(Ljava/lang/String;FFFFIFLjava/lang/String;IIII)V")
    // 字体度量(业务线程也会调, 见 JZAndroidFontEngine)
    JZ_JNI_METHOD(measureTextWidth,  "(ILjava/lang/String;)F")
    JZ_JNI_METHOD(measureLine,       "(I)[F")
#undef JZ_JNI_METHOD

    // drawImage 的两个重载在 Java 里同名, 用不同 methodID 字段名区分(JNI 允许同名取两次)。
};

Canvas2DMethods& m()
{
    static Canvas2DMethods s;
    return s;
}

// JZActivity 的窗口管理方法(实例方法, 通过静态 instance() 取当前 Activity)。
struct ActivityMethods
{
    jclass cls = nullptr;
    jmethodID instance = nullptr;
    jmethodID createWindow = nullptr;
    jmethodID destroyWindow = nullptr;
    jmethodID showWindow = nullptr;
    jmethodID setWindowSize = nullptr;
    jmethodID setWindowPos = nullptr;
    jmethodID setWindowTop = nullptr;
    jmethodID activate = nullptr;
};
ActivityMethods& a()
{
    static ActivityMethods s;
    return s;
}

jobject activity(JNIEnv* e)
{
    return e->CallStaticObjectMethod(a().cls, a().instance);
}

// 由 JNI_OnLoad 调用: 取 JZActivity 类 + instance() + 窗口管理方法。
bool initActivity(JNIEnv* e)
{
    jclass local = e->FindClass("com/jz/framework/JZActivity");
    if (!local)
        return false;
    a().cls = (jclass)e->NewGlobalRef(local);
    e->DeleteLocalRef(local);
    if (!a().cls)
        return false;
    a().instance    = e->GetStaticMethodID(a().cls, "instance", "()Lcom/jz/framework/JZActivity;");
    // createWindow(handle, windowType, x, y, w, h) —— 6 个 int
    a().createWindow = e->GetMethodID(a().cls, "createWindow", "(IIIIII)V");
    a().destroyWindow = e->GetMethodID(a().cls, "destroyWindow", "(I)V");
    a().showWindow  = e->GetMethodID(a().cls, "showWindow", "(IZ)V");
    a().setWindowSize = e->GetMethodID(a().cls, "setWindowSize", "(III)V");
    a().setWindowPos = e->GetMethodID(a().cls, "setWindowPos", "(IFF)V");
    a().setWindowTop = e->GetMethodID(a().cls, "setWindowTop", "(IZ)V");
    a().activate    = e->GetMethodID(a().cls, "activate", "(I)V");
    return a().instance && a().createWindow && a().destroyWindow && a().showWindow;
}

// 由 JNI_OnLoad 调用: 取 JZCanvas2D 类与单例。
bool initCanvas2D(JNIEnv* e)
{
    jclass local = e->FindClass("com/jz/framework/JZCanvas2D");
    if (!local)
        return false;
    m().cls = (jclass)e->NewGlobalRef(local);
    e->DeleteLocalRef(local);
    if (!m().cls)
        return false;

    m().instance = e->GetStaticMethodID(m().cls, "instance", "()Lcom/jz/framework/JZCanvas2D;");
    if (!m().instance)
        return false;

#define JZ_GET(name, jname, sig) m().name = e->GetMethodID(m().cls, jname, sig);
    JZ_GET(setSurface,        "setSurface",        "(ILandroid/view/Surface;)V")
    JZ_GET(clearSurface,      "clearSurface",      "(I)V")
    JZ_GET(beginFrame,        "beginFrame",        "(IZ)V")
    JZ_GET(endFrame,          "endFrame",          "()V")
    JZ_GET(setTransform,      "setTransform",      "(FFFFFF)V")
    JZ_GET(save,              "save",              "()V")
    JZ_GET(restore,           "restore",           "()V")
    JZ_GET(clipRect,          "clipRect",          "(FFFF)V")
    JZ_GET(setImageSmoothing, "setImageSmoothing", "(Z)V")
    JZ_GET(setGlobalAlpha,    "setGlobalAlpha",    "(F)V")
    JZ_GET(setFillStyle,      "setFillStyle",      "(I)V")
    JZ_GET(setFillStyleId,    "setFillStyleId",    "(I)V")
    JZ_GET(setStrokeStyle,    "setStrokeStyle",    "(I)V")
    JZ_GET(setLineWidth,      "setLineWidth",      "(F)V")
    JZ_GET(setLineCap,        "setLineCap",        "(I)V")
    JZ_GET(setLineJoin,       "setLineJoin",       "(I)V")
    JZ_GET(setMiterLimit,     "setMiterLimit",     "(F)V")
    JZ_GET(setLineDash,       "setLineDash",       "([F)V")
    JZ_GET(beginPath,         "beginPath",         "()V")
    JZ_GET(closePath,         "closePath",         "()V")
    JZ_GET(moveTo,            "moveTo",            "(FF)V")
    JZ_GET(lineTo,            "lineTo",            "(FF)V")
    JZ_GET(bezierCurveTo,     "bezierCurveTo",     "(FFFFFF)V")
    JZ_GET(quadraticCurveTo,  "quadraticCurveTo",  "(FFFF)V")
    JZ_GET(fill,              "fill",              "(Z)V")
    JZ_GET(stroke,            "stroke",            "()V")
    JZ_GET(fillRect,          "fillRect",          "(FFFF)V")
    JZ_GET(strokeRect,        "strokeRect",        "(FFFF)V")
    JZ_GET(roundRectPath,     "roundRectPath",     "(FFFFF)V")
    JZ_GET(arc,               "arc",               "(FFFFF)V")
    JZ_GET(fillEllipse,       "fillEllipse",       "(FFFF)V")
    JZ_GET(createLinearGradient, "createLinearGradient", "(FFFF[I[F)I")
    JZ_GET(createRadialGradient, "createRadialGradient", "(FFFFFF[I[F)I")
    JZ_GET(uploadRGBA,        "uploadRGBA",        "([BII)I")
    JZ_GET(drawImage,         "drawImage",         "(IFFFF)V")
    JZ_GET(drawImageSrc,      "drawImage",         "(IFFFFFFFF)V")
    JZ_GET(drawText,          "drawText",          "(Ljava/lang/String;FFFFIFLjava/lang/String;IIII)V")
    JZ_GET(measureTextWidth,  "measureTextWidth",  "(ILjava/lang/String;)F")
    JZ_GET(measureLine,       "measureLine",       "(I)[F")
#undef JZ_GET

    return m().instance && m().beginFrame && m().drawText && m().drawImageSrc;
}

jobject canvas2D(JNIEnv* e)
{
    return e->CallStaticObjectMethod(m().cls, m().instance);
}

} // namespace

// JNI_OnLoad 里调用(定义在 JZAndroidJniNative.cpp)。
bool initBridge(JNIEnv* e)
{
    // JZActivity 可能还没构造(instance() 返回 null), 这里只缓存 class/methodID(全局引用),
    // 真正的实例在窗口 create 时由 activity(e) 现取。
    return initCanvas2D(e) && initActivity(e);
}

} // namespace JZAndroidJni

// ---------- C++ -> Java Canvas2D 方法代理 ----------
// 所有函数假设 e 有效且本线程已 attach; 空指针保护避免 native 崩溃。
#define JZ_JNI_CALL0(fn, mid) \
    if (e && JZAndroidJni::m().fn) e->CallVoidMethod(JZAndroidJni::canvas2D(e), JZAndroidJni::m().mid)
#define JZ_JNI_CALL1(fn, mid, ...) \
    if (e && JZAndroidJni::m().fn) e->CallVoidMethod(JZAndroidJni::canvas2D(e), JZAndroidJni::m().mid, __VA_ARGS__)

extern "C" {

// ---------- JZActivity 窗口管理代理 ----------
void jzAndroidWindowCreate(JNIEnv* e, int handle, int windowType, int x, int y, int w, int h)
{
    if (!e || !JZAndroidJni::a().createWindow)
        return;
    jobject act = JZAndroidJni::activity(e);
    if (act)
        e->CallVoidMethod(act, JZAndroidJni::a().createWindow, handle, windowType, x, y, w, h);
}
void jzAndroidWindowDestroy(JNIEnv* e, int handle)
{
    if (!e || !JZAndroidJni::a().destroyWindow)
        return;
    jobject act = JZAndroidJni::activity(e);
    if (act) e->CallVoidMethod(act, JZAndroidJni::a().destroyWindow, handle);
}
void jzAndroidWindowShow(JNIEnv* e, int handle, bool on)
{
    if (!e || !JZAndroidJni::a().showWindow)
        return;
    jobject act = JZAndroidJni::activity(e);
    if (act) e->CallVoidMethod(act, JZAndroidJni::a().showWindow, handle, (jboolean)on);
}
void jzAndroidWindowSetSize(JNIEnv* e, int handle, int w, int h)
{
    if (!e || !JZAndroidJni::a().setWindowSize)
        return;
    jobject act = JZAndroidJni::activity(e);
    if (act) e->CallVoidMethod(act, JZAndroidJni::a().setWindowSize, handle, w, h);
}
void jzAndroidWindowSetPos(JNIEnv* e, int handle, int x, int y)
{
    if (!e || !JZAndroidJni::a().setWindowPos)
        return;
    jobject act = JZAndroidJni::activity(e);
    if (act) e->CallVoidMethod(act, JZAndroidJni::a().setWindowPos, handle, (float)x, (float)y);
}
void jzAndroidWindowSetTop(JNIEnv* e, int handle, bool on)
{
    if (!e || !JZAndroidJni::a().setWindowTop)
        return;
    jobject act = JZAndroidJni::activity(e);
    if (act) e->CallVoidMethod(act, JZAndroidJni::a().setWindowTop, handle, (jboolean)on);
}
void jzAndroidWindowActivate(JNIEnv* e, int handle)
{
    if (!e || !JZAndroidJni::a().activate)
        return;
    jobject act = JZAndroidJni::activity(e);
    if (act) e->CallVoidMethod(act, JZAndroidJni::a().activate, handle);
}

// ---------- JZCanvas2D 代理 ----------
void jzAndroidCanvasSetSurface(JNIEnv* e, int handle, jobject surface)
{
    if (!e || !JZAndroidJni::m().setSurface)
        return;
    e->CallVoidMethod(JZAndroidJni::canvas2D(e), JZAndroidJni::m().setSurface, (jint)handle, surface);
}
void jzAndroidCanvasClearSurface(JNIEnv* e, int handle)
{
    if (!e || !JZAndroidJni::m().clearSurface)
        return;
    e->CallVoidMethod(JZAndroidJni::canvas2D(e), JZAndroidJni::m().clearSurface, (jint)handle);
}

// 字体度量: 业务线程也会调(不要求 UI 线程)。Java 侧用独立 Paint + 方法锁, 与绘制互不影响。
int jzAndroidCanvasMeasureText(JNIEnv* e, int pixelSize, const char* utf8)
{
    if (!e || !JZAndroidJni::m().measureTextWidth || !utf8 || !*utf8)
        return 0;
    jobject canvas = JZAndroidJni::canvas2D(e);
    if (!canvas)
        return 0;
    jstring js = e->NewStringUTF(utf8);
    if (!js)
        return 0;
    const jfloat w = e->CallFloatMethod(canvas, JZAndroidJni::m().measureTextWidth,
                                        (jint)pixelSize, js);
    e->DeleteLocalRef(js);
    return (int)std::ceil((double)w);
}

void jzAndroidCanvasMeasureLine(JNIEnv* e, int pixelSize, int* out)
{
    if (!out)
        return;
    out[0] = out[1] = out[2] = 0;
    if (!e || !JZAndroidJni::m().measureLine)
        return;
    jobject canvas = JZAndroidJni::canvas2D(e);
    if (!canvas)
        return;
    jfloatArray arr = (jfloatArray)e->CallObjectMethod(canvas, JZAndroidJni::m().measureLine,
                                                       (jint)pixelSize);
    if (!arr)
        return;
    jfloat tmp[3] = { 0.0f, 0.0f, 0.0f };
    e->GetFloatArrayRegion(arr, 0, 3, tmp);
    e->DeleteLocalRef(arr);
    out[0] = (int)std::ceil((double)tmp[0]);
    out[1] = (int)std::ceil((double)tmp[1]);
    out[2] = (int)std::ceil((double)tmp[2]);
}

void jzAndroidCanvasBeginFrame(JNIEnv* e, int handle, bool clear)
{
    if (e && JZAndroidJni::m().beginFrame)
        e->CallVoidMethod(JZAndroidJni::canvas2D(e), JZAndroidJni::m().beginFrame, (jint)handle, (jboolean)clear);
}
void jzAndroidCanvasEndFrame(JNIEnv* e) { JZ_JNI_CALL0(endFrame, endFrame); }
void jzAndroidCanvasSetTransform(JNIEnv* e, float a, float b, float c, float d, float e2, float f)
{ JZ_JNI_CALL1(setTransform, setTransform, a, b, c, d, e2, f); }
void jzAndroidCanvasSave(JNIEnv* e) { JZ_JNI_CALL0(save, save); }
void jzAndroidCanvasRestore(JNIEnv* e) { JZ_JNI_CALL0(restore, restore); }
void jzAndroidCanvasClipRect(JNIEnv* e, float x, float y, float w, float h)
{ JZ_JNI_CALL1(clipRect, clipRect, x, y, w, h); }
void jzAndroidCanvasSetImageSmoothing(JNIEnv* e, bool on)
{ JZ_JNI_CALL1(setImageSmoothing, setImageSmoothing, (jboolean)on); }
void jzAndroidCanvasSetGlobalAlpha(JNIEnv* e, float a)
{ JZ_JNI_CALL1(setGlobalAlpha, setGlobalAlpha, a); }
void jzAndroidCanvasSetFillStyle(JNIEnv* e, int argb)
{ JZ_JNI_CALL1(setFillStyle, setFillStyle, (jint)argb); }
void jzAndroidCanvasSetFillStyleId(JNIEnv* e, int id)
{ JZ_JNI_CALL1(setFillStyleId, setFillStyleId, (jint)id); }
void jzAndroidCanvasSetStrokeStyle(JNIEnv* e, int argb)
{ JZ_JNI_CALL1(setStrokeStyle, setStrokeStyle, (jint)argb); }
void jzAndroidCanvasSetLineWidth(JNIEnv* e, float w)
{ JZ_JNI_CALL1(setLineWidth, setLineWidth, w); }
void jzAndroidCanvasSetLineCap(JNIEnv* e, int cap)
{ JZ_JNI_CALL1(setLineCap, setLineCap, (jint)cap); }
void jzAndroidCanvasSetLineJoin(JNIEnv* e, int join)
{ JZ_JNI_CALL1(setLineJoin, setLineJoin, (jint)join); }
void jzAndroidCanvasSetMiterLimit(JNIEnv* e, float v)
{ JZ_JNI_CALL1(setMiterLimit, setMiterLimit, v); }
void jzAndroidCanvasSetLineDash(JNIEnv* e, const float* intervals, int count)
{
    if (!e || !JZAndroidJni::m().setLineDash)
        return;
    jfloatArray arr = e->NewFloatArray(count);
    if (count > 0) e->SetFloatArrayRegion(arr, 0, count, intervals);
    e->CallVoidMethod(JZAndroidJni::canvas2D(e), JZAndroidJni::m().setLineDash, arr);
    e->DeleteLocalRef(arr);
}
void jzAndroidCanvasBeginPath(JNIEnv* e) { JZ_JNI_CALL0(beginPath, beginPath); }
void jzAndroidCanvasClosePath(JNIEnv* e) { JZ_JNI_CALL0(closePath, closePath); }
void jzAndroidCanvasMoveTo(JNIEnv* e, float x, float y) { JZ_JNI_CALL1(moveTo, moveTo, x, y); }
void jzAndroidCanvasLineTo(JNIEnv* e, float x, float y) { JZ_JNI_CALL1(lineTo, lineTo, x, y); }
void jzAndroidCanvasBezierTo(JNIEnv* e, float a, float b, float c, float d, float e2, float f)
{ JZ_JNI_CALL1(bezierCurveTo, bezierCurveTo, a, b, c, d, e2, f); }
void jzAndroidCanvasQuadTo(JNIEnv* e, float a, float b, float c, float d)
{ JZ_JNI_CALL1(quadraticCurveTo, quadraticCurveTo, a, b, c, d); }
void jzAndroidCanvasFill(JNIEnv* e, bool evenOdd) { JZ_JNI_CALL1(fill, fill, (jboolean)evenOdd); }
void jzAndroidCanvasStroke(JNIEnv* e) { JZ_JNI_CALL0(stroke, stroke); }
void jzAndroidCanvasFillRect(JNIEnv* e, float x, float y, float w, float h)
{ JZ_JNI_CALL1(fillRect, fillRect, x, y, w, h); }
void jzAndroidCanvasStrokeRect(JNIEnv* e, float x, float y, float w, float h)
{ JZ_JNI_CALL1(strokeRect, strokeRect, x, y, w, h); }
void jzAndroidCanvasRoundRectPath(JNIEnv* e, float x, float y, float w, float h, float r)
{ JZ_JNI_CALL1(roundRectPath, roundRectPath, x, y, w, h, r); }
void jzAndroidCanvasArc(JNIEnv* e, float cx, float cy, float r, float a0, float a1)
{ JZ_JNI_CALL1(arc, arc, cx, cy, r, a0, a1); }
void jzAndroidCanvasFillEllipse(JNIEnv* e, float cx, float cy, float rx, float ry)
{ JZ_JNI_CALL1(fillEllipse, fillEllipse, cx, cy, rx, ry); }

int jzAndroidCanvasCreateLinearGradient(JNIEnv* e, float x0, float y0, float x1, float y1,
                                         const int* colors, const float* stops, int count)
{
    if (!e || !JZAndroidJni::m().createLinearGradient || count <= 0)
        return 0;
    jintArray ca = e->NewIntArray(count);
    jfloatArray sa = e->NewFloatArray(count);
    e->SetIntArrayRegion(ca, 0, count, (const jint*)colors);
    e->SetFloatArrayRegion(sa, 0, count, stops);
    jint id = e->CallIntMethod(JZAndroidJni::canvas2D(e),
                               JZAndroidJni::m().createLinearGradient,
                               x0, y0, x1, y1, ca, sa);
    e->DeleteLocalRef(ca);
    e->DeleteLocalRef(sa);
    return (int)id;
}
int jzAndroidCanvasCreateRadialGradient(JNIEnv* e, float x0, float y0, float r0,
                                         float x1, float y1, float r1,
                                         const int* colors, const float* stops, int count)
{
    if (!e || !JZAndroidJni::m().createRadialGradient || count <= 0)
        return 0;
    jintArray ca = e->NewIntArray(count);
    jfloatArray sa = e->NewFloatArray(count);
    e->SetIntArrayRegion(ca, 0, count, (const jint*)colors);
    e->SetFloatArrayRegion(sa, 0, count, stops);
    jint id = e->CallIntMethod(JZAndroidJni::canvas2D(e),
                               JZAndroidJni::m().createRadialGradient,
                               x0, y0, r0, x1, y1, r1, ca, sa);
    e->DeleteLocalRef(ca);
    e->DeleteLocalRef(sa);
    return (int)id;
}
int jzAndroidCanvasUploadRgba(JNIEnv* e, const uint8_t* rgba, int w, int h)
{
    if (!e || !JZAndroidJni::m().uploadRGBA || !rgba)
        return 0;
    const int bytes = w * h * 4;
    jbyteArray arr = e->NewByteArray(bytes);
    e->SetByteArrayRegion(arr, 0, bytes, (const jbyte*)rgba);
    jint id = e->CallIntMethod(JZAndroidJni::canvas2D(e), JZAndroidJni::m().uploadRGBA, arr, w, h);
    e->DeleteLocalRef(arr);
    return (int)id;
}
void jzAndroidCanvasDrawImage(JNIEnv* e, int id, float dx, float dy, float dw, float dh)
{ JZ_JNI_CALL1(drawImage, drawImage, (jint)id, dx, dy, dw, dh); }
void jzAndroidCanvasDrawImageSrc(JNIEnv* e, int id,
                                 float sx, float sy, float sw, float sh,
                                 float dx, float dy, float dw, float dh)
{ JZ_JNI_CALL1(drawImageSrc, drawImageSrc, (jint)id, sx, sy, sw, sh, dx, dy, dw, dh); }
void jzAndroidCanvasDrawText(JNIEnv* e, const char* text, float x, float y, float w, float h,
                             int flags, const char* font, int r, int g, int b, int a)
{
    if (!e || !JZAndroidJni::m().drawText || !text)
        return;
    jstring jt = e->NewStringUTF(text);
    jstring jf = e->NewStringUTF(font ? font : "");
    e->CallVoidMethod(JZAndroidJni::canvas2D(e), JZAndroidJni::m().drawText,
                      jt, x, y, w, h, (jint)flags, jf, r, g, b, a);
    e->DeleteLocalRef(jt);
    e->DeleteLocalRef(jf);
}

} // extern "C"

