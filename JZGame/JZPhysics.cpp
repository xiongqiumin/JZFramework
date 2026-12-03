#include "JZPhysics.h"
#include "JZPen.h"
#include "JZPainter.h"
#include "JZSpriteLayer.h"
#include "JZTileMap.h"

#include <algorithm>
#include <cmath>

namespace {

// 接触容差 (世界单位): 站在地面/贴墙时, 垂直方向的重叠判定的皮肤宽度。
// 没有它, 脚底与砖面浮点相差 1e-12 就会让地面砖挡住横向移动。
const double kSkin = 0.01;

bool passFilter(uint32_t layerA, uint32_t maskA, uint32_t layerB, uint32_t maskB)
{
    return (layerA & maskB) != 0 && (layerB & maskA) != 0;
}

// 沿单轴扫掠: 当前上限是 limit (与 positive 同向), 撞到这个障碍后还能走多远。
// 判据是"AABB 间隙", 所以对任意速度都不会穿模; 静态形状一律按外接框处理。
double axisLimit(const JZRectF& box, bool positive, double limit, bool axisX,
                 const JZRectF& solid, bool& hit)
{
    if (axisX) {
        // 另一轴必须真的重叠 (留 skin)
        if (solid.y() >= box.y() + box.height() - kSkin || solid.y() + solid.height() <= box.y() + kSkin)
            return limit;
        if (positive) {
            const double gap = solid.x() - (box.x() + box.width());
            if (gap >= -kSkin && gap < limit) {
                hit = true;
                return std::max(0.0, gap);
            }
        } else {
            const double gap = (solid.x() + solid.width()) - box.x();
            if (gap <= kSkin && gap > limit) {
                hit = true;
                return std::min(0.0, gap);
            }
        }
    } else {
        if (solid.x() >= box.x() + box.width() - kSkin || solid.x() + solid.width() <= box.x() + kSkin)
            return limit;
        if (positive) {
            const double gap = solid.y() - (box.y() + box.height());
            if (gap >= -kSkin && gap < limit) {
                hit = true;
                return std::max(0.0, gap);
            }
        } else {
            const double gap = (solid.y() + solid.height()) - box.y();
            if (gap <= kSkin && gap > limit) {
                hit = true;
                return std::min(0.0, gap);
            }
        }
    }
    return limit;
}

// 射线 vs 轴对齐矩形 (slab)。t 归一化 [0,1]; 起点在矩形内返回 false (调用方另行判 contains)。
bool rayRect(double x0, double y0, double dx, double dy, const JZRectF& r,
             double& t, double& nx, double& ny)
{
    double tmin = 0.0, tmax = 1.0;
    int axis = -1;
    double sign = 0.0;

    if (std::fabs(dx) < 1e-12) {
        if (x0 < r.x() || x0 > r.x() + r.width())
            return false;
    } else {
        const double inv = 1.0 / dx;
        double t1 = (r.x() - x0) * inv;
        double t2 = (r.x() + r.width() - x0) * inv;
        if (t1 > t2)
            std::swap(t1, t2);
        if (t1 > tmin) {
            tmin = t1;
            axis = 0;
            sign = (dx > 0.0) ? -1.0 : 1.0;
        }
        tmax = std::min(tmax, t2);
        if (tmin > tmax)
            return false;
    }

    if (std::fabs(dy) < 1e-12) {
        if (y0 < r.y() || y0 > r.y() + r.height())
            return false;
    } else {
        const double inv = 1.0 / dy;
        double t1 = (r.y() - y0) * inv;
        double t2 = (r.y() + r.height() - y0) * inv;
        if (t1 > t2)
            std::swap(t1, t2);
        if (t1 > tmin) {
            tmin = t1;
            axis = 1;
            sign = (dy > 0.0) ? -1.0 : 1.0;
        }
        tmax = std::min(tmax, t2);
        if (tmin > tmax)
            return false;
    }

    if (axis < 0)          // 起点在矩形内部
        return false;
    t = tmin;
    nx = (axis == 0) ? sign : 0.0;
    ny = (axis == 1) ? sign : 0.0;
    return true;
}

bool rayCircle(double x0, double y0, double dx, double dy, const JZShape2D& c,
               double& t, double& nx, double& ny)
{
    const double fx = x0 - c.cx;
    const double fy = y0 - c.cy;
    const double a = dx * dx + dy * dy;
    const double b = 2.0 * (fx * dx + fy * dy);
    const double cc = fx * fx + fy * fy - c.r * c.r;
    const double disc = b * b - 4.0 * a * cc;
    if (disc < 0.0)
        return false;

    const double sq = std::sqrt(disc);
    double hit = (-b - sq) / (2.0 * a);
    if (hit < 0.0)
        hit = (-b + sq) / (2.0 * a);      // 起点在圆内
    if (hit < 0.0 || hit > 1.0)
        return false;

    t = hit;
    const double px = x0 + dx * hit - c.cx;
    const double py = y0 + dy * hit - c.cy;
    const double len = std::sqrt(px * px + py * py);
    if (len > 1e-9) {
        nx = px / len;
        ny = py / len;
    } else {
        const double l2 = std::sqrt(a);
        nx = -dx / l2;
        ny = -dy / l2;
    }
    return true;
}

// 近似: 沿射线采样找第一个"在胶囊内"的点, 再二分到边界。
// (胶囊的解析入射点要解线段-圆组合, 收益不值; 子弹/视线用这个精度足够)
bool rayCapsule(double x0, double y0, double dx, double dy, const JZShape2D& s,
                double& t, double& nx, double& ny)
{
    const double len = std::sqrt(dx * dx + dy * dy);
    const double stepLen = std::max(1.0, s.r * 0.5);
    int n = (int)std::ceil(len / stepLen);
    n = std::max(8, std::min(n, 128));

    double prev = 0.0;
    for (int i = 1; i <= n; ++i) {
        const double u = (double)i / (double)n;
        if (!s.containsPoint(x0 + dx * u, y0 + dy * u)) {
            prev = u;
            continue;
        }
        double lo = prev, hi = u;
        for (int k = 0; k < 12; ++k) {
            const double mid = 0.5 * (lo + hi);
            if (s.containsPoint(x0 + dx * mid, y0 + dy * mid))
                hi = mid;
            else
                lo = mid;
        }
        t = hi;

        // 法线: 命中点到中轴的垂直方向
        const double px = x0 + dx * t;
        const double py = y0 + dy * t;
        const double vx = s.bx - s.cx, vy = s.by - s.cy;
        const double l2 = vx * vx + vy * vy;
        double w = (l2 > 1e-12) ? (((px - s.cx) * vx + (py - s.cy) * vy) / l2) : 0.0;
        w = std::max(0.0, std::min(1.0, w));
        const double qx = s.cx + vx * w;
        const double qy = s.cy + vy * w;
        const double dl = std::sqrt((px - qx) * (px - qx) + (py - qy) * (py - qy));
        if (dl > 1e-9) {
            nx = (px - qx) / dl;
            ny = (py - qy) / dl;
        } else {
            nx = 0.0;
            ny = 0.0;
        }
        return true;
    }
    return false;
}

bool rayShape(const JZShape2D& s, double x0, double y0, double dx, double dy,
              double& t, double& nx, double& ny)
{
    switch (s.kind) {
    case JZShape2D::Circle:
        return rayCircle(x0, y0, dx, dy, s, t, nx, ny);
    case JZShape2D::Capsule:
        return rayCapsule(x0, y0, dx, dy, s, t, nx, ny);
    default:
        return rayRect(x0, y0, dx, dy, s.bounds(), t, nx, ny);
    }
}

// 两个体重叠时按"重叠较小轴"推开; 静态方不动, 双动态各一半。
void separatePair(JZPhysicsBody& a, JZPhysicsBody& b)
{
    const JZRectF ba = a.shape.bounds();
    const JZRectF bb = b.shape.bounds();
    const double ox = std::min(ba.x() + ba.width(), bb.x() + bb.width()) - std::max(ba.x(), bb.x());
    const double oy = std::min(ba.y() + ba.height(), bb.y() + bb.height()) - std::max(ba.y(), bb.y());
    if (ox <= 0.0 || oy <= 0.0)
        return;

    const bool dynA = !a.isStatic;
    const bool dynB = !b.isStatic;
    const double shareA = dynA ? (dynB ? 0.5 : 1.0) : 0.0;
    const double shareB = dynB ? (dynA ? 0.5 : 1.0) : 0.0;

    if (ox < oy) {
        const double dir = (ba.centerX() < bb.centerX()) ? -1.0 : 1.0;
        if (shareA > 0.0)
            a.shape.translate(dir * ox * shareA, 0.0);
        if (shareB > 0.0)
            b.shape.translate(-dir * ox * shareB, 0.0);
    } else {
        const double dir = (ba.centerY() < bb.centerY()) ? -1.0 : 1.0;
        if (shareA > 0.0)
            a.shape.translate(0.0, dir * oy * shareA);
        if (shareB > 0.0)
            b.shape.translate(0.0, -dir * oy * shareB);
    }
}

} // namespace

