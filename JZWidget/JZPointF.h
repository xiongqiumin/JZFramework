#ifndef JZ_POINTF_H_
#define JZ_POINTF_H_
#include "JZGlobal.h"

// JZPoint 的 double 版本: 接口与 JZPoint 对齐, 供 JZRectF 使用。
class JZFRAMEWORK_API JZPointF
{
public:
    JZPointF();
    JZPointF(double x, double y);

    double x() const;
    double y() const;
    void setX(double x);
    void setY(double y);
    void setPoint(double x, double y);

    bool isNull() const;   // x == 0 && y == 0

    bool operator==(const JZPointF& o) const;
    bool operator!=(const JZPointF& o) const;

    JZPointF operator+(const JZPointF& other) const;
    JZPointF operator-(const JZPointF& other) const;
    JZPointF& operator+=(const JZPointF& other);
    JZPointF& operator-=(const JZPointF& other);

private:
    double m_x = 0.0;
    double m_y = 0.0;
};

#endif // JZ_POINTF_H_
