#include "JZImageLabel.h"
#include "JZPainter.h"
#include "JZStylePainter.h"

#include <algorithm>

JZ_OBJECT_IMPL(JZImageLabel, JZWidget)

JZImageLabel::JZImageLabel(JZWidget* parent)
    : JZWidget(parent)
{
}

JZStyleSet JZImageLabel::uaStyle() const
{
    // 默认外观: #EEEEEE 占位底 + #AAAAAA 1px 边框 (原构造里的硬编码, 改走 UA 表以免被 resolvedStyle 覆盖)
    JZStyleSet s;
    s.background = JZOptional<JZColor>::Some(JZColor(0xEE, 0xEE, 0xEE));
    s.setBorder(JZColor(0xAA, 0xAA, 0xAA), 1);
    return s;
}

JZSize JZImageLabel::sizeHint() const
{
    // sizeHint 是控件的"固有期望尺寸", 不能读 m_width/m_height —— 那是布局刚分下来的
    // 当前几何, 读它会把上一次布局结果固化成 hint (窗口缩放后尺寸再也回不去)。
    // 本控件的固有尺寸 = 图片按倍率放大后的像素 + 样式盒子的边框/padding; 空图用 60×60 占位。
    // 想固定显示尺寸请用 setFixedSize() / sizePolicy / min-max, 不要靠 sizeHint 复用当前几何。
    // 只用 const 的 uaStyle() 取盒子预留量, 不在 sizeHint 里跑 resolvedStyle():
    // 布局期触发样式解析/缓存写入会和 styleChanged() 的级联互相牵动, 没必要冒这个险。
    // 主题里改 padding 属于外观微调; 真要影响布局可显式 updateGeometry()。
    const JZStyleSet s = uaStyle();
    const bool hasBorder = s.borderColor.isSome() && s.borderColor.value().alpha() > 0
                           && s.borderWidth > 0;
    const int bw = hasBorder ? s.borderWidth : 0;
    const int padX = s.paddingLeft + s.paddingRight;
    const int padY = s.paddingTop + s.paddingBottom;

    int iw = 60, ih = 60;   // 空图占位
    if (m_image.data())
    {
        const double f = (m_scale > 0 ? m_scale : 1.0);
        iw = std::max(1, (int)(m_image.width() * f + 0.5));
        ih = std::max(1, (int)(m_image.height() * f + 0.5));
    }
    return JZSize(iw + padX + 2 * bw, ih + padY + 2 * bw);
}

void JZImageLabel::setImage(const JZImage& img)
{
    m_image = img;
}

JZImage JZImageLabel::image() const
{
    return m_image;
}

void JZImageLabel::setScaleMode(ScaleMode mode)
{
    if (m_scaleMode == mode)
        return;
    m_scaleMode = mode;
    update();
}

JZImageLabel::ScaleMode JZImageLabel::scaleMode() const
{
    return m_scaleMode;
}

void JZImageLabel::setAlign(int align)
{
    align = (align < 0) ? 0 : (align > 2 ? 2 : align);
    if (m_align == align)
        return;
    m_align = align;
    update();
}

int JZImageLabel::align() const
{
    return m_align;
}

void JZImageLabel::setScale(double scale)
{
    if (m_scale == scale)
        return;
    m_scale = scale;
    update();
}

double JZImageLabel::scale() const
{
    return m_scale;
}

void JZImageLabel::setRotation(int32_t angle)
{}

void JZImageLabel::setPivot(int x, int y)
{}

void JZImageLabel::paintEvent(JZPainterEvent* event)
{
    JZPainter p(this);

    // 样式盒子 (背景/边框) 由控件主动绘制, 内容定位在样式内容区内
    JZStylePainter::drawBox(p, style(), rect());
    JZRect content = JZStylePainter::contentRect(style(), rect());

    if (!m_image.data() || content.width() <= 0 || content.height() <= 0)
        return;

    // 缩放后超出内容区的部分 (Fill/放大/平铺) 由 clip 裁掉, 不画到 padding/border 上。
    p.setClip(content);

    const int iw = m_image.width();
    const int ih = m_image.height();
    const double factor = (m_scale > 0 ? m_scale : 1.0);

    if (m_scaleMode == ScaleMode::Tile)
    {
        const int tw = std::max(1, (int)(iw * factor + 0.5));
        const int th = std::max(1, (int)(ih * factor + 0.5));
        for (int y = content.y(); y < content.bottom(); y += th)
            for (int x = content.x(); x < content.right(); x += tw)
                p.drawImage(m_image, x, y, tw, th);
        return;
    }

    int dw = content.width();
    int dh = content.height();
    if (m_scaleMode == ScaleMode::Stretch)
    {
        // 旧行为: 拉伸铺满。倍率也参与, 便于放大后裁剪观察局部。
        dw = (int)(dw * factor + 0.5);
        dh = (int)(dh * factor + 0.5);
    }
    else if (m_scaleMode == ScaleMode::KeepAspectRatio ||
             m_scaleMode == ScaleMode::KeepAspectRatioByExpanding)
    {
        double sx = (double)content.width() / iw;
        double sy = (double)content.height() / ih;
        double s = (m_scaleMode == ScaleMode::KeepAspectRatio) ? std::min(sx, sy) : std::max(sx, sy);
        s *= factor;
        dw = std::max(1, (int)(iw * s + 0.5));
        dh = std::max(1, (int)(ih * s + 0.5));
    }
    else // Original
    {
        dw = std::max(1, (int)(iw * factor + 0.5));
        dh = std::max(1, (int)(ih * factor + 0.5));
    }

    int x = (m_align == 0) ? content.x()
          : (m_align == 2) ? content.right() - dw + 1
                           : content.x() + (content.width() - dw) / 2;
    int y = content.y() + (content.height() - dh) / 2;
    p.drawImage(m_image, x, y, dw, dh);
}
