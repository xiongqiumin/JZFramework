#include <cstring>
#include <algorithm>
#include <cstdlib>
#include <memory>
#include "JZPainter.h"
#include "JZDebug.h"
#include "JZWidget.h"
#include "JZWindow.h"
#include "JZDisplayDevice.h"
#include "JZRenderDevice.h"
#include "JZRenderBackend.h"
#include "JZTextEmoji.h"
#include "JZEmojiImageMap.h"
#include "JZFontMetrics.h"

namespace {

// 省略号 (U+2026)。用单字符而不是 "..." —— 只占一个字形宽, 截断更好算。
const char* const kEllipsis = "\xE2\x80\xA6";

// 把 UTF-8 串按码点切开 (代理对/组合字符按码点计, 与 JZFontMetrics 的计数口径一致)。
std::vector<std::string> splitCodepoints(const std::string& s)
{
    std::vector<std::string> out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = (unsigned char)s[i];
        size_t len = 1;
        if (c >= 0xF0)      len = 4;
        else if (c >= 0xE0) len = 3;
        else if (c >= 0xC0) len = 2;
        if (i + len > s.size())
            len = 1;
        out.push_back(s.substr(i, len));
        i += len;
    }
    return out;
}

// 按像素宽度把单行文本截断并加省略号。mode: 1=末尾, 2=开头, 3=中间。
// 放不下哪怕一个省略号时返回空串 (调用方据此不画)。
std::string elideText(const std::string& text, const JZFont& font, int width, int mode)
{
    if (text.empty() || width <= 0)
        return std::string();
    if (JZFontMetrics::textWidth(text, font) <= width)
        return text;

    const std::string ell = kEllipsis;
    const int ellW = JZFontMetrics::textWidth(ell, font);
    if (ellW > width)
        return std::string();

    const std::vector<std::string> cps = splitCodepoints(text);
    const int n = (int)cps.size();

    // 二分: 保留 k 个码点时是否还放得下
    auto build = [&](int k) -> std::string {
        if (k <= 0)
            return ell;
        if (mode == 2) {                      // 开头省略: 保留尾部 k 个
            std::string tail;
            for (int i = n - k; i < n; ++i)
                tail += cps[i];
            return ell + tail;
        }
        if (mode == 3) {                      // 中间省略: 头 (k+1)/2 + 尾 k/2
            const int head = (k + 1) / 2;
            const int tail = k - head;
            std::string out;
            for (int i = 0; i < head; ++i)
                out += cps[i];
            out += ell;
            for (int i = n - tail; i < n; ++i)
                out += cps[i];
            return out;
        }
        std::string out;                      // 末尾省略
        for (int i = 0; i < k; ++i)
            out += cps[i];
        return out + ell;
    };

    int lo = 0, hi = n - 1, best = 0;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (JZFontMetrics::textWidth(build(mid), font) <= width) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return build(best);
}

} // namespace

