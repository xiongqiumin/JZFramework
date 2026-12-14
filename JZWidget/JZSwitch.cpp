#include "JZSwitch.h"
#include "JZPainter.h"
#include "JZStylePainter.h"

namespace
{
// 部件样式色优先: 仅当样式显式给出不透明色时才覆盖硬编码默认色
JZColor partColor(const JZOptional<JZColor>& c, const JZColor& def)
{
    return (c.isSome() && c.value().alpha() > 0) ? c.value() : def;
}
} // namespace

JZ_OBJECT_IMPL(JZSwitch, JZWidget)

JZSwitch::JZSwitch(JZWidget* parent)
    : JZWidget(parent)
    , sigToggled(this)
{}

void JZSwitch::setState(bool on)
{
    if (m_on == on)
        return;
    m_on = on;
    setStyleState(JZWidget::Checked, on);
    update();
    notifyButtonGroupChecked();
}

void JZSwitch::setChecked(bool on)
{
    setState(on);
}

bool JZSwitch::isOn() const
{ return m_on; }

JZSize JZSwitch::sizeHint() const
{
    return JZSize(52, 26);
}

JZSize JZSwitch::minimumSizeHint() const
{
    // 开关有固定结构, 给一个最小宽高避免被压扁变形。
    return JZSize(40, 24);
}

JZStyleSet JZSwitch::uaStyle() const
{
    return JZStyleSet();   // 盒子无默认底色/边框, 外观全在 track/knob 部件
}

JZStyleSet JZSwitch::uaStyleFor(const std::string& part) const
{
    JZStyleSet s;
    if (part == "track") {
        s.background = JZOptional<JZColor>::Some(JZColor(0xcc, 0xcc, 0xcc));
        s.setBorder(JZColor(0xaa, 0xaa, 0xaa), 1);
    } else if (part == "track-checked") {
        s.background = JZOptional<JZColor>::Some(JZColor(0x33, 0x99, 0x33));
        s.setBorder(JZColor(0xaa, 0xaa, 0xaa), 1);
    } else if (part == "knob") {
        s.background = JZOptional<JZColor>::Some(JZColor(0xff, 0xff, 0xff));
        s.setBorder(JZColor(0xaa, 0xaa, 0xaa), 1);
    }
    return s;
}

void JZSwitch::paintEvent(JZPainterEvent* event)
{
    JZPainter p(this);
    const JZStyleSet& s = style();

    // 盒子层: UA 默认无底色/边框, 空转
    JZStylePainter::drawBox(p, s, rect());
    JZRect cr = JZStylePainter::contentRect(s, rect());

    int w = cr.width(), h = cr.height();

    // 轨道: 按状态取 track / track-checked 部件色
    JZStyleSet ts = styleFor(m_on ? "track-checked" : "track");
    int r = h / 2;
    p.setBrush(JZBrush(partColor(ts.background,
        m_on ? JZColor(0x33, 0x99, 0x33) : JZColor(0xcc, 0xcc, 0xcc))));
    p.setPen(JZPen(partColor(ts.borderColor, JZColor(0xaa, 0xaa, 0xaa)), 1));
    p.drawRoundRect(cr.x(), cr.y(), w, h, r);

    // 滑块
    JZStyleSet ks = styleFor("knob");
    int knob = h - 4;
    int kx = cr.x() + (m_on ? (w - knob - 2) : 2);
    p.setBrush(JZBrush(partColor(ks.background, JZColor(0xff, 0xff, 0xff))));
    p.setPen(JZPen(partColor(ks.borderColor, JZColor(0xaa, 0xaa, 0xaa)), 1));
    p.drawRoundRect(kx, cr.y() + 2, knob, knob, knob / 2);
}

// ==================== 鼠标交互 ====================
// 左键按下 + 本控件内释放 -> 切换状态 (Qt 按钮语义)
void JZSwitch::mousePressEvent(JZMouseEvent* event)
{
    if (event->button() == JZMouseEvent::LeftButton) {
        m_pressed = true;
        setStyleState(JZWidget::Pressed, true);
    }
}

void JZSwitch::mouseReleaseEvent(JZMouseEvent* event)
{
    if (event->button() != JZMouseEvent::LeftButton) {
        JZWidget::mouseReleaseEvent(event);
        return;
    }
    bool wasPressed = m_pressed;
    m_pressed = false;
    setStyleState(JZWidget::Pressed, false);
    if (!wasPressed)
        return;   // 释放前不是本控件按下 (如别处拖入), 不切换
    notifyButtonGroupClicked();
    if (m_on && buttonGroupExclusive())
        return;   // 互斥组内不能由用户取消当前选中项 (Qt 语义)
    setState(!m_on);
    sigToggled.emit(m_on);
}
