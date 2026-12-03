// JZPhysicsWorld / JZSpatialIndex 自检:
//   * 轴分离移动 + 最小位移分离 (墙/地/滑墙/过滤)
//   * 重力积分与落地、高速不穿薄板
//   * 射线 (圆/矩形/瓦片)
//   * 接触 / 触发回调
//   * 空间索引与 forEachOverlap 结果一致
#include "JZPhysics.h"
#include "JZSpatialIndex.h"
#include "JZSpriteItems.h"
#include "JZSpriteLayer.h"
#include "JZTileMap.h"
#include "JZImage.h"
#include "JZPainter.h"

#include <cmath>
#include <cstdio>
#include <vector>

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what)
{
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

void near(double a, double b, const char* what, double eps = 1e-6)
{
    check(std::fabs(a - b) <= eps, what);
    if (std::fabs(a - b) > eps)
        std::printf("      got %.6f, want %.6f\n", a, b);
}

JZTileMap makeFlatMap(int cols, int rows, int solidRow)
{
    JZTileMap m;
    m.setTileset(JZTileset(JZPixmap::fromImage(JZImage::create(64, 32)), 32, 32));
    std::vector<int> tiles((size_t)cols * rows, -1);
    if (solidRow >= 0 && solidRow < rows) {
        for (int c = 0; c < cols; ++c)
            tiles[(size_t)solidRow * cols + c] = 0;
    }
    m.setTiles(cols, rows, tiles);
    return m;
}

} // namespace