JZPainter::JZPainter(JZWidget* widget)
{
    // 契约: painter 只在 paintEvent 流程内构造, widget 必挂在有效窗口/设备上, 不做空保护。
    // 取帧期 (JZWidget::render): 任务写到共享离屏 renderDevice 的 layer, 不碰窗口设备 ——
    // 于是后台模式/窗口不可见/被遮挡时同样画得出内容; 脏区也取自那台设备 (由 renderToImage
    // 在收集前设好)。正常上屏仍走窗口设备, 行为不变。
    JZDisplayDevice* device = nullptr;
    if (JZWidget::renderDevice()->isActive())
        device = JZWidget::renderDevice()->device();
    else
        device = widget->window()->device();
    m_layer = device->layer();

    // 坐标转换: 绘制原点对齐到本 widget 在显示坐标下的左上角,
    // 这样 widget 内部用本地坐标 (0,0) 绘制即可, 由 m_ox/m_oy 平移到屏幕坐标。
    JZRect g = widget->mapTo(widget->window(), widget->rect());
    m_ox = g.left();
    m_oy = g.top();
    m_screen = widget->window()->rect();
    m_widget = widget;

    // 裁剪 = 本轮脏区 ∩ 控件全局 rect (border-box 外框)。
    // 控件在 paintEvent 里自建 JZPainter, clip 的权威设定点在构造函数:
    //   - 内容层不可能画出控件 rect (长文本/粗画笔不再越界盖到邻居);
    //   - 部分失效时, 根窗口的整窗白填也被限制在脏区内。
    JZRect dirty = device->dirtyRect();
    m_clip = dirty.isEmpty() ? g : dirty.intersect(g);

    // 祖先裁剪 (Qt WA_ClipChildren 语义): 向上找到开启 setClipChildren 的祖先控件
    // (如滚动区 viewport), 把裁剪区收缩到其显示范围, 越界内容 (被移出视口的内容
    // 子控件) 因此不会画到视口外。
    m_clip = applyAncestorClips(widget, m_clip);

    // 进入 JZPainter 时发 Push, 把起始状态 (pen/brush/font/clip) 写入绘制流。
    pushState();
    m_baseDepth = m_streamDepth;
}

JZPainter::JZPainter(JZDisplayDevice* device, const JZRect& canvas)
{
    // 离屏**设备**模式: 任务写进设备的图层, 析构时由设备一次性回放到它自己的帧缓冲。
    // 与"作用于 JZImage"那条路的区别: 目标是后端原生缓冲 (GDI+ 的 DIB), 不必每帧
    // 把整幅画布在 RGBA <-> PARGB 之间来回拷 (见 JZGdiBackend::renderLayerToImage)。
    // 坐标与窗口那条路同构: 逻辑坐标 + 设备 DPI 缩放, 放置偏移为 0。
    m_layer = (device ? device->layer() : &m_ownLayer);
    m_deviceTarget = device;
    m_widget = nullptr;
    m_ox = 0;
    m_oy = 0;
    m_screen = canvas;
    m_clip = canvas;
    pushState();
    m_baseDepth = m_streamDepth;
}

JZPainter::JZPainter(JZRenderBackend* backend)
{
    // 立即模式: 和平时一样生成绘制任务到自持 layer, 不写窗口/设备图层。
    // endPaint()/析构时一次性把整层交给 backend 的当前回放流。
    m_layer = &m_ownLayer;
    m_backend = backend;
    m_widget = nullptr;
    m_ox = 0;
    m_oy = 0;
    // 目标尺寸由 backend 提供（物理像素 / DPI 缩放 = 逻辑像素）；
    // 后端尚未初始化时给一个足够大的画布，避免图元被粗剔除。
    const JZSize sz = backend ? backend->targetSize() : JZSize();
    m_screen = sz.isEmpty() ? JZRect(0, 0, 1 << 20, 1 << 20)
                            : JZRect(0, 0, sz.width(), sz.height());
    // 空 clip = 继承当前回放流的裁剪；不要在嵌套回放里弹掉外层 clip。
    m_clip = JZRect();
    pushState();
    m_baseDepth = m_streamDepth;
}

JZPainter::JZPainter(JZImage& image, float scale)
{
    // 离屏模式: painter 不再向窗口图层追加任务, 而是自持一个图层, 坐标系对齐到
    // image 像素 (原点 0,0, 无父链/祖先裁剪)。析构时把图层合成回 image 像素缓冲。
    m_layer = &m_ownLayer;
    m_imageTarget = &image;
    m_widget = nullptr;
    // 逻辑 -> image 像素的缩放: 尺寸校验与裁剪仍按 image 自己的像素 (物理) 来,
    // 各 drawXxx 用逻辑坐标提交, 由它统一换算 (等价窗口那条路的 DPI 缩放)。
    m_scale = (scale > 0.0f) ? scale : 1.0f;

    int w = image.width();
    int h = image.height();
    m_ox = 0;
    m_oy = 0;
    m_screen = JZRect(0, 0, w, h);
    m_clip = m_screen;

    // 进入 JZPainter 时发 Push, 把起始状态 (pen/brush/font/clip) 写入绘制流。
    pushState();
    m_baseDepth = m_streamDepth;
}

