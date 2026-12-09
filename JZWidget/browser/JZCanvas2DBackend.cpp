#include "JZCanvas2DBackend.h"

#include "JZDrawTask.h"
#include "JZDisplayDevice.h"   // device->scale() 等: 不能用前置声明
#include "JZImage.h"
#include "JZLayer.h"           // JZLayer 的成员访问(层尺寸/裁剪) 同理
#include "JZPixmap.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#if defined(__EMSCRIPTEN__)
#include <emscripten/emscripten.h>
// typed_memory_view 现在由 val.h 提供; 旧版单独的头 <emscripten/typed_memory_view.h>
// 在 emsdk 7.x 里已经不存在(照旧 include 会 fatal error: file not found)。
#include <emscripten/val.h>

using emscripten::val;

namespace {

val bridge()
{
    return val::global("JZCanvas2D");
}

std::string rgbaCss(const JZColor& c, double alphaScale = 1.0)
{
    char buf[80];
    std::snprintf(buf, sizeof(buf), "rgba(%d,%d,%d,%.4f)",
                  (int)c.red(), (int)c.green(), (int)c.blue(),
                  (double)c.alpha() / 255.0 * alphaScale);
    return std::string(buf);
}

val colorVal(const JZColor& c, double alphaScale = 1.0)
{
    return val(rgbaCss(c, alphaScale));
}

std::string fontCss(const JZFont& f)
{
    std::string s;
    if (f.bold())   s += "bold ";
    if (f.italic()) s += "italic ";
    s += std::to_string(f.size()) + "px ";
    s += f.family().empty() ? "sans-serif" : f.family();
    return s;
}

// 返回 std::string 而不是 const char*: embind 的 val::call 不接受隐式绑定裸指针
// (wire.h: "Implicitly binding raw pointers is illegal")。
std::string capName(JZPen::Cap c)
{
    switch (c) {
    case JZPen::RoundCap:  return "round";
    case JZPen::SquareCap: return "square";
    default:               return "butt";
    }
}

std::string joinName(JZPen::Join j)
{
    switch (j) {
    case JZPen::RoundJoin: return "round";
    case JZPen::BevelJoin: return "bevel";
    default:               return "miter";
    }
}

void setPen(const JZPen& pen, double alphaScale = 1.0)
{
    bridge().call<void>("setStrokeStyle", rgbaCss(pen.color(), alphaScale));
    bridge().call<void>("setLineWidth", (double)pen.width());
    bridge().call<void>("setLineCap", capName(pen.capStyle()));
    bridge().call<void>("setLineJoin", joinName(pen.joinStyle()));
    bridge().call<void>("setMiterLimit", pen.miterLimit());

    val dash = val::array();
    const double w = (double)pen.width();
    auto push2 = [&](double a, double b) {
        dash.call<void>("push", a * w);
        dash.call<void>("push", b * w);
    };
    switch (pen.style()) {
    case JZPen::Dash:       push2(4, 2); break;
    case JZPen::Dot:        push2(1, 2); break;
    case JZPen::DashDot:    push2(4, 2); push2(1, 2); break;
    case JZPen::DashDotDot: push2(4, 2); push2(1, 2); push2(1, 2); break;
    case JZPen::CustomDash:
        for (double d : pen.dashPattern())
            dash.call<void>("push", std::max(0.01, d) * w);
        break;
    default: break;
    }
    bridge().call<void>("setLineDash", dash);
}

val stopsArray(const std::vector<JZGradientStop>& stops)
{
    val arr = val::array();
    for (const JZGradientStop& s : stops) {
        val e = val::array();
        e.call<void>("push", std::min(1.0, std::max(0.0, s.pos)));
        e.call<void>("push", (int)s.color.red());
        e.call<void>("push", (int)s.color.green());
        e.call<void>("push", (int)s.color.blue());
        e.call<void>("push", (double)s.color.alpha() / 255.0);
        arr.call<void>("push", e);
    }
    return arr;
}

val styleFromBrush(const JZBrush& b, double alphaScale = 1.0)
{
    if (b.style() == JZBrush::LinearGradient && b.gradientStops().size() >= 2) {
        return bridge().call<val>("createLinearGradient",
                                  (double)b.gradientFrom().x(), (double)b.gradientFrom().y(),
                                  (double)b.gradientTo().x(),   (double)b.gradientTo().y(),
                                  stopsArray(b.gradientStops()));
    }
    if (b.style() == JZBrush::RadialGradient && b.gradientStops().size() >= 2) {
        // Canvas2D 径向渐变必须是同心圆；用 rx 当半径，ry 忽略（原型近似）。
        double cx = (double)b.gradientCenter().x();
        double cy = (double)b.gradientCenter().y();
        double r  = std::max(1.0, b.gradientRadiusX());
        return bridge().call<val>("createRadialGradient",
                                  cx, cy, 0.0, cx, cy, r,
                                  stopsArray(b.gradientStops()));
    }
    // Texture 原型阶段不上传 pattern，退回兜底色。
    return colorVal(b.color(), alphaScale * (double)b.opacity() / 255.0);
}

int uploadRGBA(const uint8_t* px, int w, int h)
{
    // typed_memory_view 在 emscripten 命名空间里(不像 val 那样能靠 using 引进来);
    // 新版 emsdk 没有独立的 typed_memory_view.h, 由 val.h 提供。
    val view = emscripten::val(
        emscripten::typed_memory_view((size_t)w * h * 4, const_cast<uint8_t*>(px)));
    return bridge().call<int>("uploadRGBA", view, w, h);
}

// JZPixmap 是 32bppPARGB: B,G,R,A 且 R/G/B 已预乘。
// Canvas ImageData 要 RGBA 直 alpha，这里反预乘一次并缓存为纹理。
std::vector<uint8_t> pargbToRgba(const uint8_t* src, int w, int h)
{
    std::vector<uint8_t> out((size_t)w * h * 4, 0);
    if (!src) return out;
    for (size_t i = 0; i < (size_t)w * h; ++i) {
        const uint8_t b = src[i * 4 + 0];
        const uint8_t g = src[i * 4 + 1];
        const uint8_t r = src[i * 4 + 2];
        const uint8_t a = src[i * 4 + 3];
        uint8_t rr = 0, gg = 0, bb = 0;
        if (a != 0) {
            rr = (uint8_t)std::min(255, (int)r * 255 / a);
            gg = (uint8_t)std::min(255, (int)g * 255 / a);
            bb = (uint8_t)std::min(255, (int)b * 255 / a);
        }
        out[i * 4 + 0] = rr;
        out[i * 4 + 1] = gg;
        out[i * 4 + 2] = bb;
        out[i * 4 + 3] = a;
    }
    return out;
}

} // namespace