JZPhysicsWorld::JZPhysicsWorld()
{
    m_index.setCellSize(64.0);
}

JZPhysicsWorld::~JZPhysicsWorld() = default;

JZPhysicsBody* JZPhysicsWorld::addBody(JZPhysicsBody* body)
{
    if (!body)
        return nullptr;
    if (std::find(m_bodies.begin(), m_bodies.end(), body) == m_bodies.end())
        m_bodies.push_back(body);
    return body;
}

void JZPhysicsWorld::removeBody(JZPhysicsBody* body)
{
    m_bodies.erase(std::remove(m_bodies.begin(), m_bodies.end(), body), m_bodies.end());
}

void JZPhysicsWorld::clearBodies()
{
    m_bodies.clear();
}

JZMoveResult JZPhysicsWorld::moveAndSlide(JZShape2D& moving, double dx, double dy,
                                          uint32_t layer, uint32_t mask)
{
    JZMoveResult res;
    if (dx == 0.0 && dy == 0.0)
        return res;

    const double startCx = moving.cx;
    const double startCy = moving.cy;

    // 分轴扫掠: 每轴先算出"最远能走多远", 再一次性平移到位。
    // 因为是扫掠 (拿整段位移的包围盒去查), 任意速度都不会穿模, 不需要子步。
    if (dx != 0.0) {
        const JZRectF box = moving.bounds();
        const JZRectF swept(std::min(box.x(), box.x() + dx), box.y(),
                           std::fabs(dx) + box.width(), box.height());
        bool hit = false;
        double limit = dx;

        if (m_map) {
            m_map->forEachSolid(swept, [&](const JZRectF& tb, int) {
                limit = axisLimit(box, dx > 0.0, limit, true, tb, hit);
            });
        }
        for (JZPhysicsBody* b : m_bodies) {
            if (!b || !b->enabled || b->isTrigger || !b->isStatic)
                continue;
            if (!passFilter(layer, mask, b->layer, b->mask))
                continue;
            limit = axisLimit(box, dx > 0.0, limit, true, b->shape.bounds(), hit);
        }

        moving.translate(limit, 0.0);
        if (hit) {
            res.blockedX = true;
            res.nx = (dx > 0.0) ? -1.0 : 1.0;
        }
    }

    if (dy != 0.0) {
        const JZRectF box = moving.bounds();
        const JZRectF swept(box.x(), std::min(box.y(), box.y() + dy),
                           box.width(), std::fabs(dy) + box.height());
        bool hit = false;
        double limit = dy;

        if (m_map) {
            m_map->forEachSolid(swept, [&](const JZRectF& tb, int) {
                limit = axisLimit(box, dy > 0.0, limit, false, tb, hit);
            });
        }
        for (JZPhysicsBody* b : m_bodies) {
            if (!b || !b->enabled || b->isTrigger || !b->isStatic)
                continue;
            if (!passFilter(layer, mask, b->layer, b->mask))
                continue;
            limit = axisLimit(box, dy > 0.0, limit, false, b->shape.bounds(), hit);
        }

        moving.translate(0.0, limit);
        if (hit) {
            res.blockedY = true;
            res.ny = (dy > 0.0) ? -1.0 : 1.0;
        }
    }

    res.appliedDx = moving.cx - startCx;
    res.appliedDy = moving.cy - startCy;
    res.onGround = res.blockedY && dy > 0.0;
    res.onCeiling = res.blockedY && dy < 0.0;
    return res;
}

