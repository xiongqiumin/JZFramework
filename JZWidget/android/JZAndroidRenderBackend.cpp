// ==================== Android 渲染后端: JZDrawTask -> Java Canvas2D 桥 ====================
//
// 结构对齐 browser/JZCanvas2DBackend.cpp 的 replayTask, 只把 val::call 换成 jzAndroidCanvas*。
// 状态: 已在 Android 构建(NDK)里验证过; 本机 E:\libs\android-min 只有 SDK(打包/签名/adb), 没有 NDK —— 改这里需在带 NDK 的环境复核。
#include "JZAndroidRenderBackend.h"

#include "JZAndroidJni.h"
#include "JZBrush.h"
#include "JZDisplayDevice.h"
#include "JZDrawTask.h"
#include "JZImage.h"
#include "JZLayer.h"
#include "JZPainterPath.h"
#include "JZPen.h"
#include "JZPixmap.h"
#include "JZPixmapInternal.h"   // 像素布局/版本号: 平台实现边界(不对外)

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

// 画布桥函数都在 JZAndroidJni 命名空间里(见 JZAndroidJni.h)。
using namespace JZAndroidJni;

namespace {

using JNIEnvPtr = JNIEnv*;

// Android ARGB_8888 打包(与 Java 侧 JZCanvas2D.setFillStyle 同口径)。
int argb(const JZColor& c, double alphaScale = 1.0)
{
    int a = (int)std::lround((double)c.alpha() * alphaScale);
    a = std::max(0, std::min(255, a));
    return (a << 24) | ((int)c.red() << 16) | ((int)c.green() << 8) | (int)c.blue();
}

std::string fontCss(const JZFont& f)
{
    std::string s = std::to_string(f.size()) + "px ";
    s += f.family().empty() ? "sans-serif" : f.family();
    return s;
}

int capCode(JZPen::Cap c)
{
    return c == JZPen::RoundCap ? 1 : c == JZPen::SquareCap ? 2 : 0;
}
int joinCode(JZPen::Join j)
{
    return j == JZPen::RoundJoin ? 1 : j == JZPen::BevelJoin ? 2 : 0;
}

} // namespace

JZAndroidRenderBackend::JZAndroidRenderBackend() = default;
JZAndroidRenderBackend::~JZAndroidRenderBackend() = default;

bool JZAndroidRenderBackend::addDrawFunc(JZShaderId id, JZDrawFunc func)
{
    m_drawFuncs[id] = func;
    return true;
}
void JZAndroidRenderBackend::removeDrawFunc(JZShaderId id) { m_drawFuncs.erase(id); }

bool JZAndroidRenderBackend::init(JZDisplayDevice* device, void*,
                                  unsigned physicalW, unsigned physicalH)
{
    m_device = device;
    m_w = physicalW;
    m_h = physicalH;
    m_scale = device ? device->scale() : 1.0f;
    resetState();
    return true;
}

void JZAndroidRenderBackend::destroy()
{
    m_imageTextures.clear();
    m_pixmapTextures.clear();
    m_device = nullptr;
}

void JZAndroidRenderBackend::resizeSwapChain(unsigned physicalW, unsigned physicalH)
{
    m_w = physicalW;
    m_h = physicalH;
}

void JZAndroidRenderBackend::rebuildFonts() {}

JZSize JZAndroidRenderBackend::targetSize() const
{
    const float s = m_scale > 0.0f ? m_scale : 1.0f;
    return JZSize((int)(m_w / s), (int)(m_h / s));
}

void JZAndroidRenderBackend::resetState()
{
    m_state = StreamState();
    m_stateStack.clear();
    m_changeSaves = 0;
}

void JZAndroidRenderBackend::applyOpacity(JNIEnvPtr e, uint8_t opacity, uint8_t taskAlpha)
{
    // 每任务的不透明度 * 绘制流 alpha; Canvas2D 桥只暴露 setGlobalAlpha。
    const double a = (double)opacity / 255.0 * (double)taskAlpha / 255.0;
    jzAndroidCanvasSetGlobalAlpha(e, (float)a);
}