JZPainter::~JZPainter()
{
    // 收尾(补齐 Pop)与提交都在 endPaint 里, 保证析构与显式调用同一条路径。
    endPaint();
}

void JZPainter::closeStream()
{
    // 平衡本 painter 发出的全部 Push (构造/save), 保证绘制流严格配对。
    while (m_streamDepth > 0) {
        auto t = std::make_shared<JZDrawPopTask>();
        m_layer->addTask(t);
        --m_streamDepth;
    }
}

void JZPainter::endPaint()
{
    // save()/restore() 不配对: 目标会收到不配对的状态流, 本次绘制直接放弃。
    // (只补 Pop 保住绘制流状态配对, 不提交任何任务)
    if (m_streamDepth > m_baseDepth) {
        jzWarning("JZPainter::endPaint: %d 个 save() 没有对应 restore(), 本次绘制已放弃",
                  m_streamDepth - m_baseDepth);
        m_backend = nullptr;
        m_imageTarget = nullptr;
        m_deviceTarget = nullptr;
        closeStream();
        return;
    }
    closeStream();

    // 立即模式 (JZDrawFunc 回调): 任务已生成在自持 layer, 回放到 backend 的当前回放流。
    if (m_backend) {
        if (!m_ownLayer.tasks().empty()) {
            m_backend->replayLayerInCurrentStream(&m_ownLayer);
            m_ownLayer.clearTasks();
        }
    }
    // 离屏 image 模式: 把本 painter 的图层合成回目标 image 的像素缓冲。
    // 走渲染后端统一入口 (D2D 离屏), 不再直接绑 GDI+。
    if (m_imageTarget) {
        jzRenderLayerToImage(*m_imageTarget, m_layer, m_scale);
        m_imageTarget = nullptr;
    }
    // 离屏设备模式: 把本 painter 的任务回放到设备自己的帧缓冲 (原生布局, 零转换)。
    if (m_deviceTarget) {
        m_deviceTarget->renderLayer(m_layer);
        m_deviceTarget = nullptr;
    }

    // 提交是一次性的: 目标指针全部置空, 重复 endPaint (析构再调/重复 end) 自然是空操作。
    m_backend = nullptr;
    m_imageTarget = nullptr;
    m_deviceTarget = nullptr;
}

void JZPainter::pushState()
{
    // Push 语义: 保存绘制流当前状态, 并应用携带的新状态 (pen/brush/font/clip/matrix)。
    auto t = std::make_shared<JZDrawPushTask>();
    t->pen = m_pen;
    t->brush = m_brush;
    t->font = m_font;
    t->clip = m_clip;
    t->matrix = currentTaskMatrix();
    t->ox = m_ox;
    t->oy = m_oy;
    t->smoothPixmap = m_smoothPixmap;
    m_layer->addTask(t);
    ++m_streamDepth;
}

void JZPainter::setPen(const JZPen& pen)
{
    m_pen = pen;
    auto t = std::make_shared<JZDrawChangeTask>();
    t->pen = JZOptional<JZPen>::Some(pen);
    m_layer->addTask(t);
}

JZPen JZPainter::pen() const
{
    return m_pen;
}

void JZPainter::setOpacity(double o)
{
    // 只影响之后提交的任务 (与 pen/brush/font 一样是绘制流状态, 由 save/restore 进出栈)。
    if (!(o > 0.0))
        o = 0.0;
    else if (o > 1.0)
        o = 1.0;
    m_opacityByte = (uint8_t)(o * 255.0 + 0.5);
}

void JZPainter::setBrush(const JZBrush& brush)
{
    m_brush = brush;
    auto t = std::make_shared<JZDrawChangeTask>();
    t->brush = JZOptional<JZBrush>::Some(brush);
    m_layer->addTask(t);
}

