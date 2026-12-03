#ifndef JZ_RECTF_H_
#define JZ_RECTF_H_
#include "JZPointF.h"

// JZRect 的 double 版本 (世界坐标 AABB)。接口与 JZRect 对齐, 实现在 .cpp。
// 坐标约定: (x,y) = 左上角, (w,h) = 尺寸; 重叠测试用 [x,x+w) 半开区间。
class JZFRAMEWORK_API JZRectF
{
public:
    JZRectF();
    JZRectF(double x, double y, double w, double h);

    // 以中心点构造 (世界坐标 AABB 常用)。
    static JZRectF fromCenter(double cx, double cy, double w, double h);

    void clear();

    double x() const;
    double y() const;
    double width() const;
    double height() const;

    void setX(double x);
    void setY(double y);
    void setWidth(double w);
    void setHeight(double h);
    void setRect(double x, double y, double w, double h);

    // 边 (半开区间: right = x + w, bottom = y + h)
    double left() const;
    double top() const;
    double right() const;
    double bottom() const;

    JZPointF topLeft() const;
    JZPointF topRight() const;
    JZPointF bottomLeft() const;
    JZPointF bottomRight() const;

    JZPointF center() const;
    double centerX() const;
    double centerY() const;

    bool contains(double px, double py) const;
    bool contains(const JZPointF& p) const;
    bool isEmpty() const;

    bool operator==(const JZRectF& o) const;
    bool operator!=(const JZRectF& o) const;

    JZRectF intersect(const JZRectF& other) const;
    JZRectF united(const JZRectF& other) const;
    bool intersects(const JZRectF& other) const;

private:
    double m_x = 0.0;
    double m_y = 0.0;
    double m_w = 0.0;
    double m_h = 0.0;
};

#endif // JZ_RECTF_H_
