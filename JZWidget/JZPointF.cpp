#include "JZPointF.h"

JZPointF::JZPointF() = default;

JZPointF::JZPointF(double x, double y)
    : m_x(x), m_y(y)
{
}

double JZPointF::x() const { return m_x; }
double JZPointF::y() const { return m_y; }
void JZPointF::setX(double x) { m_x = x; }
void JZPointF::setY(double y) { m_y = y; }
void JZPointF::setPoint(double x, double y) { m_x = x; m_y = y; }

bool JZPointF::isNull() const { return m_x == 0.0 && m_y == 0.0; }

bool JZPointF::operator==(const JZPointF& o) const
{
    return m_x == o.m_x && m_y == o.m_y;
}

bool JZPointF::operator!=(const JZPointF& o) const
{
    return !(*this == o);
}

JZPointF JZPointF::operator+(const JZPointF& other) const
{
    return JZPointF(m_x + other.m_x, m_y + other.m_y);
}

JZPointF JZPointF::operator-(const JZPointF& other) const
{
    return JZPointF(m_x - other.m_x, m_y - other.m_y);
}

JZPointF& JZPointF::operator+=(const JZPointF& other)
{
    m_x += other.m_x;
    m_y += other.m_y;
    return *this;
}

JZPointF& JZPointF::operator-=(const JZPointF& other)
{
    m_x -= other.m_x;
    m_y -= other.m_y;
    return *this;
}
