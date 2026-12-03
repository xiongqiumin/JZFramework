#include "JZShape2D.h"

#include <algorithm>
#include <cmath>

namespace {

double dist2(double ax, double ay, double bx, double by)
{
    const double dx = ax - bx, dy = ay - by;
    return dx * dx + dy * dy;
}

// 点到线段距离 (平方)。
double dist2PointSegment(double px, double py,
                         double ax, double ay, double bx, double by)
{
    const double vx = bx - ax, vy = by - ay;
    const double len2 = vx * vx + vy * vy;
    if (len2 <= 1e-12)
        return dist2(px, py, ax, ay);
    double t = ((px - ax) * vx + (py - ay) * vy) / len2;
    t = std::max(0.0, std::min(1.0, t));
    return dist2(px, py, ax + vx * t, ay + vy * t);
}

// 线段-线段最近距离 (平方)。四个端点到对方线段的距离只是候选之一:
// 两条线段交叉时最近距离是 0, 但端点可能都离对方线段很远, 必须单独判。
double dist2SegmentSegment(double a1x, double a1y, double a2x, double a2y,
                           double b1x, double b1y, double b2x, double b2y)
{
    const double ux = a2x - a1x, uy = a2y - a1y;
    const double vx = b2x - b1x, vy = b2y - b1y;
    const double wx = a1x - b1x, wy = a1y - b1y;
    const double cross = ux * vy - uy * vx;
    if (std::fabs(cross) > 1e-12) {
        const double t = (wx * vy - wy * vx) / cross;
        const double s = (wx * uy - wy * ux) / cross;
        if (t >= 0.0 && t <= 1.0 && s >= 0.0 && s <= 1.0)
            return 0.0;             // 严格相交 (含端点落在对方线上)
    }

    return std::min(
        std::min(dist2PointSegment(a1x, a1y, b1x, b1y, b2x, b2y),
                 dist2PointSegment(a2x, a2y, b1x, b1y, b2x, b2y)),
        std::min(dist2PointSegment(b1x, b1y, a1x, a1y, a2x, a2y),
                 dist2PointSegment(b2x, b2y, a1x, a1y, a2x, a2y)));
}

bool rectContains(const JZShape2D& s, double x, double y)
{
    return std::fabs(x - s.cx) <= s.hw && std::fabs(y - s.cy) <= s.hh;
}

bool circleVsRect(const JZShape2D& c, const JZShape2D& r)
{
    const double nx = std::max(r.cx - r.hw, std::min(c.cx, r.cx + r.hw));
    const double ny = std::max(r.cy - r.hh, std::min(c.cy, r.cy + r.hh));
    return dist2(c.cx, c.cy, nx, ny) <= c.r * c.r;
}

bool rectVsCapsule(const JZShape2D& r, const JZShape2D& cap)
{
    // 端点落在矩形内 ⇒ 相交 (距离公式对"内部点"给的是到边的距离, 必须单独判)
    for (int i = 0; i < 2; ++i) {
        const double px = i == 0 ? cap.cx : cap.bx;
        const double py = i == 0 ? cap.cy : cap.by;
        if (rectContains(r, px, py))
            return true;
    }
    const double x0 = r.cx - r.hw, x1 = r.cx + r.hw;
    const double y0 = r.cy - r.hh, y1 = r.cy + r.hh;
    const double r2 = cap.r * cap.r;
    const double edges[4][4] = {
        {x0, y0, x1, y0}, {x1, y0, x1, y1},
        {x1, y1, x0, y1}, {x0, y1, x0, y0}
    };
    for (const auto& e : edges) {
        if (dist2SegmentSegment(cap.cx, cap.cy, cap.bx, cap.by,
                                e[0], e[1], e[2], e[3]) <= r2)
            return true;
    }
    return false;
}

} // namespace

JZShape2D JZShape2D::rect(const JZRectF& b)
{
    JZShape2D s;
    s.kind = Rect;
    s.cx = b.centerX();
    s.cy = b.centerY();
    s.hw = b.width() * 0.5;
    s.hh = b.height() * 0.5;
    return s;
}

JZShape2D JZShape2D::rect(double cx, double cy, double hw, double hh)
{
    JZShape2D s;
    s.kind = Rect;
    s.cx = cx;
    s.cy = cy;
    s.hw = hw;
    s.hh = hh;
    return s;
}

JZShape2D JZShape2D::circle(double cx, double cy, double r)
{
    JZShape2D s;
    s.kind = Circle;
    s.cx = cx;
    s.cy = cy;
    s.r = r;
    return s;
}

JZShape2D JZShape2D::capsule(double ax, double ay, double bx, double by, double r)
{
    JZShape2D s;
    s.kind = Capsule;
    s.cx = ax;
    s.cy = ay;
    s.bx = bx;
    s.by = by;
    s.r = r;
    return s;
}

JZRectF JZShape2D::bounds() const
{
    switch (kind) {
    case Circle:
        return JZRectF(cx - r, cy - r, r * 2, r * 2);
    case Capsule: {
        const double x0 = std::min(cx, bx) - r;
        const double y0 = std::min(cy, by) - r;
        const double x1 = std::max(cx, bx) + r;
        const double y1 = std::max(cy, by) + r;
        return JZRectF(x0, y0, x1 - x0, y1 - y0);
    }
    default:
        return JZRectF(cx - hw, cy - hh, hw * 2, hh * 2);
    }
}

void JZShape2D::translate(double dx, double dy)
{
    cx += dx;
    cy += dy;
    bx += dx;   // 只有 Capsule 用, Rect/Circle 上保持与 cx/cy 同步, 不会有副作用
    by += dy;
}

bool JZShape2D::containsPoint(double x, double y) const
{
    switch (kind) {
    case Circle:
        return dist2(x, y, cx, cy) <= r * r;
    case Capsule:
        return dist2PointSegment(x, y, cx, cy, bx, by) <= r * r;
    default:
        return rectContains(*this, x, y);
    }
}

bool JZShape2D::intersects(const JZShape2D& o) const
{
    if (kind == Rect && o.kind == Rect)
        return std::fabs(cx - o.cx) <= hw + o.hw && std::fabs(cy - o.cy) <= hh + o.hh;

    if (kind == Circle && o.kind == Circle) {
        const double rr = r + o.r;
        return dist2(cx, cy, o.cx, o.cy) <= rr * rr;
    }
    if (kind == Circle && o.kind == Rect)
        return circleVsRect(*this, o);
    if (kind == Rect && o.kind == Circle)
        return circleVsRect(o, *this);

    if (kind == Circle && o.kind == Capsule) {
        const double rr = r + o.r;
        return dist2PointSegment(cx, cy, o.cx, o.cy, o.bx, o.by) <= rr * rr;
    }
    if (kind == Capsule && o.kind == Circle) {
        const double rr = r + o.r;
        return dist2PointSegment(o.cx, o.cy, cx, cy, bx, by) <= rr * rr;
    }

    if (kind == Capsule && o.kind == Capsule) {
        const double rr = r + o.r;
        return dist2SegmentSegment(cx, cy, bx, by, o.cx, o.cy, o.bx, o.by) <= rr * rr;
    }

    if (kind == Rect && o.kind == Capsule)
        return rectVsCapsule(*this, o);
    if (kind == Capsule && o.kind == Rect)
        return rectVsCapsule(o, *this);

    return false;
}
