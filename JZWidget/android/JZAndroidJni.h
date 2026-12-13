#ifndef JZ_ANDROID_JNI_H_
#define JZ_ANDROID_JNI_H_
#include <jni.h>

#include "JZSize.h"
#include "JZRect.h"

class JZLayer;
class JZWindow;

// ==================== Android JNI 桥 (C++ <-> Java) ====================
//
// 与 browser/jz_browser_bridge.js 同定位: 平台动作的边界。Android 是双向的:
//   · Java -> C++: JNI_OnLoad 注册 nativeSurfaceCreated/nativeFrame/nativeTouch/...;
//   · C++ -> Java: 本文件提供的 jzAndroidJni*() 函数经缓存的 JZCanvas2D 实例绘制。
//
// 线程口径:
//   · JNIEnv 是**线程私有**的。业务线程要调 Java 必须先 attach(见 jzAndroidJniEnv);
//   · JZCanvas2D 的所有方法只在 UI 线程调用(nativeFrame 里), 业务线程不碰 Canvas;
//   · 渲染同步在 JZAndroidMainThreadRenderBackend 里做: 业务线程提交 JZLayer 后
//     阻塞, UI 线程 nativeFrame() 回放完成再唤醒(和 wasm 的 MAIN_THREAD_EM_ASM 同款)。
//
// 状态: 已在 Android 构建(NDK)里验证过; 本机 E:\libs\android-min 只有 SDK(打包/签名/adb), 没有 NDK —— 改这里需在带 NDK 的环境复核。
namespace JZAndroidJni {

// JNI_OnLoad 里缓存; envOut 为 nullptr 时不取环境(只查是否已加载)。
extern JavaVM* g_vm;
bool loaded();

// JNI_OnLoad 里调用: 取 JZCanvas2D 的 jclass 与所有 methodID(全局引用)。
bool initBridge(JNIEnv* e);

// 取**当前线程**的 JNIEnv: 已是 JVM 线程则直接返回; 否则 attach(daemon 方式由 JVM 决定)。
// 返回的 env 只在当前线程/当前 attach 期间有效; 若本线程原本未 attach, 用完后
// jzAndroidJniDetachCurrentThread() 释放。
JNIEnv* env();
void detachCurrentThread();

// ---- C++ -> Java: JZActivity 窗口管理 (UI 线程, 由窗口后端 create/destroy/show 调) ----
// 对称 wasm 的 jz_browser_bridge.js createWindow/destroyWindow/show/setClientSize。
// x/y = 初始位置(屏幕逻辑坐标; 本后端 deviceScale 恒为 1, 即 View 的像素口径) ——
// 与 win32/wasm 同款"一次就位", 不给就会先出现在 (0,0) 再没人纠正。
extern "C" {
void jzAndroidWindowCreate(JNIEnv* e, int handle, int windowType, int x, int y, int w, int h);
void jzAndroidWindowDestroy(JNIEnv* e, int handle);
void jzAndroidWindowShow(JNIEnv* e, int handle, bool on);
void jzAndroidWindowSetSize(JNIEnv* e, int handle, int w, int h);
void jzAndroidWindowSetPos(JNIEnv* e, int handle, int x, int y);
void jzAndroidWindowSetTop(JNIEnv* e, int handle, bool on);
// 激活 = 抬到最上 + 把键盘焦点交给这只 View(等价 wasm 桥的 activate: raiseWindow + focus)
void jzAndroidWindowActivate(JNIEnv* e, int handle);
}

// ---- C++ -> Java: JZCanvas2D.instance() 的代理(只在 UI 线程调用) ----
// 这些函数内部 FindClass/GetMethodID 且缓存, 首次调用后开销接近直接 JNI。
extern "C" {

// surface 生命周期: 按 handle 登记/清除(对称 JS 桥 canvases[id])。
void jzAndroidCanvasSetSurface(JNIEnv* e, int handle, jobject surface);
void jzAndroidCanvasClearSurface(JNIEnv* e, int handle);

// 一帧开始: 按 handle 从它的 Surface lock Canvas; endFrame 里 unlock。
void jzAndroidCanvasBeginFrame(JNIEnv* e, int handle, bool clear);
void jzAndroidCanvasEndFrame(JNIEnv* e);

// 字体度量(只读): 供业务线程的 JZFontMetrics 引擎用(见 android/JZAndroidFontEngine.cpp)。
//   measureText: text 的显示宽度(逻辑像素)
//   measureLine: out = { ascent, descent, height }, 只依赖字号
int  jzAndroidCanvasMeasureText(JNIEnv* e, int pixelSize, const char* utf8);
void jzAndroidCanvasMeasureLine(JNIEnv* e, int pixelSize, int* out);

void jzAndroidCanvasSetTransform(JNIEnv* e, float a, float b, float c, float d, float e2, float f);
void jzAndroidCanvasSave(JNIEnv* e);
void jzAndroidCanvasRestore(JNIEnv* e);
void jzAndroidCanvasClipRect(JNIEnv* e, float x, float y, float w, float h);
void jzAndroidCanvasSetImageSmoothing(JNIEnv* e, bool on);
void jzAndroidCanvasSetGlobalAlpha(JNIEnv* e, float a);
void jzAndroidCanvasSetFillStyle(JNIEnv* e, int argb);
void jzAndroidCanvasSetFillStyleId(JNIEnv* e, int id);
void jzAndroidCanvasSetStrokeStyle(JNIEnv* e, int argb);
void jzAndroidCanvasSetLineWidth(JNIEnv* e, float w);
void jzAndroidCanvasSetLineCap(JNIEnv* e, int cap);
void jzAndroidCanvasSetLineJoin(JNIEnv* e, int join);
void jzAndroidCanvasSetMiterLimit(JNIEnv* e, float v);
void jzAndroidCanvasSetLineDash(JNIEnv* e, const float* intervals, int count);

void jzAndroidCanvasBeginPath(JNIEnv* e);
void jzAndroidCanvasClosePath(JNIEnv* e);
void jzAndroidCanvasMoveTo(JNIEnv* e, float x, float y);
void jzAndroidCanvasLineTo(JNIEnv* e, float x, float y);
void jzAndroidCanvasBezierTo(JNIEnv* e, float a, float b, float c, float d, float e2, float f);
void jzAndroidCanvasQuadTo(JNIEnv* e, float a, float b, float c, float d);
void jzAndroidCanvasFill(JNIEnv* e, bool evenOdd);
void jzAndroidCanvasStroke(JNIEnv* e);
void jzAndroidCanvasFillRect(JNIEnv* e, float x, float y, float w, float h);
void jzAndroidCanvasStrokeRect(JNIEnv* e, float x, float y, float w, float h);
void jzAndroidCanvasRoundRectPath(JNIEnv* e, float x, float y, float w, float h, float r);
void jzAndroidCanvasArc(JNIEnv* e, float cx, float cy, float r, float a0, float a1);
void jzAndroidCanvasFillEllipse(JNIEnv* e, float cx, float cy, float rx, float ry);

int  jzAndroidCanvasCreateLinearGradient(JNIEnv* e, float x0, float y0, float x1, float y1,
                                          const int* colors, const float* stops, int count);
int  jzAndroidCanvasCreateRadialGradient(JNIEnv* e, float x0, float y0, float r0,
                                          float x1, float y1, float r1,
                                          const int* colors, const float* stops, int count);
int  jzAndroidCanvasUploadRgba(JNIEnv* e, const uint8_t* rgba, int w, int h);
void jzAndroidCanvasDrawImage(JNIEnv* e, int id, float dx, float dy, float dw, float dh);
void jzAndroidCanvasDrawImageSrc(JNIEnv* e, int id,
                                 float sx, float sy, float sw, float sh,
                                 float dx, float dy, float dw, float dh);
void jzAndroidCanvasDrawText(JNIEnv* e, const char* text, float x, float y, float w, float h,
                             int flags, const char* font, int r, int g, int b, int a);

} // extern "C"

} // namespace JZAndroidJni

#endif // JZ_ANDROID_JNI_H_
