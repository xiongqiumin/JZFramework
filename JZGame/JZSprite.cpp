#include "JZSprite.h"
#include "JZPainter.h"

#include <algorithm>
#include <cmath>

JZSprite::~JZSprite() = default;

void JZSprite::adoptChild(std::unique_ptr<JZSprite> child)
{
    if (!child || child.get() == this)
        return;
    if (child->m_parent == this)
        return;
    if (child->m_parent) {
        std::unique_ptr<JZSprite> detached = child->m_parent->takeChild(child.get());
        child = std::move(detached);
    }
    child->m_parent = this;
    m_children.push_back(std::move(child));
}

std::unique_ptr<JZSprite> JZSprite::takeChild(const JZSprite* child)
{
    for (auto it = m_children.begin(); it != m_children.end(); ++it) {
        if (it->get() != child)
            continue;
        std::unique_ptr<JZSprite> out = std::move(*it);
        m_children.erase(it);
        out->m_parent = nullptr;
        return out;
    }
    return std::unique_ptr<JZSprite>();
}

void JZSprite::removeChild(const JZSprite* child)
{
    takeChild(child);
}

void JZSprite::clearChildren()
{
    while (!m_children.empty())
        removeChild(m_children.back().get());
}

void JZSprite::effectiveSize(double& w, double& h) const
{
    w = width;
    h = height;
}

void JZSprite::draw(JZPainter* p) const
{
    if (!p || !visible || alpha <= 0.0)
        return;

    // 模板方法: 状态与变换的统一管线, 子类只碰 onDraw。
    // 父的变换对整个子树生效: 进入父坐标系后, 子再叠自己的局部变换。
    p->save();
    p->translate(x, y);
    if (rotation != 0.0)
        p->rotate(rotation);
    if (scaleX != 1.0 || scaleY != 1.0)
        p->scale(scaleX, scaleY);
    // 绕锚点水平镜像: 放在缩放之后, 翻转的是"最终外观", 不影响缩放语义。
    if (flipX)
        p->scale(-1.0, 1.0);

    double w = 0, h = 0;
    effectiveSize(w, h);
    drawChildren(p, true);
    if (w > 0 && h > 0)
        onDraw(p);
    drawChildren(p, false);

    p->restore();
}

void JZSprite::drawChildren(JZPainter* p, bool behind) const
{
    if (m_children.empty())
        return;

    m_childDrawList.clear();
    m_childDrawList.reserve(m_children.size());
    for (const auto& child : m_children) {
        if (child->visible && child->alpha > 0.0 && child->stackBehindParent == behind)
            m_childDrawList.push_back(child.get());
    }
    // 兄弟内 z 排序; 同 z 保持插入顺序。父子树整体已由父 z 决定, 不参与兄弟排序。
    std::stable_sort(m_childDrawList.begin(), m_childDrawList.end(),
        [](const JZSprite* a, const JZSprite* b) { return a->z < b->z; });
    for (const JZSprite* child : m_childDrawList)
        child->draw(p);
}

void JZSprite::applyToParent(double& lx, double& ly) const
{
    // 子精灵的 x/y 先按自己的变换映射到父坐标系, 再递归叠加父链。
    double px = lx * scaleX, py = ly * scaleY;
    if (flipX)
        px = -px;
    if (rotation != 0.0) {
        const double r = rotation * 3.14159265358979323846 / 180.0;
        const double c = std::cos(r), s = std::sin(r);
        const double rx = px * c - py * s;
        py = px * s + py * c;
        px = rx;
    }
    lx = x + px;
    ly = y + py;
    if (m_parent)
        m_parent->applyToParent(lx, ly);
}

double JZSprite::worldScaleFactor() const
{
    const double s = std::max(std::fabs(scaleX), std::fabs(scaleY));
    return (s > 0.0 ? s : 1.0) * (m_parent ? m_parent->worldScaleFactor() : 1.0);
}

JZShape2D JZSprite::shapeWorld() const
{
    if (hitRadius > 0.0) {
        double cx = 0, cy = 0;
        applyToParent(cx, cy);
        return JZShape2D::circle(cx, cy, hitRadius * worldScaleFactor());
    }
    return JZShape2D::rect(body());
}

bool JZSprite::collidesWith(const JZSprite& other) const
{
    // 粗筛用精确形状的外接框, 不用 body(): hitRadius/线段端点的形状可能伸出
    // 锚点中心 AABB, 用 body() 会把明明相交的两层判定直接滤掉。
    const JZShape2D mine = shapeWorld();
    const JZShape2D theirs = other.shapeWorld();
    if (!mine.bounds().intersects(theirs.bounds()))
        return false;
    return mine.intersects(theirs);
}

JZRectF JZSprite::body() const
{
    double w = 0, h = 0;
    effectiveSize(w, h);

    // 局部矩形四角逐点映射: 同时处理锚点/负缩放/flipX/旋转/父链。
    const double lx = -anchorX * w, rx = (1.0 - anchorX) * w;
    const double ty = -anchorY * h, by = (1.0 - anchorY) * h;

    double x0 = lx, y0 = ty;
    double x1 = rx, y1 = ty;
    double x2 = lx, y2 = by;
    double x3 = rx, y3 = by;
    applyToParent(x0, y0);
    applyToParent(x1, y1);
    applyToParent(x2, y2);
    applyToParent(x3, y3);

    const double minX = std::min(std::min(x0, x1), std::min(x2, x3));
    const double maxX = std::max(std::max(x0, x1), std::max(x2, x3));
    const double minY = std::min(std::min(y0, y1), std::min(y2, y3));
    const double maxY = std::max(std::max(y0, y1), std::max(y2, y3));
    return JZRectF(minX, minY, maxX - minX, maxY - minY);
}
