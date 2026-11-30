#include "JZPen.h"

JZPen::JZPen(const JZColor& color, int width)
    : m_color(color), m_width(width)
{
}

JZPen::JZPen(const JZColor& color, int width, Style style)
    : m_color(color), m_width(width), m_style(style)
{
}

void JZPen::setColor(const JZColor& color)
{
    m_color = color;
}

JZColor JZPen::color() const
{
    return m_color;
}

void JZPen::setWidth(int width)
{
    m_width = width;
}

int JZPen::width() const
{
    return m_width;
}

void JZPen::setStyle(Style style)
{
    m_style = style;
}

JZPen::Style JZPen::style() const
{
    return m_style;
}

void JZPen::setDashPattern(const std::vector<double>& pattern)
{
    m_dash = pattern;
    m_style = CustomDash;
}

const std::vector<double>& JZPen::dashPattern() const
{
    return m_dash;
}

void JZPen::setCapStyle(Cap cap)
{
    m_cap = cap;
}

JZPen::Cap JZPen::capStyle() const
{
    return m_cap;
}

void JZPen::setJoinStyle(Join join)
{
    m_join = join;
}

JZPen::Join JZPen::joinStyle() const
{
    return m_join;
}

void JZPen::setMiterLimit(double limit)
{
    m_miterLimit = (limit > 0.0) ? limit : 10.0;
}

double JZPen::miterLimit() const
{
    return m_miterLimit;
}
