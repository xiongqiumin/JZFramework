#include "JZMainThreadRenderBackend.h"

#if defined(__EMSCRIPTEN__)

#include "JZCanvas2DBackend.h"
#include "JZCanvas2DFontEngine.h"
#include "JZDisplayDevice.h"
#include "JZLayer.h"

#include <emscripten/emscripten.h>

#include <algorithm>
#include <cmath>
#include <map>

// ============================================================================
// 主线程侧: 每个 proxy 后端对应一台 JZDisplayDevice(其默认后端 = JZCanvas2DBackend)。
// 用设备而不是裸后端, 是为了复用 renderLayer(layer) 这条"回放现成绘制流"的路径
// (是否清屏由本文件的 jzMainRender 显式设置, renderLayer 不替调用方决定)。
//
// ⚠ 这些函数由 MAIN_THREAD_EM_ASM 调到, 所以**只会在浏览器主线程执行**:
//   val::call / canvas 2D / DOM 都安全; 业务线程那边一概不碰 JS。
// ============================================================================
namespace {

std::map<int, JZDisplayDevice*>& mainDevices()
{
    // 主线程独占访问, 不需要加锁
    static std::map<int, JZDisplayDevice*> m;
    return m;
}

int s_nextHandle = 0;   // 进程内唯一句柄(业务线程分配, 主线程按它查表)

} // namespace

extern "C" {

// 主线程: 建渲染目标。canvasId 指针来自业务线程的 std::string, 业务线程此刻阻塞着,
// 指针有效(共享线性内存), 这里同步读走即可。
EMSCRIPTEN_KEEPALIVE int jzMainCreate(int handle, const char* canvasId,
                                      unsigned w, unsigned h, double scale)
{
    JZDisplayDevice* dev = new JZDisplayDevice();   // 默认后端: wasm 下 = JZCanvas2DBackend
    dev->setScale((float)scale);
    dev->init((void*)canvasId, (int)w, (int)h);
    mainDevices()[handle] = dev;
    return 1;
}

// 主线程: 回放一帧。目标是窗口 canvas, 后端自己按"窗口目标整窗重绘"处理清屏。
EMSCRIPTEN_KEEPALIVE int jzMainRender(int handle, void* layer)
{
    auto it = mainDevices().find(handle);
    if (it == mainDevices().end() || !layer)
        return 0;
    it->second->renderLayer(static_cast<JZLayer*>(layer));
    return 1;
}

EMSCRIPTEN_KEEPALIVE void jzMainResize(int handle, unsigned w, unsigned h)
{
    auto it = mainDevices().find(handle);
    if (it != mainDevices().end())
        it->second->resize((int)w, (int)h);
}

EMSCRIPTEN_KEEPALIVE void jzMainDestroy(int handle)
{
    auto it = mainDevices().find(handle);
    if (it == mainDevices().end())
        return;
    delete it->second;                 // ~JZDisplayDevice -> backend->destroy()
    mainDevices().erase(it);
}

} // extern "C"

// ==================== 业务线程侧 (proxy) ====================

JZMainThreadRenderBackend::JZMainThreadRenderBackend(std::string canvasId)
    : m_canvasId(std::move(canvasId))
{
}

JZMainThreadRenderBackend::~JZMainThreadRenderBackend()
{
    destroy();
}

bool JZMainThreadRenderBackend::init(JZDisplayDevice* device, void* target,
                                     unsigned physicalW, unsigned physicalH)
{
    if (target)
        m_canvasId = static_cast<const char*>(target);
    m_w = physicalW;
    m_h = physicalH;
    m_scale = device ? device->scale() : 1.0f;
    if (m_handle == 0)
        m_handle = ++s_nextHandle;   // destroy 后重新 init 时沿用原句柄

    // 同步: 主线程建好渲染目标才返回。字符串指针在调用期间有效(本线程此刻阻塞)。
    const int ok = MAIN_THREAD_EM_ASM_INT({
        return _jzMainCreate($0, $1, $2, $3, $4);
    }, m_handle, m_canvasId.c_str(), (int)m_w, (int)m_h, (double)m_scale);

    m_created = (ok != 0);

    // 字体度量引擎(引用计数): 对称 Windows 后端在 init 里 ensureFontEngine。
    // 没有它 JZFontMetrics 只能用 estimateWidth 估算, 控件会被排窄、文字被裁。
    if (m_created)
        jzbrowserfont::acquire();
    return m_created;
}

void JZMainThreadRenderBackend::destroy()
{
    if (!m_created)
        return;
    MAIN_THREAD_EM_ASM({
        _jzMainDestroy($0);
    }, m_handle);
    m_created = false;
    jzbrowserfont::release();
}

void JZMainThreadRenderBackend::render(JZLayer* layer)
{
    if (!m_created || !layer)
        return;
    // 业务线程在这里阻塞, 直到主线程把这一帧画到 canvas 上 —— 所以 layer 内容不会被并发改写。
    MAIN_THREAD_EM_ASM({
        _jzMainRender($0, $1);
    }, m_handle, layer);

    // 与其它后端一致: 回放完清空任务 (主线程的 JZCanvas2DBackend 也会清, 这里兜底)。
    layer->clearTasks();
}

void JZMainThreadRenderBackend::resizeSwapChain(unsigned physicalW, unsigned physicalH)
{
    if (!m_created)
        return;
    m_w = physicalW;
    m_h = physicalH;
    MAIN_THREAD_EM_ASM({
        _jzMainResize($0, $1, $2);
    }, m_handle, (int)m_w, (int)m_h);
}

void JZMainThreadRenderBackend::rebuildFonts()
{
    // canvas 2D 的字体由每次调用的 CSS font 字符串决定, 没有需要重建的字体缓存。
}

JZSize JZMainThreadRenderBackend::targetSize() const
{
    const float s = (m_scale > 0.0f) ? m_scale : 1.0f;
    return JZSize((int)std::lround((double)m_w / s), (int)std::lround((double)m_h / s));
}

#else // !__EMSCRIPTEN__

// 非 wasm 构建: 空实现(本文件只在 EMSCRIPTEN 分支参与编译, 见 JZWidget.cmake)。

JZMainThreadRenderBackend::JZMainThreadRenderBackend(std::string canvasId)
    : m_canvasId(std::move(canvasId))
{
}

JZMainThreadRenderBackend::~JZMainThreadRenderBackend() = default;

bool JZMainThreadRenderBackend::init(JZDisplayDevice*, void*, unsigned, unsigned) { return false; }
void JZMainThreadRenderBackend::destroy() {}
void JZMainThreadRenderBackend::render(JZLayer*) {}
void JZMainThreadRenderBackend::resizeSwapChain(unsigned, unsigned) {}
void JZMainThreadRenderBackend::rebuildFonts() {}
JZSize JZMainThreadRenderBackend::targetSize() const { return JZSize(); }

#endif // __EMSCRIPTEN__
