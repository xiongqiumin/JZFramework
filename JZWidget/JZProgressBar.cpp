#include "JZProgressBar.h"
#include "JZPainter.h"
#include "JZStylePainter.h"
#include "JZFontMetrics.h"
#include <algorithm>
#include <cstdio>

namespace
{
// 部件样式色优先: 仅当样式显式给出不透明色时才覆盖硬编码默认色
JZColor partColor(const JZOptional<JZColor>& c, const JZColor& def)
{
    return (c.isSome() && c.value().alpha() > 0) ? c.value() : def;
}
} // namespace

JZ_OBJECT_IMPL(JZProgressBar, JZWidget)

JZProgressBar::JZProgressBar(JZWidget* parent)
    : JZWidget(parent)
{
}

void JZProgressBar::setRange(int32_t min, int32_t max)
{
    m_min = min;
    m_max = max;
}

void JZProgressBar::setValue(int32_t v, bool anim)
{
    if (m_max > m_min)
        m_value = std::max(m_min, std::min(v, m_max));
    else
        m_value = v;
}

int32_t JZProgressBar::value() const
{ return m_value; }

JZSize JZProgressBar::sizeHint() const
{
    int w = m_width > 0 ? m_width : 120;
    return JZSize(w, 16);
}

JZStyleSet JZProgressBar::uaStyle() const
{
    // 凹槽: 原硬编码 #dddddd 底 + #cccccc 1px 边 + 半圆角; 由 drawBox 统一绘制
    JZStyleSet s;
    s.background = JZOptional<JZColor>::Some(JZColor(0xdd, 0xdd, 0xdd));
    s.setBorder(JZColor(0xcc, 0xcc, 0xcc), 1);
    s.radiusPercent = true;
    s.color = JZOptional<JZColor>::Some(JZColor(0x33, 0x33, 0x33));
    return s;
}

JZStyleSet JZProgressBar::uaStyleFor(const std::string& part) const
{
    JZStyleSet s;
    if (part == "chunk") {
        // 填充段: 绿底 + 沿用的灰描边 (原实现未改 pen, 故填充段带 #cccccc 边框)
        s.background = JZOptional<JZColor>::Some(JZColor(0x33, 0x99, 0x33));
        s.setBorder(JZColor(0xcc, 0xcc, 0xcc), 1);
    }
    return s;
}

std::vector<std::string> JZProgressBar::styleProps() const
{
    std::vector<std::string> v = JZWidget::styleProps();
    v.push_back("color");   // 百分比文字颜色
    return v;
}

void JZProgressBar::paintEvent(JZPainterEvent* event)
{
    JZPainter p(this);
    const JZStyleSet& s = style();
    int w = width(), h = height();

    // 凹槽: UA 默认色/圆角交给 drawBox (原硬编码底色 + 灰边 + h/2 圆角)
    JZStylePainter::drawBox(p, s, rect());

    int range = m_max - m_min;
    int fillW = (range > 0) ? w * (m_value - m_min) / range : 0;
    if (fillW > 0) {
        fillW = std::max(2, std::min(fillW, w));
        // 填充段: ::part(chunk)
        JZStyleSet ps = styleFor("chunk");
        p.setBrush(JZBrush(partColor(ps.background, JZColor(0x33, 0x99, 0x33))));
        p.setPen(JZPen(partColor(ps.borderColor, JZColor(0xcc, 0xcc, 0xcc)), 1));
        p.drawRoundRect(0, 0, fillW, h, h / 2);
    }

    // 居中百分比文本
    int pct = (range > 0) ? (100 * (m_value - m_min)) / range : 0;
    char buf[16];
    snprintf(buf, sizeof(buf), "%d%%", pct);
    std::string txt(buf);
    JZFont font = JZStylePainter::font(s, 11);
    p.setPen(JZPen(s.color.valueOr(JZColor(0x33, 0x33, 0x33)), 1));
    p.setFont(font);
    p.drawText(JZFontMetrics::centerX(txt, font, w),
               JZFontMetrics::centerY(font, h), txt.c_str());
}