JZCanvas2DBackend::JZCanvas2DBackend()
{
    resetState();
}

JZCanvas2DBackend::~JZCanvas2DBackend()
{
    destroy();
}

void JZCanvas2DBackend::resetState()
{
    m_state = StreamState();
    // clip 的口径是**逻辑像素**(绘制任务里的坐标都是逻辑的), 不是渲染目标的物理尺寸 ——
    // 直接拿 m_w/m_h 会让 clip 在 DPR>1 时偏小(m_scale 只能乘一次)。
    const float s = m_scale > 0.0f ? m_scale : 1.0f;
    m_state.clip = JZRect(0, 0, (int)std::lround(m_w / s), (int)std::lround(m_h / s));
    m_stateStack.clear();
    m_changeSaves = 0;
}

bool JZCanvas2DBackend::init(JZDisplayDevice* device, void* target,
                             unsigned physicalW, unsigned physicalH)
{
    m_device = device;
    m_w = physicalW;
    m_h = physicalH;
    m_scale = device ? device->scale() : 1.0f;
    m_offscreen = (target == nullptr);

    bool ok = false;
    if (m_offscreen) {
        m_canvasId = "__jz2d_offscreen_" + std::to_string(++m_nextCanvasId);
        ok = bridge().call<bool>("initOffscreen", m_canvasId, (int)m_w, (int)m_h);
    } else {
        m_canvasId = static_cast<const char*>(target);
        ok = bridge().call<bool>("init", m_canvasId, (int)m_w, (int)m_h);
    }
    if (!ok)
        return false;

    m_framePixels.assign((size_t)m_w * m_h * 4, 0);
    resetState();
    return true;
}

void JZCanvas2DBackend::destroy()
{
    if (!m_canvasId.empty())
        bridge().call<void>("destroy", m_canvasId);
    m_canvasId.clear();
    m_imageTextures.clear();
    m_pixmapTextures.clear();
}

void JZCanvas2DBackend::resizeSwapChain(unsigned physicalW, unsigned physicalH)
{
    if (m_w == physicalW && m_h == physicalH)
        return;
    m_w = physicalW;
    m_h = physicalH;
    bridge().call<void>("resize", m_canvasId, (int)m_w, (int)m_h);
    m_framePixels.assign((size_t)m_w * m_h * 4, 0);
    resetState();
}