JZBrush JZPainter::brush() const
{
    return m_brush;
}

void JZPainter::setSmoothPixmapTransform(bool smooth)
{
    m_smoothPixmap = smooth;
    auto t = std::make_shared<JZDrawChangeTask>();
    t->smoothPixmap = JZOptional<bool>::Some(smooth);
    m_layer->addTask(t);
}

void JZPainter::setFont(const JZFont& font)
{
    m_font = font;
    auto t = std::make_shared<JZDrawChangeTask>();
    t->font = JZOptional<JZFont>::Some(font);
    m_layer->addTask(t);
}

JZFont JZPainter::font() const
{
    return m_font;
}

void JZPainter::setClip(const JZRect& clip)
{
    // 裁剪在绘制流里一律以显示(窗口)坐标表示: isCulled 拿它减去图元的显示包围盒,
    // 后端 replayTasks 直接 g.SetClip(它 * scale)。setClip 传的是控件本地坐标
    // (与 drawXxx 各接口一致), 必须先平移到显示坐标, 否则裁剪区会被放到窗口
    // 左上角, 控件内容整片消失。
    JZRect global(m_ox + clip.x(), m_oy + clip.y(),
                  clip.width(), clip.height());
    m_clip = applyAncestorClips(m_widget, global);
    auto t = std::make_shared<JZDrawChangeTask>();
    t->clip = JZOptional<JZRect>::Some(m_clip);
    m_layer->addTask(t);
}

void JZPainter::save()
{
    // save 语义: 绘制流栈 +1 (Push 携带当前状态, 状态内容不变)。
    State s;
    s.pen = m_pen;
    s.brush = m_brush;
    s.font = m_font;
    s.matrix = m_matrix;
    s.clip = m_clip;
    s.opacity = m_opacityByte;
    s.smoothPixmap = m_smoothPixmap;
    m_stack.push_back(s);
    pushState();
}

void JZPainter::restore()
{
    if (m_stack.empty())
        return;
    State s = m_stack.back();
    m_stack.pop_back();
    m_pen = s.pen;
    m_brush = s.brush;
    m_font = s.font;
    m_matrix = s.matrix;
    m_clip = s.clip;                // 后端 Pop 已恢复绘制流裁剪, 这里同步剔除口径
    m_opacityByte = s.opacity;
    m_smoothPixmap = s.smoothPixmap;
    auto t = std::make_shared<JZDrawPopTask>();
    m_layer->addTask(t);
    --m_streamDepth;
}

void JZPainter::setTransform(const JZMatrix2D& m)
{
    m_matrix = m;
    auto t = std::make_shared<JZDrawChangeTask>();
    t->matrix = JZOptional<JZMatrix2D>::Some(currentTaskMatrix());
    m_layer->addTask(t);
}

JZMatrix2D JZPainter::transform() const
{
    return m_matrix;
}

void JZPainter::resetTransform()
{
    m_matrix.reset();
    auto t = std::make_shared<JZDrawChangeTask>();
    t->matrix = JZOptional<JZMatrix2D>::Some(currentTaskMatrix());
    m_layer->addTask(t);
}

void JZPainter::translate(double dx, double dy)
{
    m_matrix.translate(dx, dy);
    auto t = std::make_shared<JZDrawChangeTask>();
    t->matrix = JZOptional<JZMatrix2D>::Some(currentTaskMatrix());
    m_layer->addTask(t);
}

void JZPainter::rotate(double deg)
{
    m_matrix.rotate(deg);
    auto t = std::make_shared<JZDrawChangeTask>();
    t->matrix = JZOptional<JZMatrix2D>::Some(currentTaskMatrix());
    m_layer->addTask(t);
}

void JZPainter::scale(double sx, double sy)
{
    m_matrix.scale(sx, sy);
    auto t = std::make_shared<JZDrawChangeTask>();
    t->matrix = JZOptional<JZMatrix2D>::Some(currentTaskMatrix());
    m_layer->addTask(t);
}

