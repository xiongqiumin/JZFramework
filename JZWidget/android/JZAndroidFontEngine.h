#ifndef JZ_ANDROID_FONT_ENGINE_H_
#define JZ_ANDROID_FONT_ENGINE_H_

// ==================== Android 字体度量引擎 ====================
//
// 对称 browser/JZCanvas2DFontEngine(浏览器 Canvas TextMetrics) 与
// windows/JZD2DBackend.cpp 的 D2DFontEngine(DirectWrite):
//   Android -> Java android.graphics.Paint.measureText / getFontMetrics, 经 JNI 调。
//
// 没有它时 JZFontMetrics 退回 estimateWidth(ASCII 0.55em / CJK 1em): 窄字符(i/l/数字)
// 会被量宽近一倍, 行高偏小, 控件排版整体偏差 —— 这就是"补一个获取字体大小"的那件事。
//
// 线程: 测量在业务线程(JZAndroidThread)上发生, 本引擎 attach JNI 后直接调 Java 侧的
//   测量方法(Java 里用独立 Paint + 方法锁, 不碰 UI 绘制的 Paint), 不经过 UI 线程。
//   两侧都按 (size, text) / (size) 缓存, 重复测量查表。
//
// 申请/释放: JZAndroidMainThreadRenderBackend::init() / destroy()(每窗口一次, 引用计数),
//   与 Windows 在 init 里 ensureFontEngine、wasm 在 proxy init 里 acquire 同款。
//
// ⚠ 只有 Android 编; 其它平台给空实现(误加进别的平台源列表也不会链接报错)。

namespace jzandroidfont {

bool acquire();
void release();

} // namespace jzandroidfont

#endif // JZ_ANDROID_FONT_ENGINE_H_