void JZCanvas2DBackend::rebuildFonts()
{
    // 浏览器字体由 CSS font 字符串即时决定，无需缓存重建。
}

JZSize JZCanvas2DBackend::targetSize() const
{
    const float s = m_scale > 0.0f ? m_scale : 1.0f;
    return JZSize((int)std::lround(m_w / s), (int)std::lround(m_h / s));
}

void JZCanvas2DBackend::applyWorldTransform()
{
    const double s = m_scale;
    const double a = s * m_state.matrix.at(0, 0);
    const double b = s * m_state.matrix.at(1, 0);
    const double c = s * m_state.matrix.at(0, 1);
    const double d = s * m_state.matrix.at(1, 1);
    const double e = s * (m_state.matrix.at(0, 2) + m_state.ox);
    const double f = s * (m_state.matrix.at(1, 2) + m_state.oy);
    bridge().call<void>("setTransform", a, b, c, d, e, f);
    bridge().call<void>("setImageSmoothing", m_state.smooth);
}

void JZCanvas2DBackend::applyClipAndTransform(bool isPush)
{
    bridge().call<void>("save");
    // clip 的口径是 JZPainter 的**逻辑**显示坐标; Canvas 的 clip() 受当前变换影响,
    // 所以先在单位矩阵下施加, 再切回世界变换 —— 单位矩阵下坐标就是物理像素,
    // 必须自己乘 m_scale(否则 DPR>1 时裁切区只有 1/scale, 右侧/下方一片未绘制)。
    bridge().call<void>("setTransform", 1.0, 0.0, 0.0, 1.0, 0.0, 0.0);
    const JZRect& r = m_state.clip;
    if (!r.isEmpty()) {
        const double s = m_scale > 0.0f ? (double)m_scale : 1.0;
        bridge().call<void>("clipRect", (double)r.x() * s, (double)r.y() * s,
                            (double)r.width() * s, (double)r.height() * s);
    }
    applyWorldTransform();
    if (!isPush)
        ++m_changeSaves;
}

void JZCanvas2DBackend::pushStreamState(const JZDrawPushTask* t)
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
    m_changeSaves = 0;
    applyClipAndTransform(true);
}

void JZCanvas2DBackend::popStreamState()
{
    const int saves = 1 + m_changeSaves;
    for (int i = 0; i < saves; ++i)
        bridge().call<void>("restore");
    m_changeSaves = 0;
    if (!m_stateStack.empty()) {
        m_state = m_stateStack.back();
        m_stateStack.pop_back();
    }
}

int JZCanvas2DBackend::textureFor(const JZImageData* data)
{
    if (!data || data->width() <= 0 || data->height() <= 0 || !data->pixels())
        return 0;
    auto it = m_imageTextures.find(data);
    if (it != m_imageTextures.end() && it->second.id != 0)
        return it->second.id;
    const int id = uploadRGBA(data->pixels(), data->width(), data->height());
    m_imageTextures[data] = TextureEntry{id, 0};
    return id;
}

int JZCanvas2DBackend::textureFor(const JZPixmapData* data)
{
    if (!data || data->width() <= 0 || data->height() <= 0 || !data->pixels())
        return 0;
    auto it = m_pixmapTextures.find(data);
    if (it != m_pixmapTextures.end() && it->second.id != 0 &&
        it->second.revision == data->revision())
        return it->second.id;

    std::vector<uint8_t> rgba = pargbToRgba(data->pixels(), data->width(), data->height());
    const int id = uploadRGBA(rgba.data(), data->width(), data->height());
    m_pixmapTextures[data] = TextureEntry{id, data->revision()};
    return id;
}

bool JZCanvas2DBackend::addDrawFunc(JZShaderId id, JZDrawFunc func)
{
    if (!func || id <= JZShaderTexture)
        return false;
    m_drawFuncs[id] = func;
    return true;
}

void JZCanvas2DBackend::removeDrawFunc(JZShaderId id)
{
    m_drawFuncs.erase(id);
}

void JZCanvas2DBackend::applyOpacity(uint8_t opacity)
{
    bridge().call<void>("setGlobalAlpha", (double)opacity / 255.0);
}