JZMoveResult JZPhysicsWorld::moveRect(double& cx, double& cy, double hw, double hh,
                                      double dx, double dy, uint32_t layer, uint32_t mask)
{
    JZShape2D s = JZShape2D::rect(cx, cy, hw, hh);
    const JZMoveResult r = moveAndSlide(s, dx, dy, layer, mask);
    cx = s.cx;
    cy = s.cy;
    return r;
}

JZMoveResult JZPhysicsWorld::moveCircle(double& cx, double& cy, double r,
                                        double dx, double dy, uint32_t layer, uint32_t mask)
{
    JZShape2D s = JZShape2D::circle(cx, cy, r);
    const JZMoveResult res = moveAndSlide(s, dx, dy, layer, mask);
    cx = s.cx;
    cy = s.cy;
    return res;
}

void JZPhysicsWorld::step(double dt)
{
    if (!(dt > 0.0))
        return;

    for (JZPhysicsBody* b : m_bodies) {
        if (!b || !b->enabled || b->isStatic)
            continue;

        if (b->gravityScale != 0.0) {
            b->vx += m_gx * b->gravityScale * dt;
            b->vy += m_gy * b->gravityScale * dt;
        }
        if (b->drag > 0.0) {
            const double k = 1.0 / (1.0 + b->drag * dt);
            b->vx *= k;
            b->vy *= k;
        }
        if (b->maxSpeed > 0.0) {
            const double sp2 = b->vx * b->vx + b->vy * b->vy;
            if (sp2 > b->maxSpeed * b->maxSpeed) {
                const double k = b->maxSpeed / std::sqrt(sp2);
                b->vx *= k;
                b->vy *= k;
            }
        }

        const JZMoveResult r = moveAndSlide(b->shape, b->vx * dt, b->vy * dt, b->layer, b->mask);
        b->lastMove = r;
        if (r.blockedX)
            b->vx = 0.0;
        if (r.blockedY)
            b->vy = 0.0;
    }

    // 注意: 位置分离是**无条件**的 —— 没设回调时两个动态体也必须被推开,
    // 否则它们会直接互相穿过 (回调只是"顺便通知", 不是分离的开关)。
    if (m_bodies.size() < 2)
        return;

    // 接触检测用移动后的位置重建一次宽相 (每步一次, O(n))。
    m_index.clear();
    for (JZPhysicsBody* b : m_bodies) {
        if (b && b->enabled)
            m_index.insert(b, b->shape.bounds());
    }

    for (JZPhysicsBody* a : m_bodies) {
        if (!a || !a->enabled || a->isStatic)
            continue;
        m_index.query(a->shape.bounds(), m_hits);
        for (const void* p : m_hits) {
            JZPhysicsBody* b = static_cast<JZPhysicsBody*>(const_cast<void*>(p));
            if (!b || b == a || !b->enabled)
                continue;
            // 两个动态体都会遍历到对方, 用指针序只处理一次。
            if (!b->isStatic && !std::less<const JZPhysicsBody*>()(a, b))
                continue;
            if (!passFilter(a->layer, a->mask, b->layer, b->mask))
                continue;
            if (!a->shape.intersects(b->shape))
                continue;

            if (a->isTrigger || b->isTrigger) {
                if (onTrigger)
                    onTrigger(*a, *b);
                continue;
            }
            if (onContact)
                onContact(*a, *b);
            separatePair(*a, *b);
        }
    }
}

