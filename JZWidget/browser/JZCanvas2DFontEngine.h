#ifndef JZ_CANVAS2D_FONT_ENGINE_H_
#define JZ_CANVAS2D_FONT_ENGINE_H_

// ==================== 浏览器(WASM) 字体度量引擎 ====================
//
// 对称 windows/JZD2DBackend.cpp 里的 D2DFontEngine:
//   Windows   -> DirectWrite (acquireFontEngine -> JZFontMetrics::setEngine)
//   浏览器     -> 主线程 Canvas TextMetrics (本文件 -> JZFontMetrics::setEngine)
// 没有它时 JZFontMetrics 退回 estimateWidth(ASCII 0.55em / CJK 1em), 控件会被排窄、
// 文字被裁 —— 这就是"补一个获取字体大小"的那件事。
//
// 线程口径: 业务在 worker, measureText 只能在主线程跑, 所以每次"未命中的测量"是一次
//   MAIN_THREAD_EM_ASM 同步往返; JS 与 C++ 两侧都按 (fontCss, text) 缓存, 重复测量查表。
//
// 申请/释放: JZMainThreadRenderBackend::init() / destroy() 里调(每窗口一次, 引用计数),
//   与 Windows 后端在 init 里 ensureFontEngine 同款。
//
// ⚠ 只有 wasm 编; 其它平台提供空实现(误加进 Windows 源列表也不会链接报错)。

namespace jzbrowserfont {

// 注册(首次) / 注销(引用归零)；返回是否可用
bool acquire();
void release();

} // namespace jzbrowserfont

#endif // JZ_CANVAS2D_FONT_ENGINE_H_