JZMatrix2D JZPainter::currentTaskMatrix() const
{
    // 仅控件自身的本地变换; 放置偏移 (m_ox/m_oy) 由 Push 单独携带, 不计入矩阵。
    return m_matrix;
}

JZRect JZPainter::applyAncestorClips(JZWidget* widget, const JZRect& globalClip) const
{
    // 离屏模式 (作用于 JZImage) 没有父链/祖先控件, 不做任何收窄。
    if (!widget)
        return globalClip;

    JZRect c = globalClip;
    JZWidget* root = widget->window();
    for (JZWidget* p = widget->parentWidget(); p && p != root; p = p->parentWidget()) {
        if (!p->clipChildren())
            continue;
        c = c.intersect(p->mapTo(root, p->rect()));
    }
    return c;
}

bool JZPainter::isCulled(const JZRect& displayBounds) const
{
    // 完全超出裁剪区(优先 m_clip, 否则屏幕)的图元不提交。
    JZRect c = m_clip.isEmpty() ? m_screen : m_clip;
    if (c.isEmpty())
        return false; // 无可用边界, 不剔除
    return !displayBounds.intersects(c);
}

void JZPainter::drawLine(int x1, int y1, int x2, int y2)
{
    // 粗略剔除: 线段显示坐标包围盒完全出裁剪区则不提交 (仅单位阵时做, 旋转后包围盒不准)。
    // 任务以本地坐标提交, 变换/偏移由后端经世界变换统一施加。
    if (m_matrix.isIdentity()) {
        int lx = std::min(x1, x2) + m_ox, ly = std::min(y1, y2) + m_oy;
        int lw = std::abs(x2 - x1) + 1, lh = std::abs(y2 - y1) + 1;
        if (isCulled(JZRect(lx, ly, lw, lh)))
            return;
    }

    auto t = std::make_shared<JZLineTask>();
    t->x1 = x1; t->y1 = y1;
    t->x2 = x2; t->y2 = y2;
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

void JZPainter::drawRect(int x, int y, int w, int h)
{
    if (m_matrix.isIdentity()) {
        JZRect area(m_ox + x, m_oy + y, w, h);
        if (isCulled(area))
            return;
    }
    // 本地坐标提交; 旋转/缩放由后端世界变换统一施加 (描边内缩半笔宽在后端处理)。
    auto t = std::make_shared<JZBorderTask>();
    t->area = JZRect(x, y, w, h);
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

void JZPainter::drawRoundRect(int x, int y, int w, int h, int radius)
{
    if (m_matrix.isIdentity()) {
        JZRect area(m_ox + x, m_oy + y, w, h);
        if (isCulled(area))
            return;
    }
    // 圆角矩形 = 圆角填充 + 圆角描边 (填充色为 brush 的调用参数化快照)。
    // 本地坐标提交; 非单位阵时圆角随世界变换缩放/旋转 (由后端处理)。
    auto fill = std::make_shared<JZFillRectTask>();
    fill->area = JZRect(x, y, w, h);
    fill->color = m_brush.color();
    fill->radius = radius;
    fill->opacity = m_opacityByte;
    m_layer->addTask(fill);
    auto border = std::make_shared<JZBorderTask>();
    border->area = JZRect(x, y, w, h);
    border->radius = radius;
    border->opacity = m_opacityByte;
    m_layer->addTask(border);
}

void JZPainter::fillRect(const JZRect &rc, const JZColor& color)
{
    fillRect(rc.x(), rc.y(), rc.width(), rc.height(), color);
}

void JZPainter::fillRect(int x, int y, int w, int h, const JZColor& color)
{
    if (m_matrix.isIdentity()) {
        JZRect area(m_ox + x, m_oy + y, w, h);
        if (isCulled(area))
            return;
    }
    auto t = std::make_shared<JZFillRectTask>();
    t->area = JZRect(x, y, w, h);
    t->color = color;
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

void JZPainter::fillRoundRect(int x, int y, int w, int h, int radius, const JZColor& color)
{
    if (m_matrix.isIdentity()) {
        JZRect area(m_ox + x, m_oy + y, w, h);
        if (isCulled(area))
            return;
    }
    auto t = std::make_shared<JZFillRectTask>();
    t->area = JZRect(x, y, w, h);
    t->color = color;
    t->radius = radius;
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

void JZPainter::fillRect(const JZRect& rc, const JZBrush& brush)
{
    fillRect(rc.x(), rc.y(), rc.width(), rc.height(), brush);
}

void JZPainter::fillRect(int x, int y, int w, int h, const JZBrush& brush)
{
    if (m_matrix.isIdentity()) {
        JZRect area(m_ox + x, m_oy + y, w, h);
        if (isCulled(area))
            return;
    }
    auto t = std::make_shared<JZFillRectTask>();
    t->area = JZRect(x, y, w, h);
    t->brush = JZOptional<JZBrush>::Some(brush);
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

void JZPainter::fillRoundRect(int x, int y, int w, int h, int radius, const JZBrush& brush)
{
    if (m_matrix.isIdentity()) {
        JZRect area(m_ox + x, m_oy + y, w, h);
        if (isCulled(area))
            return;
    }
    auto t = std::make_shared<JZFillRectTask>();
    t->area = JZRect(x, y, w, h);
    t->brush = JZOptional<JZBrush>::Some(brush);
    t->radius = radius;
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

void JZPainter::drawArc(int x, int y, int radius, int startAngle, int endAngle)
{
    // 粗略剔除: 以圆心+半径为外接方框 (仅单位阵时)。
    if (m_matrix.isIdentity()) {
        JZRect bound(m_ox + x - radius, m_oy + y - radius, 2 * radius + 1, 2 * radius + 1);
        if (isCulled(bound))
            return;
    }

    // 角度内部换算为 1/10 度 (LVGL 单位): 传入的 startAngle/endAngle 为度, *10 得 1/10 度。
    // 半径/圆心均为本地坐标, 缩放与旋转由后端世界变换统一施加。
    auto t = std::make_shared<JZArcTask>();
    t->arcCx = x;
    t->arcCy = y;
    t->arcRadius = radius;
    t->arcStartAngle = startAngle * 10;
    t->arcEndAngle = endAngle * 10;
    t->arcRounded = true;
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

void JZPainter::drawText(int x, int y, const char* text)
{
    if (!text || text[0] == '\0')
        return;

    // emoji 感知分段: 文本段走文字任务, emoji 段命中图集则走位图任务,
    // 二者叠加即为完整一行(与 JZAbstractTextEdit / ChatView 同一口径)。
    const std::vector<JZTextEmojiRun> runs = jzSegmentTextEmoji(std::string(text), m_font);

    // 出屏剔除(仅单位阵时, 用分段累计宽度估计包围盒)
    if (m_matrix.isIdentity()) {
        int th = JZFontMetrics::textHeight(m_font);
        int tw = 0;
        for (const auto& r : runs)
            tw += r.width;
        if (isCulled(JZRect(m_ox + x, m_oy + y, tw, th)))
            return;
    }

    int cx = x;
    for (const auto& r : runs) {
        if (r.text.empty()) {
            cx += r.width;
            continue;
        }
        if (r.emoji) {
            // emoji 段: 命中内置图集则画位图(与文本段顶对齐), 否则降级为字体绘制。
            const int box = JZFontMetrics::textHeight(m_font);
            const JZPixmap* pm = JZEmojiImageMap::instance().findPixmap(r.text, box);
            if (pm && !pm->isNull()) {
                drawPixmap(*pm, cx, y, box, box);
                cx += r.width;
                continue;
            }
        }
        // 文本段 / 降级 emoji: 各自生成独立文字任务(变换由后端施加)。
        auto t = std::make_shared<JZTextTask>();
        t->text = r.text;
        t->area = JZRect(cx, y, 1, 1);   // 本地坐标, top-left 对齐
        t->opacity = m_opacityByte;
        m_layer->addTask(t);
        cx += r.width;
    }
}

void JZPainter::drawText(const JZRect& area, int flags, const char* text)
{
    if (!text || text[0] == '\0' || area.isEmpty())
        return;

    const bool wrap = (flags & JZTextFlag::WordWrap) != 0;
    std::string s(text);

    // 单行省略在 painter 侧算 (要按像素宽度二分截断, 三种模式都支持);
    // 折行 + 省略交给后端排版引擎截断 —— DirectWrite 只能行尾省略。
    if (!wrap) {
        int mode = 0;
        if (flags & JZTextFlag::ElideEnd)
            mode = 1;
        else if (flags & JZTextFlag::ElideStart)
            mode = 2;
        else if (flags & JZTextFlag::ElideMiddle)
            mode = 3;
        if (mode) {
            s = elideText(s, m_font, area.width(), mode);
            if (s.empty())
                return;
            flags &= ~(JZTextFlag::ElideEnd | JZTextFlag::ElideStart | JZTextFlag::ElideMiddle);
        }
    }

    if (m_matrix.isIdentity() && isCulled(JZRect(m_ox + area.x(), m_oy + area.y(),
                                                 area.width(), area.height())))
        return;

    auto t = std::make_shared<JZTextTask>();
    t->area = area;
    t->text = s;
    t->flags = flags;
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

void JZPainter::drawImage(const JZImage& img, int x, int y, int w, int h)
{
    if (m_matrix.isIdentity() && isCulled(JZRect(m_ox + x, m_oy + y, w, h)))
        return;

    auto t = std::make_shared<JZImageTask>();
    t->image = img.data();
    t->area = JZRect(x, y, w, h);   // 本地坐标, 缩放/旋转由后端世界变换施加
    t->opacity = m_opacityByte;
    t->smooth = m_smoothPixmap;
    m_layer->addTask(t);
}

void JZPainter::drawPixmap(const JZPixmap& pixmap, int x, int y, int w, int h)
{
    drawPixmap(pixmap, JZRect(), x, y, w, h);
}

void JZPainter::drawPixmap(const JZPixmap& pixmap, const JZRect& source, int x, int y, int w, int h)
{
    if (pixmap.isNull())
        return;
    if (m_matrix.isIdentity() && isCulled(JZRect(m_ox + x, m_oy + y, w, h)))
        return;

    auto t = std::make_shared<JZPixmapTask>();
    t->pixmap = pixmap.data();
    t->source = source;
    t->area = JZRect(x, y, w, h);   // 本地坐标, 缩放/旋转由后端世界变换施加
    t->opacity = m_opacityByte;
    t->smooth = m_smoothPixmap;
    m_layer->addTask(t);
}

void JZPainter::drawVertices(const JZVertex* vertices, int vertexCount,
                             JZShaderId shader)
{
    if (!vertices || vertexCount <= 0 || (vertexCount % 3) != 0)
        return;
    const long long bytes = (long long)vertexCount * (long long)sizeof(JZVertex);
    if (bytes <= 0 || bytes > 0x7fffffffLL)
        return;

    auto t = std::make_shared<JZVertexBatchTask>();
    t->shader = shader;
    t->vertexCount = vertexCount;
    t->vertex.resize((int)bytes);
    std::memcpy(t->vertex.data(), vertices, (size_t)bytes);
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

void JZPainter::drawVertices(const JZByteArray& vertex, int vertexCount,
                             JZShaderId shader)
{
    if (vertexCount <= 0 || vertex.isEmpty() || (vertexCount % 3) != 0)
        return;
    const long long bytes = (long long)vertexCount * (long long)sizeof(JZVertex);
    if (bytes <= 0 || bytes > 0x7fffffffLL || (long long)vertex.size() < bytes)
        return;

    auto t = std::make_shared<JZVertexBatchTask>();
    t->shader = shader;
    t->vertexCount = vertexCount;
    t->vertex = vertex;             // JZByteArray 深拷贝; 调用方可以立即释放源
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

void JZPainter::drawTriangles(const JZVertex* vertices, int vertexCount)
{
    drawVertices(vertices, vertexCount, JZShaderSolid);
}

void JZPainter::drawShader(JZShaderId shader, const JZByteArray& input)
{
    if (input.isEmpty())
        return;
    auto t = std::make_shared<JZShaderTask>();
    t->shader = shader;
    t->input = input;
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

void JZPainter::drawShader(JZShaderId shader, const void* data, int size)
{
    if (!data || size <= 0)
        return;
    auto t = std::make_shared<JZShaderTask>();
    t->shader = shader;
    t->input = JZByteArray((const char*)data, size);
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

// ==================== 矢量路径 / 曲线 / 椭圆 ====================

// 把路径 (本地坐标) 直接写入绘制流; stroke/fill 决定描边/填充。
// 变换/偏移由后端经世界变换统一施加, 不再在 painter 端烘焙进坐标。
void JZPainter::addPathTask(const JZPainterPath& path, bool stroke, bool fill,
                            const JZOptional<JZColor>& fillColor, bool evenOdd)
{
    auto t = std::make_shared<JZPathTask>();
    t->path = path;
    t->stroke = stroke;
    t->fill = fill;
    t->fillColor = fillColor;
    t->evenOdd = evenOdd;
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

void JZPainter::drawPath(const JZPainterPath& path)
{
    addPathTask(path, true, false);
}

void JZPainter::fillPath(const JZPainterPath& path, bool evenOdd)
{
    addPathTask(path, false, true, JZOptional<JZColor>(), evenOdd);
}

void JZPainter::drawEllipse(int x, int y, int w, int h)
{
    JZPainterPath p;
    p.addEllipse(x, y, w, h);
    drawPath(p);
}

void JZPainter::fillEllipse(int x, int y, int w, int h, const JZColor& color)
{
    if (w <= 0 || h <= 0)
        return;
    if (m_matrix.isIdentity()) {
        JZRect area(m_ox + x, m_oy + y, w, h);
        if (isCulled(area))
            return;
    }
    // 纯色椭圆直接交原生 FillEllipse (后端), 不再建 4 段贝塞尔的 path。
    auto t = std::make_shared<JZFillEllipseTask>();
    t->area = JZRect(x, y, w, h);
    t->color = color;
    t->opacity = m_opacityByte;
    m_layer->addTask(t);
}

void JZPainter::fillEllipse(const JZRect& rc, const JZColor& color)
{
    fillEllipse(rc.x(), rc.y(), rc.width(), rc.height(), color);
}

void JZPainter::drawCurve(const std::vector<JZPoint>& points)
{
    if (points.size() < 2)
        return;

    JZPainterPath p;
    p.moveTo(points[0]);
    int n = (int)points.size();
    // Catmull-Rom -> 三次贝塞尔: 经过每个控制点, 端点用邻近点做切线外推。
    for (int i = 0; i < n - 1; ++i) {
        double x0 = (i > 0 ? points[i - 1].x() : points[i].x());
        double y0 = (i > 0 ? points[i - 1].y() : points[i].y());
        double x1 = points[i].x(),     y1 = points[i].y();
        double x2 = points[i + 1].x(), y2 = points[i + 1].y();
        double x3 = (i + 2 < n ? points[i + 2].x() : points[i + 1].x());
        double y3 = (i + 2 < n ? points[i + 2].y() : points[i + 1].y());
        double c1x = x1 + (x2 - x0) / 6.0;
        double c1y = y1 + (y2 - y0) / 6.0;
        double c2x = x2 - (x3 - x1) / 6.0;
        double c2y = y2 - (y3 - y1) / 6.0;
        p.cubicTo(c1x, c1y, c2x, c2y, x2, y2);
    }
    drawPath(p);
}
