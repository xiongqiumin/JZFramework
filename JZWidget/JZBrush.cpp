#include "JZBrush.h"

JZBrush::JZBrush(const JZColor& color, uint8_t opa)
    : m_color(color), m_opa(opa)
{
}

void JZBrush::setColor(const JZColor& color)
{
    m_color = color;
    m_style = Solid;
}

JZColor JZBrush::color() const
{
    if (m_style == LinearGradient || m_style == RadialGradient) {
        if (!m_stops.empty())
            return m_stops.front().color;
    }
    if (m_style == Texture)
        return JZColor(255, 255, 255);   // 纹理画刷的兜底色按头注释固定为白色
    return m_color;
}

void JZBrush::setOpacity(uint8_t opa)
{
    m_opa = opa;
}

uint8_t JZBrush::opacity() const
{
    return m_opa;
}

JZBrush::Style JZBrush::style() const
{
    return m_style;
}

void JZBrush::setStyle(Style style)
{
    // 切到渐变/纹理但描述还没填时, 保持纯色 (避免画出空白)
    if (style == LinearGradient && m_stops.size() < 2)
        return;
    if (style == RadialGradient && m_stops.size() < 2)
        return;
    if (style == Texture && !m_texture)
        return;
    m_style = style;
}

void JZBrush::setLinearGradient(const JZPoint& from, const JZPoint& to,
                                const std::vector<JZGradientStop>& stops)
{
    if (stops.size() < 2)
        return;
    m_from = from;
    m_to = to;
    m_stops = stops;
    m_style = LinearGradient;
}

void JZBrush::setRadialGradient(const JZPoint& center, double rx, double ry,
                                const std::vector<JZGradientStop>& stops)
{
    if (stops.size() < 2)
        return;
    m_center = center;
    m_rx = rx;
    m_ry = ry;
    m_stops = stops;
    m_style = RadialGradient;
}

const JZPoint& JZBrush::gradientFrom() const
{
    return m_from;
}

const JZPoint& JZBrush::gradientTo() const
{
    return m_to;
}

const JZPoint& JZBrush::gradientCenter() const
{
    return m_center;
}

double JZBrush::gradientRadiusX() const
{
    return m_rx;
}

double JZBrush::gradientRadiusY() const
{
    return m_ry;
}

const std::vector<JZGradientStop>& JZBrush::gradientStops() const
{
    return m_stops;
}

void JZBrush::setTexture(const JZPixmap& pixmap)
{
    if (pixmap.isNull())
        return;
    m_texture = pixmap.data();
    m_style = Texture;
}

JZPixmap JZBrush::texture() const
{
    return m_texture ? JZPixmap::fromData(m_texture) : JZPixmap();
}
