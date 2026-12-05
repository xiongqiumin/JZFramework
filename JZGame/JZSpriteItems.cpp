#include "JZSpriteItems.h"

#include "JZPainter.h"
#include "JZPen.h"

#include <algorithm>
#include <cmath>

// ============================================================================
// JZShapeSprite
// ============================================================================
void JZShapeSprite::paintShape(JZPainter* p, bool ellipse) const
{
    if (!p)
        return;

    if (width <= 0 || height <= 0)
        return;

    // 整体不透明度: 走 painter 通道 (外层 draw 有 save/restore, 不会漏到别的精灵)
    p->setOpacity(alpha);

    // 锚点对齐: 把几何左上角从局部原点挪到锚点处 ((0,0)=左上角)
    const int ox = (int)(-anchorX * width);
    const int oy = (int)(-anchorY * height);
    const int iw = (int)width;
    const int ih = (int)height;

    if (ellipse) {
        p->fillEllipse(ox, oy, iw, ih, color);
        if (borderWidth > 0) {
            p->setPen(JZPen(borderColor, borderWidth));
            p->drawEllipse(ox, oy, iw, ih);
        }
    } else {
        p->fillRect(ox, oy, iw, ih, color);
        if (borderWidth > 0) {
            p->setPen(JZPen(borderColor, borderWidth));
            p->drawRect(ox, oy, iw, ih);
        }
    }
}

void JZRectSprite::onDraw(JZPainter* p) const
{
    paintShape(p, false);
}

void JZEllipseSprite::onDraw(JZPainter* p) const
{
    paintShape(p, true);
}

// ============================================================================
// JZLineSprite
// ============================================================================
void JZLineSprite::onDraw(JZPainter* p) const
{
    if (!p)
        return;
    p->setOpacity(alpha);
    p->setPen(JZPen(color, lineWidth));
    p->drawLine((int)x1, (int)y1, (int)x2, (int)y2);
}

JZShape2D JZLineSprite::shapeWorld() const
{
    // 与 draw() 的变换顺序一致: translate -> rotate -> scale -> flipX。
    const double kDeg2Rad = 3.14159265358979323846 / 180.0;
    const double c = std::cos(rotation * kDeg2Rad);
    const double s = std::sin(rotation * kDeg2Rad);

    auto toWorld = [&](double lx, double ly, double& ox, double& oy) {
        double px = lx * scaleX;
        const double py = ly * scaleY;
        if (flipX)
            px = -px;
        ox = x + px * c - py * s;
        oy = y + px * s + py * c;
    };

    double ax = 0, ay = 0, bx = 0, by = 0;
    toWorld(x1, y1, ax, ay);
    toWorld(x2, y2, bx, by);

    const double sc = std::max(std::fabs(scaleX), std::fabs(scaleY));
    const double r = std::max(0.5, 0.5 * lineWidth * (sc > 0.0 ? sc : 1.0));
    return JZShape2D::capsule(ax, ay, bx, by, r);
}

JZRectF JZLineSprite::body() const
{
    // 不用基类的锚点中心 AABB: 线段的端点可以完全偏在一侧, 旋转后更是如此。
    return shapeWorld().bounds();
}

// ============================================================================
// JZPixmapSprite
// ============================================================================
void JZPixmapSprite::onDraw(JZPainter* p) const
{
    if (!p || texture.isNull() || width <= 0 || height <= 0)
        return;

    p->setOpacity(alpha);
    p->drawPixmap(texture, (int)(-anchorX * width), (int)(-anchorY * height),
                  (int)width, (int)height);
}

// ============================================================================
// JZTextSprite
// ============================================================================
void JZTextSprite::onDraw(JZPainter* p) const
{
    if (!p || text.empty() || width <= 0 || height <= 0)
        return;

    p->setOpacity(alpha);
    p->setFont(font);
    p->setPen(JZPen(color));
    // drawText(x,y) 的 y 是文本左上角 (top-left 对齐), 与其余图元的锚点语义一致。
    p->drawText((int)(-anchorX * width), (int)(-anchorY * height), text.c_str());
}