int test_game_physics()
{
    // ---- 1. 水平撞墙: 推到墙外侧, 垂直不受影响 ----
    {
        JZPhysicsWorld w;
        JZPhysicsBody wall;
        wall.setRect(100, 50, 10, 50);      // x 90..110, y 0..100
        wall.isStatic = true;
        w.addBody(&wall);

        double cx = 20, cy = 50;
        JZMoveResult r = w.moveRect(cx, cy, 10, 10, 500, 0);
        check(r.blockedX, "wall blocks x");
        check(!r.blockedY, "wall leaves y alone");
        near(cx, 80.0, "stopped at wall's left edge");
        near(cy, 50.0, "y untouched");
        near(r.nx, -1.0, "x normal points back at mover");
        near(r.appliedDx, 60.0, "applied dx is clamped");

        // 斜向: X 被挡, Y 照走 (分轴滑动)
        cx = 20;
        cy = 50;
        r = w.moveRect(cx, cy, 10, 10, 200, 30);
        check(r.blockedX, "diagonal blocked on x");
        near(cx, 80.0, "diagonal x clamped");
        near(cy, 80.0, "diagonal y slides");
    }

    // ---- 2. 重力 + 落地 ----
    {
        JZPhysicsWorld w;
        w.setGravity(0, 900);
        JZPhysicsBody floorBody;
        floorBody.setRect(100, 200, 100, 10);   // 顶面 y = 190
        floorBody.isStatic = true;
        w.addBody(&floorBody);

        JZPhysicsBody box;
        box.setRect(100, 100, 10, 10);
        w.addBody(&box);

        for (int i = 0; i < 120; ++i)
            w.step(1.0 / 60.0);

        check(box.lastMove.onGround, "rests on floor");
        near(box.centerY(), 180.0, "rests with bottom on floor top", 1e-3);
        near(box.vy, 0.0, "vertical velocity killed on landing");
    }

    // ---- 3. 高速下落不穿薄板 (子步) ----
    {
        JZPhysicsWorld w;
        JZPhysicsBody thin;
        thin.setRect(100, 200, 100, 2);         // 只有 4px 厚
        thin.isStatic = true;
        w.addBody(&thin);

        JZPhysicsBody bullet;
        bullet.setRect(100, 100, 6, 6);
        bullet.vy = 12000;                       // 一步 200px, 远超板厚 4px
        w.addBody(&bullet);

        w.step(1.0 / 60.0);
        check(bullet.lastMove.blockedY, "thin plate blocks fast body");
        check(bullet.centerY() < 199.0, "fast body did not tunnel");
        near(bullet.centerY(), 192.0, "fast body stops on plate top", 1e-6);
    }

    // ---- 4. 碰撞过滤: mask 不匹配就穿过去 ----
    {
        JZPhysicsWorld w;
        JZPhysicsBody wall;
        wall.setRect(50, 0, 10, 50);
        wall.isStatic = true;
        wall.layer = 2;
        wall.mask = 0xFFFFFFFFu;
        w.addBody(&wall);

        double cx = 0, cy = 0;
        JZMoveResult r = w.moveRect(cx, cy, 5, 5, 100, 0, 1, 1);   // mask 不含 layer 2
        check(!r.blockedX, "mask filter ignores unlisted layer");
        near(cx, 100.0, "passes through filtered wall");
    }

    // ---- 5. 射线: 圆 / 矩形 ----
    {
        JZPhysicsWorld w;
        JZPhysicsBody circle;
        circle.setCircle(100, 50, 10);
        circle.isStatic = true;
        w.addBody(&circle);

        JZRayHit hit = w.raycast(0, 50, 200, 50);
        check(hit.hit && hit.body == &circle, "ray hits circle");
        near(hit.x, 90.0, "ray hits circle's near side");
        near(hit.nx, -1.0, "circle normal faces the ray");

        check(!w.raycast(0, 200, 200, 200).hit, "ray misses everything");

        JZPhysicsBody rectBody;
        rectBody.setRect(100, 100, 20, 20);     // x 80..120
        rectBody.isStatic = true;
        w.addBody(&rectBody);

        JZRayHit rh = w.raycast(0, 100, 200, 100);
        check(rh.hit && rh.body == &rectBody, "ray hits rect");
        near(rh.x, 80.0, "ray hits rect's left edge");
        check(w.lastRay().hit, "lastRay stores the query");
    }

    // ---- 6. 瓦片: 移动阻挡 + 射线命中 ----
    {
        JZTileMap map = makeFlatMap(8, 8, 4);   // 第 4 行实心: y = 128..160
        JZPhysicsWorld w;
        w.setTileMap(&map);

        double cx = 16, cy = 100;
        JZMoveResult r = w.moveRect(cx, cy, 8, 8, 0, 100);
        check(r.blockedY, "tile row blocks falling");
        near(cy, 120.0, "rests on tile top", 1e-6);

        JZRayHit hit = w.raycast(16, 100, 16, 200);
        check(hit.hit && hit.tileId == 0, "ray reports the hit tile id");
        near(hit.y, 128.0, "ray hits tile top");
    }

    // ---- 7. 接触 / 触发回调 ----
    {
        JZPhysicsWorld w;
        JZPhysicsBody a;
        a.setRect(0, 0, 10, 10);
        JZPhysicsBody b;
        b.setRect(5, 0, 10, 10);
        b.isTrigger = true;
        w.addBody(&a);
        w.addBody(&b);

        int contacts = 0;
        int triggers = 0;
        w.onContact = [&](JZPhysicsBody&, JZPhysicsBody&) { ++contacts; };
        w.onTrigger = [&](JZPhysicsBody&, JZPhysicsBody&) { ++triggers; };
        w.step(1.0 / 60.0);

        check(triggers == 1, "trigger fires exactly once per step");
        check(contacts == 0, "trigger does not count as contact");

        // 关掉触发器 => 普通接触, 且两者被推开
        b.isTrigger = false;
        w.step(1.0 / 60.0);
        check(contacts == 1, "contact fires after trigger is off");
        check(std::fabs(a.centerX() - b.centerX()) > 9.0, "overlapping pair separated");
    }

    // ---- 7b. 没设回调时也要做位置分离 (回调不是分离的开关) ----
    {
        JZPhysicsWorld w;
        JZPhysicsBody a;
        a.setRect(0, 0, 10, 10);
        JZPhysicsBody b;
        b.setRect(4, 0, 10, 10);
        w.addBody(&a);
        w.addBody(&b);

        w.step(1.0 / 60.0);
        check(std::fabs(a.centerX() - b.centerX()) >= 19.0,
              "dynamic bodies separate even without callbacks");
    }

    // ---- 8. 空间索引 == 线性扫描 ----
    {
        JZSpriteLayer layer;
        for (int i = 0; i < 200; ++i) {
            JZRectSprite& s = layer.create<JZRectSprite>();
            s.x = i * 20.0;
            s.y = 0.0;
            s.width = 8;
            s.height = 8;
        }
        check(layer.indexDirty(), "structural change marks index dirty");

        layer.setIndexCellSize(64.0);
        layer.refreshIndex();
        check(!layer.indexDirty(), "refresh clears dirty flag");
        check(layer.indexCellCount() > 0, "index built cells");

        const JZRectF area(-5, -5, 40, 40);
        std::vector<const JZSprite*> indexed;
        layer.queryIndex(area, indexed);

        std::vector<const JZSprite*> linear;
        layer.forEachOverlap(area, [&](JZSprite& s) { linear.push_back(&s); });

        check(indexed.size() == linear.size(), "index and linear scan agree on count");
        check(indexed.size() == 2, "query returns the expected few candidates");

        // 索引外的大范围查询也要一致
        const JZRectF wide(-100, -100, 4000, 200);
        layer.queryIndex(wide, indexed);
        linear.clear();
        layer.forEachOverlap(wide, [&](JZSprite& s) { linear.push_back(&s); });
        check(indexed.size() == linear.size(), "index matches linear on wide query");
    }

    // ---- 9. 调试绘制不崩 (空世界 + 有体 + 有射线) ----
    {
        JZImage img = JZImage::create(64, 64);
        {
            JZPainter p(img);
            JZPhysicsWorld w;
            JZPhysicsBody circle;
            circle.setCircle(32, 32, 10);
            w.addBody(&circle);
            circle.lastMove.onGround = true;
            w.raycast(0, 0, 64, 64);
            w.debugDraw(&p);
        }
        check(true, "debugDraw survives a mixed world");
    }

    std::printf("physics_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