void JZAndroidRenderBackend::setPen(JNIEnvPtr e)
{
    jzAndroidCanvasSetStrokeStyle(e, argb(m_state.pen.color()));
    jzAndroidCanvasSetLineWidth(e, (float)m_state.pen.width());
    jzAndroidCanvasSetLineCap(e, capCode(m_state.pen.capStyle()));
    jzAndroidCanvasSetLineJoin(e, joinCode(m_state.pen.joinStyle()));
    jzAndroidCanvasSetMiterLimit(e, (float)m_state.pen.miterLimit());
}

void JZAndroidRenderBackend::applyWorldTransform(JNIEnvPtr e)
{
    // JZMatrix2D(标准 3x3, 行主序) -> Canvas 的 setTransform(a,b,c,d,e,f)
    // (与 JZCanvas2DBackend::applyWorldTransform 同口径, 含框架的放置偏移 ox/oy)。
    const auto& m = m_state.matrix;
    float a = (float)m.at(0, 0), b = (float)m.at(1, 0);
    float c = (float)m.at(0, 1), d = (float)m.at(1, 1);
    float tx = (float)(m.at(0, 2) + m_state.ox), ty = (float)(m.at(1, 2) + m_state.oy);
    jzAndroidCanvasSetTransform(e, a, b, c, d, tx, ty);
}

void JZAndroidRenderBackend::applyClipAndTransform(JNIEnvPtr e, bool isPush)
{
    (void)isPush;
    if (!m_state.clip.isEmpty())
        jzAndroidCanvasClipRect(e, (float)m_state.clip.x(), (float)m_state.clip.y(),
                                (float)m_state.clip.width(), (float)m_state.clip.height());
    applyWorldTransform(e);
}

void JZAndroidRenderBackend::pushStreamState(const JZDrawPushTask* t)
{
    m_stateStack.push_back(m_state);
    m_state.pen = t->pen;
    m_state.brush = t->brush;
    m_state.font = t->font;
    m_state.clip = t->clip;
    m_state.matrix = t->matrix;
    m_state.ox = t->ox;
    m_state.oy = t->oy;
    m_state.smooth = t->smoothPixmap;
}

void JZAndroidRenderBackend::popStreamState()
{
    if (m_stateStack.empty())
        return;
    m_state = m_stateStack.back();
    m_stateStack.pop_back();
}

int JZAndroidRenderBackend::textureFor(JNIEnvPtr e, const JZImageData* data)
{
    if (!data || !data->pixels())
        return 0;
    auto it = m_imageTextures.find(data);
    if (it != m_imageTextures.end() && it->second != 0)
        return it->second;
    const int id = jzAndroidCanvasUploadRgba(e, data->pixels(), data->width(), data->height());
    m_imageTextures[data] = id;
    return id;
}

int JZAndroidRenderBackend::textureFor(JNIEnvPtr e, const JZPixmapData* data)
{
    if (!data || data->width() <= 0 || data->height() <= 0)
        return 0;

    // ⚠ 平台的 JZPixmap 是"预乘 32bpp(B,G,R,A)", 不能直接当 RGBA 喂给 uploadRGBA:
    //   那样红蓝会反、半透明还会被二次预乘。走 toRgba 转成非预乘 RGBA 再上传。
    //   另外帧缓冲型 pixmap(虚拟桌面/滚屏缓冲)的内容每帧都在变, 必须看版本号, 只按
    //   指针缓存会一直显示第一帧。
    const uint64_t revision = JZPixmapAccess::revision(data);
    auto it = m_pixmapTextures.find(data);
    if (it != m_pixmapTextures.end() && it->second.id != 0 && it->second.revision == revision)
        return it->second.id;

    const std::vector<uint8_t> rgba = JZPixmapAccess::toRgba(data);
    if (rgba.empty())
        return 0;
    const int id = jzAndroidCanvasUploadRgba(e, rgba.data(), data->width(), data->height());
    m_pixmapTextures[data] = PixmapTexture{ id, revision };
    return id;
}

