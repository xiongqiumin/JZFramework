#include "JZSlider.h"
#include "JZPainter.h"
#include "JZStylePainter.h"
#include <algorithm>

namespace
{
// 部件样式色优先: 仅当样式显式给出不透明色时才覆盖硬编码默认色
JZColor partColor(const JZOptional<JZColor>& c, const JZColor& def)
{
    return (c.isSome() && c.value().alpha() > 0) ? c.value() : def;
}
} // namespace

JZ_OBJECT_IMPL(JZSlider, JZWidget)

JZSlider::JZSlider(JZWidget* parent)
    : JZWidget(parent)
    , sigValueChanged(this)
{
}

void JZSlider::setRange(int32_t min, int32_t max)
{
    m_min = min;
    m_max = max;
}

void JZSlider::setValue(int32_t v)
{
    if (m_max > m_min)
        m_value = std::max(m_min, std::min(v, m_max));
    else
        m_value = v;
}

int32_t JZSlider::value() const
{ return m_value; }

JZSize JZSlider::sizeHint() const
{
    int w = m_width > 0 ? m_width : 120;
    return JZSize(w, 24);
}

JZStyleSet JZSlider::uaStyle() const
{
    return JZStyleSet();   // 盒子无默认底色/边框, 外观全在各部件
}

JZStyleSet JZSlider::uaStyleFor(const std::string& part) const
{
    JZStyleSet s;
    if (part == "groove") {
        s.background = JZOptional<JZColor>::Some(JZColor(0xcc, 0xcc, 0xcc));
        s.setBorder(JZColor(0xbb, 0xbb, 0xbb), 1);
    } else if (part == "sub-page") {
        s.background = JZOptional<JZColor>::Some(JZColor(0x33, 0x66, 0xcc));
        s.setBorder(JZColor(0x33, 0x66, 0xcc), 1);
    } else if (part == "knob") {
        s.background = JZOptional<JZColor>::Some(JZColor(0xff, 0xff, 0xff));
        s.setBorder(JZColor(0x33, 0x66, 0xcc), 1);
    }
    return s;
}

void JZSlider::paintEvent(JZPainterEvent* event)
{
    JZPainter p(this);
    // 盒子层: UA 默认无底色/边框, 空转
    JZStylePainter::drawBox(p, style(), rect());
    int w = width(), h = height();

    int trackH = 4;
    int ty = (h - trackH) / 2;

    // 滑轨: ::part(groove)
    JZStyleSet gs = styleFor("groove");
    p.setBrush(JZBrush(partColor(gs.background, JZColor(0xcc, 0xcc, 0xcc))));
    p.setPen(JZPen(partColor(gs.borderColor, JZColor(0xbb, 0xbb, 0xbb)), 1));
    p.drawRoundRect(2, ty, w - 4, trackH, trackH / 2);

    // 滑块位置 + 已填充部分: ::part(sub-page)
    int pos = knobCenterX();
    if (pos > 6) {
        JZStyleSet fs = styleFor("sub-page");
        p.setBrush(JZBrush(partColor(fs.background, JZColor(0x33, 0x66, 0xcc))));
        p.setPen(JZPen(partColor(fs.borderColor, JZColor(0x33, 0x66, 0xcc)), 1));
        p.drawRoundRect(6, ty, pos - 6, trackH, trackH / 2);
    }

    // 滑块: ::part(knob)
    JZStyleSet ks = styleFor("knob");
    int knob = 12;
    p.setBrush(JZBrush(partColor(ks.background, JZColor(0xff, 0xff, 0xff))));
    p.setPen(JZPen(partColor(ks.borderColor, JZColor(0x33, 0x66, 0xcc)), 1));
    p.drawRoundRect(pos - knob / 2, (h - knob) / 2, knob, knob, knob / 2);
}

// ==================== 鼠标交互 ====================
// 命中位置 -> 值: 滑块中心对齐, 与 paintEvent 的 6px 内边距一致
int JZSlider::valueFromPos(int x) const
{
    int range = m_max - m_min;
    int span = width() - 12;
    if (range <= 0 || span <= 0)
        return m_value;
    int pos = std::max(6, std::min(x, width() - 6));
    return m_min + (int32_t)((int64_t)(pos - 6) * range / span);
}

int JZSlider::knobCenterX() const
{
    int range = m_max - m_min;
    return (range > 0) ? (width() - 12) * (m_value - m_min) / range + 6 : width() / 2;
}

// 悬停光标: 平时光标悬在滑块圆钮 (含 3px 邻域, 便于命中) 上显示左右拖拽箭头
// (指示可拖动), 其余位置不显式设置 (走父链继承或最终箭头)。
void JZSlider::updateHoverCursor(const JZPoint& p)
{
    const int hit = 6 + 3;   // 圆钮半径 + 3px 邻域
    if (p.y() >= 0 && p.y() < height() &&
        p.x() >= knobCenterX() - hit && p.x() <= knobCenterX() + hit)
        setCursor(JZCursor(JZCursorShape::SizeHor));
    else
        unsetCursor();
}

void JZSlider::mousePressEvent(JZMouseEvent* event)
{
    if (event->button() != JZMouseEvent::LeftButton) {
        JZWidget::mousePressEvent(event);
        return;
    }
    m_dragging = true;
    setStyleState(JZWidget::Pressed, true);
    grabMouse();   // 抓取: 拖出滑轨后松开也能收到 Release, 防拖动状态残留
    setCursor(JZCursor(JZCursorShape::SizeHor));   // 拖动中全程显示拖拽箭头
    setValue(valueFromPos(event->localPos().x()));
    update();
    sigValueChanged.emit(m_value);
}

void JZSlider::mouseMoveEvent(JZMouseEvent* event)
{
    if (!m_dragging) {
        updateHoverCursor(event->localPos());   // 悬停: 按滑块当前位置刷新光标
        return;
    }
    setCursor(JZCursor(JZCursorShape::SizeHor));
    setValue(valueFromPos(event->localPos().x()));
    update();
    sigValueChanged.emit(m_value);
}

void JZSlider::mouseReleaseEvent(JZMouseEvent* event)
{
    if (event->button() != JZMouseEvent::LeftButton) {
        JZWidget::mouseReleaseEvent(event);
        return;
    }
    m_dragging = false;
    setStyleState(JZWidget::Pressed, false);
    releaseMouse();   // 与 press 里 grabMouse 配对
    updateHoverCursor(event->localPos());   // 松手后恢复悬停规则
}
