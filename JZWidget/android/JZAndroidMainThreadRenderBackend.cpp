// ==================== 业务线程 proxy -> UI 线程回放 ====================
// 对称 browser/JZMainThreadRenderBackend.cpp, 同步机制换成条件变量(见 JZAndroidRenderSync.h)。
// ⚠ 尚未编译验证(本机无 NDK)。
#include "JZAndroidMainThreadRenderBackend.h"

#if defined(__ANDROID__)

#include "JZAndroidRenderSync.h"
#include "JZDisplayDevice.h"

JZAndroidMainThreadRenderBackend::JZAndroidMainThreadRenderBackend() = default;
JZAndroidMainThreadRenderBackend::~JZAndroidMainThreadRenderBackend() = default;

bool JZAndroidMainThreadRenderBackend::init(JZDisplayDevice* device, void*,
                                            unsigned physicalW, unsigned physicalH)
{
    m_w = physicalW;
    m_h = physicalH;
    m_scale = device ? device->scale() : 1.0f;
    m_created = true;   // UI 线程的渲染目标由 JZAndroidWindowBackend::create() 装配
    return m_created;
}

void JZAndroidMainThreadRenderBackend::destroy()
{
    m_created = false;
}

void JZAndroidMainThreadRenderBackend::render(JZLayer* layer)
{
    if (!m_created || !layer)
        return;
    // 业务线程在这里阻塞, 直到 UI 线程把这一帧画到本窗口的 Surface 上 —— layer 不被并发改写。
    jzAndroidSubmitFrame(m_handle, layer);
    // 与 JZCanvas2DBackend::render 一致: 回放完清空任务(UI 侧也会清, 这里兜底)。
    layer->clearTasks();
}

void JZAndroidMainThreadRenderBackend::resizeSwapChain(unsigned physicalW, unsigned physicalH)
{
    m_w = physicalW;
    m_h = physicalH;
    // UI 线程的 device->resize() 由 nativeSurfaceChanged 触发(见 JZAndroidJniNative.cpp)。
}

void JZAndroidMainThreadRenderBackend::rebuildFonts()
{
    // 字体由每次 drawText 的 font 字符串决定, 没有需要重建的缓存。
}

JZSize JZAndroidMainThreadRenderBackend::targetSize() const
{
    const float s = (m_scale > 0.0f) ? m_scale : 1.0f;
    return JZSize((int)(m_w / s), (int)(m_h / s));
}

#endif // __ANDROID__