void JZCanvas2DBackend::replayTask(const std::shared_ptr<JZDrawTask>& t)
{
    if (!t) return;
    applyOpacity(t->opacity);

    switch (t->type) {
    case JZDrawTask::Line: {
        auto* d = static_cast<const JZLineTask*>(t.get());
        setPen(m_state.pen);
        bridge().call<void>("beginPath");
        bridge().call<void>("moveTo", (double)d->x1, (double)d->y1);
        bridge().call<void>("lineTo", (double)d->x2, (double)d->y2);
        bridge().call<void>("stroke");
        break;
    }
    case JZDrawTask::Rect: {
        auto* d = static_cast<const JZFillRectTask*>(t.get());
        bridge().call<void>("setFillStyle",
                            d->brush.isNone() ? colorVal(d->color, 1.0)
                                              : styleFromBrush(d->brush.value()));
        if (d->radius > 0) {
            // roundRectPath 只建路径(JS 桥里不 fill), 所以后面必须自己 fill。
            bridge().call<void>("roundRectPath", (double)d->area.x(), (double)d->area.y(),
                                (double)d->area.width(), (double)d->area.height(),
                                (double)d->radius);
            bridge().call<void>("fill");
        } else {
            bridge().call<void>("fillRect", (double)d->area.x(), (double)d->area.y(),
                                (double)d->area.width(), (double)d->area.height());
        }
        break;
    }
    case JZDrawTask::Border: {
        auto* d = static_cast<const JZBorderTask*>(t.get());
        setPen(m_state.pen);
        if (d->radius > 0) {
            bridge().call<void>("roundRectPath", (double)d->area.x(), (double)d->area.y(),
                                (double)d->area.width(), (double)d->area.height(),
                                (double)d->radius);
            bridge().call<void>("stroke");
        } else {
            bridge().call<void>("strokeRect", (double)d->area.x(), (double)d->area.y(),
                                (double)d->area.width(), (double)d->area.height());
        }
        break;
    }
    case JZDrawTask::Arc: {
        auto* d = static_cast<const JZArcTask*>(t.get());
        setPen(m_state.pen);
        bridge().call<void>("beginPath");
        bridge().call<void>("arc", (double)d->arcCx, (double)d->arcCy,
                            (double)d->arcRadius,
                            (double)d->arcStartAngle / 10.0 * 3.141592653589793 / 180.0,
                            (double)d->arcEndAngle   / 10.0 * 3.141592653589793 / 180.0);
        bridge().call<void>("stroke");
        break;
    }
    case JZDrawTask::Text: {
        auto* d = static_cast<const JZTextTask*>(t.get());
        bridge().call<void>("drawText", d->text,
                            (double)d->area.x(), (double)d->area.y(),
                            (double)d->area.width(), (double)d->area.height(),
                            d->flags, fontCss(m_state.font),
                            (int)m_state.pen.color().red(), (int)m_state.pen.color().green(),
                            (int)m_state.pen.color().blue(),
                            (double)m_state.pen.color().alpha() / 255.0);
        break;
    }
    case JZDrawTask::Image: {
        auto* d = static_cast<const JZImageTask*>(t.get());
        const int id = textureFor(d->image.get());
        if (id == 0) break;
        bridge().call<void>("drawImage", id,
                            (double)d->area.x(), (double)d->area.y(),
                            (double)d->area.width(), (double)d->area.height());
        break;
    }
    case JZDrawTask::Pixmap: {
        auto* d = static_cast<const JZPixmapTask*>(t.get());
        const int id = textureFor(d->pixmap.get());
        if (id == 0) break;
        if (d->source.isEmpty()) {
            bridge().call<void>("drawImage", id,
                                (double)d->area.x(), (double)d->area.y(),
                                (double)d->area.width(), (double)d->area.height());
        } else {
            bridge().call<void>("drawImage", id,
                                (double)d->source.x(), (double)d->source.y(),
                                (double)d->source.width(), (double)d->source.height(),
                                (double)d->area.x(), (double)d->area.y(),
                                (double)d->area.width(), (double)d->area.height());
        }
        break;
    }
    case JZDrawTask::Path: {
        auto* d = static_cast<const JZPathTask*>(t.get());
        bridge().call<void>("beginPath");
        for (const JZPainterPath::Element& e : d->path.elements()) {
            switch (e.type) {
            case JZPainterPath::Move:
                bridge().call<void>("moveTo", e.d[0], e.d[1]); break;
            case JZPainterPath::Line:
                bridge().call<void>("lineTo", e.d[0], e.d[1]); break;
            case JZPainterPath::Cubic:
                bridge().call<void>("bezierCurveTo", e.d[0], e.d[1], e.d[2], e.d[3], e.d[4], e.d[5]); break;
            case JZPainterPath::Quad:
                bridge().call<void>("quadraticCurveTo", e.d[0], e.d[1], e.d[2], e.d[3]); break;
            case JZPainterPath::Close:
                bridge().call<void>("closePath"); break;
            }
        }
        if (d->fill) {
            val style = d->fillColor.isSome()
                ? colorVal(d->fillColor.value())
                : styleFromBrush(m_state.brush);
            bridge().call<void>("setFillStyle", style);
            bridge().call<void>("fill", d->evenOdd);
        }
        if (d->stroke) {
            setPen(m_state.pen);
            bridge().call<void>("stroke");
        }
        break;
    }
    case JZDrawTask::Push:
        pushStreamState(static_cast<const JZDrawPushTask*>(t.get()));
        break;
    case JZDrawTask::Change: {
        auto* d = static_cast<const JZDrawChangeTask*>(t.get());
        if (d->pen.isSome())    m_state.pen = d->pen.value();
        if (d->brush.isSome())  m_state.brush = d->brush.value();
        if (d->font.isSome())   m_state.font = d->font.value();
        if (d->smoothPixmap.isSome()) m_state.smooth = d->smoothPixmap.value();
        if (d->matrix.isSome()) {
            m_state.matrix = d->matrix.value();
            applyWorldTransform();
        }
        if (d->clip.isSome()) {
            m_state.clip = d->clip.value();
            applyClipAndTransform(false);
        }
        break;
    }
    case JZDrawTask::Pop:
        popStreamState();
        break;
    case JZDrawTask::FillEllipse: {
        auto* d = static_cast<const JZFillEllipseTask*>(t.get());
        // JS 桥的 fillEllipse 自己 beginPath+fill, 但 fillStyle 要调用方先设好。
        bridge().call<void>("setFillStyle", colorVal(d->color, 1.0));
        bridge().call<void>("fillEllipse",
                            (double)(d->area.x() + d->area.width() * 0.5),
                            (double)(d->area.y() + d->area.height() * 0.5),
                            (double)(d->area.width() * 0.5),
                            (double)(d->area.height() * 0.5));
        break;
    }
    case JZDrawTask::VertexBatch: {
        auto* d = static_cast<const JZVertexBatchTask*>(t.get());
        if (d->shader != JZShaderSolid) break;   // Texture shader 未接
        const JZVertex* vs = reinterpret_cast<const JZVertex*>(d->vertex.constData());
        const int n = std::min(d->vertexCount,
                               d->vertex.size() / (int)sizeof(JZVertex));
        for (int i = 0; i + 2 < n; i += 3) {
            int r = 0, g = 0, b = 0, a = 0;
            for (int k = 0; k < 3; ++k) {
                r += vs[i + k].color.red();
                g += vs[i + k].color.green();
                b += vs[i + k].color.blue();
                a += (int)((double)vs[i + k].color.alpha() * vs[i + k].opacity / 255.0);
            }
            JZColor c((uint8_t)(r / 3), (uint8_t)(g / 3), (uint8_t)(b / 3), (uint8_t)(a / 3));
            bridge().call<void>("setFillStyle", colorVal(c));
            bridge().call<void>("beginPath");
            bridge().call<void>("moveTo", (double)vs[i].pos.x(),     (double)vs[i].pos.y());
            bridge().call<void>("lineTo", (double)vs[i + 1].pos.x(), (double)vs[i + 1].pos.y());
            bridge().call<void>("lineTo", (double)vs[i + 2].pos.x(), (double)vs[i + 2].pos.y());
            bridge().call<void>("closePath");
            bridge().call<void>("fill", false);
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

void JZCanvas2DBackend::replayLayerInCurrentStream(JZLayer* layer)
{
    if (!layer || !m_inReplay || m_nestedReplay)
        return;
    m_nestedReplay = true;
    for (const auto& t : layer->tasks())
        replayTask(t);
    m_nestedReplay = false;
}

void JZCanvas2DBackend::render(JZLayer* layer)
{
    if (!layer || m_canvasId.empty())
        return;

    if (m_device)
        m_scale = m_device->scale();
    m_currentLayer = layer;

    // 窗口目标(非离屏)每帧整窗重绘 -> 先清; 离屏画布由调用方按脏区增量合成 -> 不清。
    bridge().call<void>("beginFrame", m_canvasId, m_offscreen ? 0 : 1);
    m_inReplay = true;
    for (const auto& t : layer->tasks())
        replayTask(t);
    m_inReplay = false;
    bridge().call<void>("endFrame");

    if (m_offscreen)
        syncFramePixels();
    layer->clearTasks();
    m_currentLayer = nullptr;
}

void JZCanvas2DBackend::syncFramePixels()
{
    if (m_framePixels.size() != (size_t)m_w * m_h * 4)
        m_framePixels.assign((size_t)m_w * m_h * 4, 0);
    EM_ASM_INT({
        var c = JZCanvas2D.canvas(UTF8ToString($1));
        if (!c) return 0;
        var d = c.getContext('2d').getImageData(0, 0, c.width, c.height).data;
        HEAPU8.set(d, $0);
        return d.length;
    }, m_framePixels.data(), m_canvasId.c_str());
}

bool JZCanvas2DBackend::snapshot(JZImage& out)
{
    JZImage img = JZImage::create((int)m_w, (int)m_h);
    uint8_t* px = img.isNull() ? nullptr : img.data()->pixels();
    if (!px)
        return false;
    const int n = EM_ASM_INT({
        var c = JZCanvas2D.canvas(UTF8ToString($1));
        if (!c) return 0;
        var d = c.getContext('2d').getImageData(0, 0, c.width, c.height).data;
        HEAPU8.set(d, $0);
        return d.length;
    }, px, m_canvasId.c_str());
    if (n != (int)m_w * (int)m_h * 4)
        return false;
    out = img;
    return true;
}

const uint8_t* JZCanvas2DBackend::targetPixels(int& w, int& h, int& stride) const
{
    if (!m_offscreen || m_framePixels.empty())
        return nullptr;
    w = (int)m_w;
    h = (int)m_h;
    stride = (int)m_w * 4;
    return m_framePixels.data();
}

bool JZCanvas2DBackend::renderToImage(JZImage& image, JZLayer* layer, float scale)
{
    if (!layer)
        return false;
    JZCanvas2DBackend temp;
    if (!temp.init(nullptr, nullptr, (unsigned)image.width(), (unsigned)image.height()))
        return false;
    temp.m_scale = scale;
    temp.render(layer);
    return temp.snapshot(image);
}

#else // !__EMSCRIPTEN__

// 非 wasm 平台上的空实现：本文件未接入 CMake，这里只是防止误编时链接失败。
JZCanvas2DBackend::JZCanvas2DBackend() {}
JZCanvas2DBackend::~JZCanvas2DBackend() {}
void JZCanvas2DBackend::resetState() {}
bool JZCanvas2DBackend::init(JZDisplayDevice*, void*, unsigned, unsigned) { return false; }
void JZCanvas2DBackend::destroy() {}
void JZCanvas2DBackend::resizeSwapChain(unsigned, unsigned) {}
void JZCanvas2DBackend::rebuildFonts() {}
JZSize JZCanvas2DBackend::targetSize() const { return JZSize(); }
void JZCanvas2DBackend::replayTask(const std::shared_ptr<JZDrawTask>&) {}
void JZCanvas2DBackend::pushStreamState(const JZDrawPushTask*) {}
void JZCanvas2DBackend::popStreamState() {}
void JZCanvas2DBackend::applyWorldTransform() {}
void JZCanvas2DBackend::applyClipAndTransform(bool) {}
void JZCanvas2DBackend::syncFramePixels() {}
int JZCanvas2DBackend::textureFor(const JZImageData*) { return 0; }
int JZCanvas2DBackend::textureFor(const JZPixmapData*) { return 0; }
void JZCanvas2DBackend::render(JZLayer*) {}
void JZCanvas2DBackend::replayLayerInCurrentStream(JZLayer*) {}
bool JZCanvas2DBackend::addDrawFunc(JZShaderId, JZDrawFunc) { return false; }
void JZCanvas2DBackend::removeDrawFunc(JZShaderId) {}
void JZCanvas2DBackend::applyOpacity(uint8_t) {}
bool JZCanvas2DBackend::snapshot(JZImage&) { return false; }
const uint8_t* JZCanvas2DBackend::targetPixels(int& w, int& h, int& stride) const
{
    w = h = stride = 0;
    return nullptr;
}
bool JZCanvas2DBackend::renderToImage(JZImage&, JZLayer*, float) { return false; }

#endif // __EMSCRIPTEN__
