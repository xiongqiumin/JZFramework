#include "JZSprite.h"
#include "JZPainter.h"

#include <algorithm>
#include <cmath>

JZSprite::~JZSprite() = default;

void JZSprite::effectiveSize(double& w, double& h) const
{
    w = width;
    h = height;
}

void JZSprite::draw(JZPainter* p) const
{
    if (!p || !visible || alpha <= 0.0)
        return;

    double w = 0, h = 0;
    effectiveSize(w, h);
    if (w <= 0 || h <= 0)
        return;

    // 模板方法: 状态与变换的统一管线, 子类只碰 onDraw
    p->save();
    p->translate(x, y);
    if (rotation != 0.0)
        p->rotate(rotation);
    if (scaleX != 1.0 || scaleY != 1.0)
        p->scale(scaleX, scaleY);
    // 绕锚点水平镜像: 放在缩放之后, 翻转的是"最终外观", 不影响缩放语义。
    if (flipX)
        p->scale(-1.0, 1.0);
    onDraw(p);
    p->restore();
}

JZShape2D JZSprite::shapeWorld() const
{
    if (hitRadius > 0.0) {
        const double s = std::max(std::fabs(scaleX), std::fabs(scaleY));
        return JZShape2D::circle(x, y, hitRadius * (s > 0.0 ? s : 1.0));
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

    // 负缩放按"镜像"处理: 尺寸取绝对值, 方向并进 leftFactor/topFactor ——
    // 否则 w*scaleX 会算出负宽度, intersects() 直接失效。
    const double sw = w * std::fabs(scaleX);
    const double sh = h * std::fabs(scaleY);
    // 两种翻转叠加 = 不翻 (draw(): rotate/scale 之后再 flipX 做 scale(-1,1))。
    const bool mirrorX = (scaleX < 0) != flipX;
    const bool mirrorY = (scaleY < 0);
    const double leftFactor = mirrorX ? (1.0 - anchorX) : anchorX;
    const double topFactor = mirrorY ? (1.0 - anchorY) : anchorY;
    return JZRectF(x - leftFactor * sw, y - topFactor * sh, sw, sh);
}