void JZAndroidRenderBackend::replayTask(JNIEnvPtr e, const std::shared_ptr<JZDrawTask>& t)
{
    if (!t)
        return;
    applyOpacity(e, t->opacity, 255);

    switch (t->type) {
    case JZDrawTask::Line: {
        auto* d = static_cast<const JZLineTask*>(t.get());
        setPen(e);
        jzAndroidCanvasBeginPath(e);
        jzAndroidCanvasMoveTo(e, (float)d->x1, (float)d->y1);
        jzAndroidCanvasLineTo(e, (float)d->x2, (float)d->y2);
        jzAndroidCanvasStroke(e);
        break;
    }
    case JZDrawTask::Rect: {
        auto* d = static_cast<const JZFillRectTask*>(t.get());
        jzAndroidCanvasSetFillStyle(e, argb(d->color));
        if (d->radius > 0) {
            jzAndroidCanvasRoundRectPath(e, (float)d->area.x(), (float)d->area.y(),
                                         (float)d->area.width(), (float)d->area.height(),
                                         (float)d->radius);
            jzAndroidCanvasFill(e, false);
        } else {
            jzAndroidCanvasFillRect(e, (float)d->area.x(), (float)d->area.y(),
                                    (float)d->area.width(), (float)d->area.height());
        }
        break;
    }
    case JZDrawTask::Border: {
        auto* d = static_cast<const JZBorderTask*>(t.get());
        setPen(e);
        if (d->radius > 0) {
            jzAndroidCanvasRoundRectPath(e, (float)d->area.x(), (float)d->area.y(),
                                         (float)d->area.width(), (float)d->area.height(),
                                         (float)d->radius);
            jzAndroidCanvasStroke(e);
        } else {
            jzAndroidCanvasStrokeRect(e, (float)d->area.x(), (float)d->area.y(),
                                      (float)d->area.width(), (float)d->area.height());
        }
        break;
    }
    case JZDrawTask::Arc: {
        auto* d = static_cast<const JZArcTask*>(t.get());
        setPen(e);
        jzAndroidCanvasBeginPath(e);
        jzAndroidCanvasArc(e, (float)d->arcCx, (float)d->arcCy, (float)d->arcRadius,
                           (float)d->arcStartAngle / 10.0f * 3.14159265f / 180.0f,
                           (float)d->arcEndAngle / 10.0f * 3.14159265f / 180.0f);
        jzAndroidCanvasStroke(e);
        break;
    }
    case JZDrawTask::Text: {
        auto* d = static_cast<const JZTextTask*>(t.get());
        jzAndroidCanvasDrawText(e, d->text.c_str(), (float)d->area.x(), (float)d->area.y(),
                                (float)d->area.width(), (float)d->area.height(), d->flags,
                                fontCss(m_state.font).c_str(),
                                (int)m_state.pen.color().red(), (int)m_state.pen.color().green(),
                                (int)m_state.pen.color().blue(),
                                (int)std::lround((double)m_state.pen.color().alpha() * t->opacity / 255.0));
        break;
    }
    case JZDrawTask::Image: {
        auto* d = static_cast<const JZImageTask*>(t.get());
        const int id = textureFor(e, d->image.get());
        if (id == 0) break;
        jzAndroidCanvasSetImageSmoothing(e, d->smooth);
        jzAndroidCanvasDrawImage(e, id, (float)d->area.x(), (float)d->area.y(),
                                 (float)d->area.width(), (float)d->area.height());
        break;
    }
    case JZDrawTask::Pixmap: {
        auto* d = static_cast<const JZPixmapTask*>(t.get());
        const int id = textureFor(e, d->pixmap.get());
        if (id == 0) break;
        jzAndroidCanvasSetImageSmoothing(e, d->smooth);
        if (d->source.isEmpty()) {
            jzAndroidCanvasDrawImage(e, id, (float)d->area.x(), (float)d->area.y(),
                                     (float)d->area.width(), (float)d->area.height());
        } else {
            jzAndroidCanvasDrawImageSrc(e, id, (float)d->source.x(), (float)d->source.y(),
                                        (float)d->source.width(), (float)d->source.height(),
                                        (float)d->area.x(), (float)d->area.y(),
                                        (float)d->area.width(), (float)d->area.height());
        }
        break;
    }
    case JZDrawTask::Path: {
        auto* d = static_cast<const JZPathTask*>(t.get());
        jzAndroidCanvasBeginPath(e);
        for (const JZPainterPath::Element& el : d->path.elements()) {
            switch (el.type) {
            case JZPainterPath::Move:  jzAndroidCanvasMoveTo(e, (float)el.d[0], (float)el.d[1]); break;
            case JZPainterPath::Line:  jzAndroidCanvasLineTo(e, (float)el.d[0], (float)el.d[1]); break;
            case JZPainterPath::Cubic: jzAndroidCanvasBezierTo(e, (float)el.d[0], (float)el.d[1], (float)el.d[2],
                                                              (float)el.d[3], (float)el.d[4], (float)el.d[5]); break;
            case JZPainterPath::Quad:  jzAndroidCanvasQuadTo(e, (float)el.d[0], (float)el.d[1], (float)el.d[2], (float)el.d[3]); break;
            case JZPainterPath::Close: jzAndroidCanvasClosePath(e); break;
            }
        }
        if (d->fill) {
            jzAndroidCanvasSetFillStyle(e, d->fillColor.isSome() ? argb(d->fillColor.value()) : argb(JZColor()));
            jzAndroidCanvasFill(e, d->evenOdd);
        }
        if (d->stroke) {
            setPen(e);
            jzAndroidCanvasStroke(e);
        }
        break;
    }
    case JZDrawTask::Push:
        pushStreamState(static_cast<const JZDrawPushTask*>(t.get()));
        applyClipAndTransform(e, true);
        break;
    case JZDrawTask::Change: {
        auto* d = static_cast<const JZDrawChangeTask*>(t.get());
        if (d->pen.isSome())    m_state.pen = d->pen.value();
        if (d->brush.isSome())  m_state.brush = d->brush.value();
        if (d->font.isSome())   m_state.font = d->font.value();
        if (d->smoothPixmap.isSome()) m_state.smooth = d->smoothPixmap.value();
        if (d->matrix.isSome()) { m_state.matrix = d->matrix.value(); applyWorldTransform(e); }
        if (d->clip.isSome())   { m_state.clip = d->clip.value(); applyClipAndTransform(e, false); }
        break;
    }
    case JZDrawTask::Pop:
        popStreamState();
        applyClipAndTransform(e, false);
        break;
    case JZDrawTask::FillEllipse: {
        auto* d = static_cast<const JZFillEllipseTask*>(t.get());
        jzAndroidCanvasSetFillStyle(e, argb(d->color));
        jzAndroidCanvasFillEllipse(e, (float)(d->area.x() + d->area.width() * 0.5),
                                   (float)(d->area.y() + d->area.height() * 0.5),
                                   (float)(d->area.width() * 0.5),
                                   (float)(d->area.height() * 0.5));
        break;
    }
    case JZDrawTask::VertexBatch: {
        // 与 JZCanvas2DBackend 同款: 只接 Solid shader, 每个三角形退化成 fillPath。
        auto* d = static_cast<const JZVertexBatchTask*>(t.get());
        if (d->shader != JZShaderSolid) break;
        const JZVertex* vs = reinterpret_cast<const JZVertex*>(d->vertex.constData());
        const int n = std::min(d->vertexCount, d->vertex.size() / (int)sizeof(JZVertex));
        for (int i = 0; i + 2 < n; i += 3) {
            int r = 0, g = 0, b = 0, a = 0;
            for (int k = 0; k < 3; ++k) {
                r += vs[i + k].color.red();
                g += vs[i + k].color.green();
                b += vs[i + k].color.blue();
                a += (int)((double)vs[i + k].color.alpha() * vs[i + k].opacity / 255.0);
            }
            jzAndroidCanvasSetFillStyle(e, (std::max(0, std::min(255, a / 3)) << 24) |
                                           ((r / 3) << 16) | ((g / 3) << 8) | (b / 3));
            jzAndroidCanvasBeginPath(e);
            jzAndroidCanvasMoveTo(e, (float)vs[i].pos.x(), (float)vs[i].pos.y());
            jzAndroidCanvasLineTo(e, (float)vs[i + 1].pos.x(), (float)vs[i + 1].pos.y());
            jzAndroidCanvasLineTo(e, (float)vs[i + 2].pos.x(), (float)vs[i + 2].pos.y());
            jzAndroidCanvasClosePath(e);
            jzAndroidCanvasFill(e, false);
        }
        break;
    }
    case JZDrawTask::Shader: {
        auto* d = static_cast<const JZShaderTask*>(t.get());
        auto it = m_drawFuncs.find(d->shader);
        if (it != m_drawFuncs.end() && it->second)
            it->second(this, d->input.constData(), d->input.size());
        break;
    }
    default:
        break;
    }
}