JZRayHit JZPhysicsWorld::raycast(double x0, double y0, double x1, double y1,
                                 uint32_t mask, const void* ignore) const
{
    JZRayHit best;
    const double dx = x1 - x0;
    const double dy = y1 - y0;
    if (dx * dx + dy * dy < 1e-12) {
        m_lastRay = best;
        return best;
    }

    // ---- 瓦片 ----
    if (m_map && !m_map->isEmpty()) {
        // 轴对齐的射线会让包围盒退化成一个点/一条线, JZRectF::intersects 是严格
        // 半开区间, 零宽/零高会全部判不中, 所以给一个极小宽度兜底。
        const JZRectF area(std::min(x0, x1), std::min(y0, y1),
                          std::max(std::fabs(dx), 1e-3),
                          std::max(std::fabs(dy), 1e-3));
        m_map->forEachSolid(area, [&](const JZRectF& tb, int id) {
            double t = 0.0, nx = 0.0, ny = 0.0;
            if (!rayRect(x0, y0, dx, dy, tb, t, nx, ny))
                return;
            if (t >= best.t)
                return;
            best.hit = true;
            best.t = t;
            best.x = x0 + dx * t;
            best.y = y0 + dy * t;
            best.nx = nx;
            best.ny = ny;
            best.tileId = id;
            best.body = nullptr;
            best.sprite = nullptr;
        });
    }

    // ---- 体 ----
    for (JZPhysicsBody* b : m_bodies) {
        if (!b || !b->enabled || b->isTrigger)
            continue;
        if (b == ignore)
            continue;
        if ((b->layer & mask) == 0)
            continue;
        double t = 0.0, nx = 0.0, ny = 0.0;
        if (!rayShape(b->shape, x0, y0, dx, dy, t, nx, ny))
            continue;
        if (t >= best.t)
            continue;
        best.hit = true;
        best.t = t;
        best.x = x0 + dx * t;
        best.y = y0 + dy * t;
        best.nx = nx;
        best.ny = ny;
        best.tileId = -1;
        best.body = b;
        best.sprite = nullptr;
    }

    // ---- 精灵 (视线遮挡/点选; 不参与移动阻挡) ----
    // 不走空间索引: 索引要求调用方在移动后重建, 射线是"当下"查询, 线性扫更省心。
    if (m_layer) {
        m_layer->forEach([&](const JZSprite& s) {
            if (!s.visible || s.alpha <= 0.0)
                return;
            if (&s == ignore)
                return;
            const JZShape2D sh = s.shapeWorld();
            double t = 0.0, nx = 0.0, ny = 0.0;
            if (!rayShape(sh, x0, y0, dx, dy, t, nx, ny))
                return;
            if (t >= best.t)
                return;
            best.hit = true;
            best.t = t;
            best.x = x0 + dx * t;
            best.y = y0 + dy * t;
            best.nx = nx;
            best.ny = ny;
            best.tileId = -1;
            best.body = nullptr;
            best.sprite = &s;
        });
    }

    m_lastRay = best;
    return best;
}

