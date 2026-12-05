// JZShape2D 精确碰撞自检: Rect/Circle/Capsule 的包含与相交,
// 以及"精灵两层判定" (body 粗筛 -> shapeWorld 精确)。
#include "JZImage.h"
#include "JZPainter.h"
#include "JZShape2D.h"
#include "JZSpriteItems.h"
#include "JZSpriteLayer.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_checks = 0;
int g_failed = 0;

struct RecordSprite : public JZSprite
{
    std::vector<std::string>* log = nullptr;
    std::string tag;

    void onDraw(JZPainter*) const override
    {
        if (log)
            log->push_back(tag);
    }
};

void check(bool ok, const char* what)
{
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

} // namespace

int test_game_shape()
{
    // ---- Rect: -50..50, -25..25 ----
    const JZShape2D rc = JZShape2D::rect(0, 0, 50, 25);
    check(rc.containsPoint(0, 0) && rc.containsPoint(50, 25) && !rc.containsPoint(51, 0),
          "rect contains point");
    check(rc.intersects(JZShape2D::rect(90, 0, 50, 25)), "rect overlaps rect");
    check(!rc.intersects(JZShape2D::rect(101, 0, 50, 25)), "rect apart from rect");

    // ---- Circle: 圆心在矩形右侧, 半径刚好碰到矩形右边缘 ----
    const JZShape2D cNear = JZShape2D::circle(60, 0, 12);   // 到边 10 <= 12
    check(cNear.intersects(rc), "circle near rect edge touches");
    check(!JZShape2D::circle(70, 0, 12).intersects(rc), "circle too far from rect");
    check(cNear.containsPoint(60, 11) && !cNear.containsPoint(60, 13), "circle contains radius");
    check(JZShape2D::circle(0, 0, 5).intersects(JZShape2D::circle(9, 0, 5)), "circle-circle touch");
    check(!JZShape2D::circle(0, 0, 5).intersects(JZShape2D::circle(11, 0, 5)), "circle-circle apart");

    // ---- Capsule: 沿 x 轴 0..100, 半径 5 ----
    const JZShape2D cap = JZShape2D::capsule(0, 0, 100, 0, 5);
    check(cap.containsPoint(50, 0) && cap.containsPoint(0, 5) && !cap.containsPoint(50, 6),
          "capsule contains point");
    check(cap.intersects(JZShape2D::circle(50, 9, 4)), "capsule-circle touch (9 <= 5+4)");
    check(!cap.intersects(JZShape2D::circle(50, 10, 4)), "capsule-circle apart");
    check(cap.intersects(JZShape2D::capsule(50, 8, 150, 8, 4)), "capsule-capsule touch (8 <= 9)");
    check(!cap.intersects(JZShape2D::capsule(50, 11, 150, 11, 4)), "capsule-capsule apart");
    check(cap.intersects(JZShape2D::rect(JZRectF(95, -2, 20, 4))), "capsule crosses rect");
    check(!cap.intersects(JZShape2D::rect(JZRectF(98, 8, 20, 4))), "capsule misses rect above radius");

    // ---- 精灵: hitRadius 让精确形状小于 AABB ----
    JZRectSprite s;
    s.x = 100;
    s.y = 100;
    s.width = 40;
    s.height = 40;
    s.hitRadius = 5;
    const JZRectF sb = s.body();
    check(sb.x() == 80.0 && sb.width() == 40.0, "body stays the 40px AABB");
    check(s.hitTest(103, 100) && !s.hitTest(110, 100), "hitTest uses circle, not AABB");

    s.scaleX = s.scaleY = 2.0;
    check(s.shapeWorld().r == 10.0, "hitRadius follows scale");
    s.scaleX = s.scaleY = 1.0;

    // ---- Layer: AABB 命中但形状不命中 ⇒ 不回调 ----
    JZSpriteLayer layer;
    JZSprite& b = layer.create<JZRectSprite>();
    b.x = 100;
    b.y = 100;
    b.width = 40;
    b.height = 40;
    b.hitRadius = 5;

    int cornerHits = 0;
    layer.forEachOverlap(JZShape2D::circle(119, 119, 1), [&](JZSprite&) { ++cornerHits; });
    check(cornerHits == 0, "forEachOverlap rejects AABB-only overlap");

    int preciseHits = 0;
    layer.forEachOverlap(JZShape2D::circle(103, 100, 1), [&](JZSprite&) { ++preciseHits; });
    check(preciseHits == 1, "forEachOverlap accepts precise overlap");

    int bodyHits = 0;
    layer.forEachOverlap(JZRectF::fromCenter(100, 100, 10, 10), [&](JZSprite&) { ++bodyHits; });
    check(bodyHits == 1, "JZRectF overload still works");

    // ---- 两个精灵之间的判定: 矩形 AABB 相交但圆不相交 ----
    JZRectSprite bigA;
    bigA.x = 0;
    bigA.y = 0;
    bigA.width = 40;
    bigA.height = 40;
    bigA.hitRadius = 4;
    JZRectSprite bigB;
    bigB.x = 30;      // AABB 相交 (A: -20..20, B: 10..50)
    bigB.y = 30;
    bigB.width = 40;
    bigB.height = 40;
    bigB.hitRadius = 4;
    check(!bigA.collidesWith(bigB), "sprite collidesWith rejects circle miss inside AABB");
    bigB.x = 5;
    bigB.y = 5;
    check(bigA.collidesWith(bigB), "sprite collidesWith accepts circle hit");

    // ---- 线段: 局部端点, 精确形状 = capsule, 跟随 rotation ----
    JZLineSprite ln;
    ln.x1 = 0;
    ln.y1 = 0;
    ln.x2 = 100;
    ln.y2 = 0;
    ln.lineWidth = 2;                  // capsule 半径 = 1
    check(ln.shapeWorld().intersects(JZShape2D::circle(50, 2, 1)), "line hits within half width");
    check(!ln.shapeWorld().intersects(JZShape2D::circle(50, 3, 1)), "line misses beyond half width");
    ln.x1 = -50;
    ln.x2 = 50;
    ln.rotation = 90;
    check(ln.shapeWorld().intersects(JZShape2D::circle(0, 50, 1)), "rotated line follows transform");

    // ---- 文字: width/height 即可绘制区域 ----
    JZTextSprite t;
    t.text = "Hello";
    t.font = JZFont(16);
    t.width = 50;
    t.height = 20;
    const JZRectF tb = t.body();
    check(tb.width() == 50 && tb.height() == 20, "text uses explicit width/height");
    t.width = 0;
    t.height = 0;
    const JZRectF te = t.body();
    check(te.width() == 0 && te.height() == 0, "zero drawable area has no extent");

    // ---- 父子精灵: 子 z 只排兄弟, 父子树整体跟随父 z ----
    JZImage image = JZImage::create(8, 8);
    JZPainter painter(image);
    JZSpriteLayer tree;
    std::vector<std::string> order;

    JZSprite& parentA = tree.create<RecordSprite>();
    JZSprite& parentB = tree.create<RecordSprite>();
    static_cast<RecordSprite&>(parentA).log = &order;
    static_cast<RecordSprite&>(parentA).tag = "A";
    static_cast<RecordSprite&>(parentB).log = &order;
    static_cast<RecordSprite&>(parentB).tag = "B";
    parentB.z = 10;

    JZSprite& childLow = parentA.createChild<RecordSprite>();
    JZSprite& childHigh = parentA.createChild<RecordSprite>();
    static_cast<RecordSprite&>(childLow).log = &order;
    static_cast<RecordSprite&>(childLow).tag = "A-low";
    static_cast<RecordSprite&>(childHigh).log = &order;
    static_cast<RecordSprite&>(childHigh).tag = "A-high";
    childLow.z = -1;
    childHigh.z = 1;

    JZSprite& behind = parentA.createChild<RecordSprite>();
    static_cast<RecordSprite&>(behind).log = &order;
    static_cast<RecordSprite&>(behind).tag = "A-behind";
    behind.stackBehindParent = true;
    behind.z = 100;

    JZSprite& childB = parentB.createChild<RecordSprite>();
    static_cast<RecordSprite&>(childB).log = &order;
    static_cast<RecordSprite&>(childB).tag = "B-child";
    childB.z = -100;

    check(childLow.parent() == &parentA && parentA.childCount() == 3,
          "sprite children are owned by parent");
    tree.draw(&painter);
    check(order.size() == 6 && order[0] == "A-behind" && order[1] == "A" &&
          order[2] == "A-low" && order[3] == "A-high" &&
          order[4] == "B" && order[5] == "B-child",
          "child z sorts siblings and parent z keeps whole subtree together");

    std::unique_ptr<JZSprite> detached = parentA.takeChild(&childHigh);
    check(detached.get() == &childHigh && !childHigh.hasParent() && parentA.childCount() == 2,
          "takeChild transfers ownership and clears parent");

    std::printf("shape_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