void JZAndroidRenderBackend::render(JZLayer* layer)
{
    if (!layer || m_handle == 0)
        return;
    JNIEnv* e = JZAndroidJni::env();   // UI 线程已 attach, 直接复用
    if (!e)
        return;

    resetState();
    jzAndroidCanvasBeginFrame(e, m_handle, true);   // 按 handle 从它的 Surface lock Canvas
    m_inReplay = true;
    for (const auto& t : layer->tasks())
        replayTask(e, t);
    m_inReplay = false;
    jzAndroidCanvasEndFrame(e);
    layer->clearTasks();
}

void JZAndroidRenderBackend::replayLayerInCurrentStream(JZLayer* layer)
{
    if (!layer || !m_inReplay || m_nestedReplay)
        return;
    m_nestedReplay = true;
    JNIEnv* e = JZAndroidJni::env();
    if (e) {
        for (const auto& t : layer->tasks())
            replayTask(e, t);
    }
    m_nestedReplay = false;
}

// ==================== UI 线程静态入口 ====================
namespace {
// 每窗口一个 backend(device): 纹理缓存按窗口独立, 对齐 wasm 的 mainDevices()[handle]。
struct UiRenderTarget
{
    JZAndroidRenderBackend* backend = nullptr;
    JZDisplayDevice* device = nullptr;
};
std::map<int, UiRenderTarget>& uiTargets()
{
    static std::map<int, UiRenderTarget> m;
    return m;
}
}

void jzAndroidRenderLayer(JNIEnv* e, int handle, JZLayer* layer)
{
    (void)e;
    UiRenderTarget& t = uiTargets()[handle];
    if (!t.backend) {
        t.backend = new JZAndroidRenderBackend();
        t.backend->setHandle(handle);
        t.device = new JZDisplayDevice();
        t.device->setRenderBackend(t.backend);
        t.device->init(nullptr, 1, 1);   // 尺寸无关: 只用 backend 回放 drawTask 到 Surface
    }
    t.backend->render(layer);
}

// 窗口销毁时清掉它的 UI 渲染目标(纹理缓存), 由 JZAndroidJniNative 调。
void jzAndroidReleaseRenderTarget(int handle)
{
    auto it = uiTargets().find(handle);
    if (it == uiTargets().end())
        return;
    delete it->second.device;   // device 析构会 delete backend
    uiTargets().erase(it);
}

