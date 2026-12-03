#include "JZRectF.h"

#include <algorithm>

JZRectF::JZRectF() = default;

JZRectF::JZRectF(double x, double y, double w, double h)
    : m_x(x), m_y(y), m_w(w), m_h(h)
{
}

JZRectF JZRectF::fromCenter(double cx, double cy, double w, double h)
{
    return JZRectF(cx - w * 0.5, cy - h * 0.5, w, h);
}

void JZRectF::clear() { m_x = m_y = m_w = m_h = 0.0; }

double JZRectF::x() const { return m_x; }
double JZRectF::y() const { return m_y; }
double JZRectF::width() const { return m_w; }
double JZRectF::height() const { return m_h; }

void JZRectF::setX(double x) { m_x = x; }
void JZRectF::setY(double y) { m_y = y; }
void JZRectF::setWidth(double w) { m_w = w; }
void JZRectF::setHeight(double h) { m_h = h; }
void JZRectF::setRect(double x, double y, double w, double h)
{
    m_x = x; m_y = y; m_w = w; m_h = h;
}

double JZRectF::left() const { return m_x; }
double JZRectF::top() const { return m_y; }
double JZRectF::right() const { return m_x + m_w; }
double JZRectF::bottom() const { return m_y + m_h; }

JZPointF JZRectF::topLeft() const { return JZPointF(m_x, m_y); }
JZPointF JZRectF::topRight() const { return JZPointF(m_x + m_w, m_y); }
JZPointF JZRectF::bottomLeft() const { return JZPointF(m_x, m_y + m_h); }
JZPointF JZRectF::bottomRight() const { return JZPointF(m_x + m_w, m_y + m_h); }

JZPointF JZRectF::center() const
{
    return JZPointF(m_x + m_w * 0.5, m_y + m_h * 0.5);
}
double JZRectF::centerX() const { return m_x + m_w * 0.5; }
double JZRectF::centerY() const { return m_y + m_h * 0.5; }

bool JZRectF::contains(double px, double py) const
{
    return px >= m_x && px < m_x + m_w && py >= m_y && py < m_y + m_h;
}
bool JZRectF::contains(const JZPointF& p) const
{
    return contains(p.x(), p.y());
}
bool JZRectF::isEmpty() const { return m_w <= 0.0 || m_h <= 0.0; }

bool JZRectF::operator==(const JZRectF& o) const
{
    return m_x == o.m_x && m_y == o.m_y && m_w == o.m_w && m_h == o.m_h;
}
bool JZRectF::operator!=(const JZRectF& o) const { return !(*this == o); }

JZRectF JZRectF::intersect(const JZRectF& other) const
{
    const double x0 = (std::max)(m_x, other.m_x);
    const double y0 = (std::max)(m_y, other.m_y);
    const double x1 = (std::min)(right(), other.right());
    const double y1 = (std::min)(bottom(), other.bottom());
    if (x1 <= x0 || y1 <= y0)
        return JZRectF();
    return JZRectF(x0, y0, x1 - x0, y1 - y0);
}

JZRectF JZRectF::united(const JZRectF& other) const
{
    const double x0 = (std::min)(m_x, other.m_x);
    const double y0 = (std::min)(m_y, other.m_y);
    const double x1 = (std::max)(right(), other.right());
    const double y1 = (std::max)(bottom(), other.bottom());
    return JZRectF(x0, y0, x1 - x0, y1 - y0);
}

bool JZRectF::intersects(const JZRectF& other) const
{
    return m_x < other.m_x + other.m_w && other.m_x < m_x + m_w &&
           m_y < other.m_y + other.m_h && other.m_y < m_y + m_h;
}