void JZPhysicsWorld::debugDraw(JZPainter* painter) const
{
    if (!painter)
        return;

    painter->save();

    for (JZPhysicsBody* b : m_bodies) {
        if (!b || !b->enabled)
            continue;
        const JZColor color = b->isTrigger ? JZColor(255, 210, 80)
                            : b->isStatic ? JZColor(150, 150, 150)
                                          : JZColor(90, 220, 120);
        painter->setPen(JZPen(color, 1));

        const JZShape2D s = b->shape;
        if (s.kind == JZShape2D::Circle) {
            painter->drawEllipse((int)std::lround(s.cx - s.r), (int)std::lround(s.cy - s.r),
                                 (int)std::lround(s.r * 2.0), (int)std::lround(s.r * 2.0));
        } else if (s.kind == JZShape2D::Capsule) {
            painter->drawLine((int)std::lround(s.cx), (int)std::lround(s.cy),
                              (int)std::lround(s.bx), (int)std::lround(s.by));
            painter->drawEllipse((int)std::lround(s.cx - s.r), (int)std::lround(s.cy - s.r),
                                 (int)std::lround(s.r * 2.0), (int)std::lround(s.r * 2.0));
            painter->drawEllipse((int)std::lround(s.bx - s.r), (int)std::lround(s.by - s.r),
                                 (int)std::lround(s.r * 2.0), (int)std::lround(s.r * 2.0));
        } else {
            const JZRectF bb = s.bounds();
            painter->drawRect((int)std::lround(bb.x()), (int)std::lround(bb.y()),
                              (int)std::lround(bb.width()), (int)std::lround(bb.height()));
        }

        if (b->lastMove.onGround) {
            const JZRectF bb = s.bounds();
            painter->drawLine((int)std::lround(bb.x()), (int)std::lround(bb.y() + bb.height()),
                              (int)std::lround(bb.x() + bb.width()), (int)std::lround(bb.y() + bb.height()));
        }
    }

    if (m_lastRay.hit) {
        painter->setPen(JZPen(JZColor(255, 90, 90), 1));
        painter->drawLine((int)std::lround(m_lastRay.x), (int)std::lround(m_lastRay.y),
                          (int)std::lround(m_lastRay.x + m_lastRay.nx * 10.0),
                          (int)std::lround(m_lastRay.y + m_lastRay.ny * 10.0));
        painter->drawEllipse((int)std::lround(m_lastRay.x - 2), (int)std::lround(m_lastRay.y - 2),
                             4, 4);
    }

    painter->restore();
}
