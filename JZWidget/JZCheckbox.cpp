#include "JZCheckbox.h"
#include "JZPainter.h"
#include "JZStylePainter.h"
#include "JZFontMetrics.h"

namespace
{
// 部件样式色优先: 仅当样式显式给出不透明色时才覆盖硬编码默认色
JZColor partColor(const JZOptional<JZColor>& c, const JZColor& def)
{
    return (c.isSome() && c.value().alpha() > 0) ? c.value() : def;
}
} // namespace

JZ_OBJECT_IMPL(JZCheckbox, JZWidget)

JZCheckbox::JZCheckbox(JZWidget* parent)
    : JZWidget(parent)
    , sigToggled(this)
{}

void JZCheckbox::setText(const std::string& text)
{
    m_text = text;
}

std::string JZCheckbox::text() const
{
    return m_text;
}

bool JZCheckbox::isChecked() const
{
    return m_checked;
}

void JZCheckbox::setChecked(bool on)
{
    if (m_checked == on)
        return;
    m_checked = on;
    setStyleState(JZWidget::Checked, on);
    update();
    notifyButtonGroupChecked();
}

JZSize JZCheckbox::sizeHint() const
{
    return JZSize(96, 24);
}

JZSize JZCheckbox::minimumSizeHint() const
{
    return JZSize(0, 22);
}

JZStyleSet JZCheckbox::uaStyle() const
{
    // 盒子本身无默认底色/边框 (指示器走部件); 仅文字色沿用原硬编码
    JZStyleSet s;
    s.color = JZOptional<JZColor>::Some(JZColor(0x20, 0x20, 0x20));
    return s;
}

JZStyleSet JZCheckbox::uaStyleFor(const std::string& part) const
{
    JZStyleSet s;
    if (part == "indicator") {
        s.background = JZOptional<JZColor>::Some(JZColor(0xff, 0xff, 0xff));
        s.setBorder(JZColor(0x80, 0x80, 0x80), 1);
    } else if (part == "indicator-checked") {
        s.background = JZOptional<JZColor>::Some(JZColor(0x33, 0x66, 0xcc));
        s.setBorder(JZColor(0x80, 0x80, 0x80), 1);
    }
    return s;
}

std::vector<std::string> JZCheckbox::styleProps() const
{
    std::vector<std::string> v = JZWidget::styleProps();
    v.push_back("color");   // 文字颜色
    return v;
}

void JZCheckbox::paintEvent(JZPainterEvent* event)
{
    JZPainter p(this);
    const JZStyleSet& s = style();

    // 盒子层: UA 默认无底色/边框, 空转; 写了样式则整体底色生效
    JZStylePainter::drawBox(p, s, rect());
    JZRect cr = JZStylePainter::contentRect(s, rect());

    int d = 16;
    int cy = cr.y() + (cr.height() - d) / 2;

    // 指示器: 按选中态取部件色 (::part(indicator) / ::part(indicator-checked))
    JZStyleSet ps = styleFor(m_checked ? "indicator-checked" : "indicator");
    p.setBrush(JZBrush(partColor(ps.background,
        m_checked ? JZColor(0x33, 0x66, 0xcc) : JZColor(0xff, 0xff, 0xff))));
    p.setPen(JZPen(partColor(ps.borderColor, JZColor(0x80, 0x80, 0x80)), 1));
    p.drawRoundRect(cr.x(), cy, d, d, 3);

    if (m_checked) {
        p.setPen(JZPen(JZColor(0xff, 0xff, 0xff), 2));
        p.drawLine(cr.x() + 4, cy + d / 2, cr.x() + 7, cy + d - 4);
        p.drawLine(cr.x() + 7, cy + d - 4, cr.x() + 12, cy + 3);
    }

    JZFont font = JZStylePainter::font(s, 14);
    p.setPen(JZPen(s.color.valueOr(JZColor(0x20, 0x20, 0x20)), 1));
    p.setFont(font);
    if (!m_text.empty())
        p.drawText(cr.x() + d + 6, cr.y() + JZFontMetrics::centerY(font, cr.height()), m_text.c_str());
}

// ==================== 鼠标交互 ====================
// 左键按下 + 本控件内释放 -> 翻转选中态
void JZCheckbox::mousePressEvent(JZMouseEvent* event)
{
    if (event->button() == JZMouseEvent::LeftButton) {
        m_pressed = true;
        setStyleState(JZWidget::Pressed, true);
    }
}

void JZCheckbox::mouseReleaseEvent(JZMouseEvent* event)
{
    if (event->button() != JZMouseEvent::LeftButton) {
        JZWidget::mouseReleaseEvent(event);
        return;
    }
    bool wasPressed = m_pressed;
    m_pressed = false;
    setStyleState(JZWidget::Pressed, false);
    if (!wasPressed)
        return;
    notifyButtonGroupClicked();
    if (m_checked && buttonGroupExclusive())
        return;                   // 互斥组内不能由用户取消当前选中项 (Qt 语义)
    setChecked(!m_checked);
    sigToggled.emit(m_checked);
}
