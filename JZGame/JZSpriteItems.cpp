#include "JZSpriteItems.h"

#include "JZFontMetrics.h"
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

    double w = 0, h = 0;
    effectiveSize(w, h);
    if (w <= 0 || h <= 0)
        return;

    // 整体不透明度: 走 painter 通道 (外层 draw 有 save/restore, 不会漏到别的精灵)
    p->setOpacity(alpha);

    // 锚点对齐: 把几何左上角从局部原点挪到锚点处 ((0,0)=左上角)
    const int ox = (int)(-anchorX * w);
    const int oy = (int)(-anchorY * h);
    const int iw = (int)w;
    const int ih = (int)h;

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
void JZLineSprite::effectiveSize(double& w, double& h) const
{
    // 只要保证 > 0 (JZSprite::draw 会用它做"有东西可画"的门禁);
    // 真实几何在 onDraw 里直接画端点。
    w = std::max(1.0, std::fabs(x2 - x1) + lineWidth);
    h = std::max(1.0, std::fabs(y2 - y1) + lineWidth);
}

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
void JZPixmapSprite::effectiveSize(double& w, double& h) const
{
    w = width;
    h = height;
    if (w > 0 && h > 0)
        return;
    if (!texture.isNull()) {
        w = texture.width();
        h = texture.height();
    }
}

void JZPixmapSprite::onDraw(JZPainter* p) const
{
    if (!p || texture.isNull())
        return;

    double w = 0, h = 0;
    effectiveSize(w, h);
    if (w <= 0 || h <= 0)
        return;

    p->setOpacity(alpha);
    p->drawPixmap(texture, (int)(-anchorX * w), (int)(-anchorY * h),
                  (int)w, (int)h);
}

// ============================================================================
// JZTextSprite
// ============================================================================
void JZTextSprite::effectiveSize(double& w, double& h) const
{
    w = width;
    h = height;
    if (w > 0 && h > 0)
        return;
    if (text.empty()) {
        w = 0;
        h = 0;
        return;
    }
    // 与 JZPainter::drawText(x,y,text) 同一口径 (emoji 感知测宽)。
    w = JZFontMetrics::textWidth(text, font);
    h = JZFontMetrics::textHeight(font);
}

void JZTextSprite::onDraw(JZPainter* p) const
{
    if (!p || text.empty())
        return;

    double w = 0, h = 0;
    effectiveSize(w, h);
    if (w <= 0 || h <= 0)
        return;

    p->setOpacity(alpha);
    p->setFont(font);
    p->setPen(JZPen(color));
    // drawText(x,y) 的 y 是文本左上角 (top-left 对齐), 与其余图元的锚点语义一致。
    p->drawText((int)(-anchorX * w), (int)(-anchorY * h), text.c_str());
}
