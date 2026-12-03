// JZTileMap 六边形几何自检: 不依赖窗口/应用, 只验证坐标换算与碰撞判定的精确值。
#include "JZTileMap.h"
#include "JZImage.h"
#include "JZPixmap.h"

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

void eq(double a, double b, const char* what)
{
    check(std::fabs(a - b) < 1e-9, what);
}

void checkBody(const JZRectF& b, double x, double y, double w, double h,
               const char* what)
{
    eq(b.x(), x, what);
    eq(b.y(), y, what);
    eq(b.width(), w, what);
    eq(b.height(), h, what);
}

JZTileset makeTileset(int tw, int th)
{
    return JZTileset(JZPixmap::fromImage(JZImage::create(tw * 2, th)), tw, th);
}

JZTileMap makeMap(JZTileMap::Grid grid, JZTileMap::HexOffset offset =
                  JZTileMap::HexOffset::Odd)
{
    JZTileMap m;
    m.setTileset(makeTileset(40, 36));   // 尖顶/平顶都用 40x36 的外接矩形
    m.setGrid(grid, offset);
    m.setTiles(6, 5, std::vector<int>(6 * 5, 0));
    return m;
}

// 所有格子的中心都必须反查回自己。
void checkCenterRoundTrip(const JZTileMap& m, const char* what)
{
    for (int r = 0; r < m.rows(); ++r) {
        for (int c = 0; c < m.columns(); ++c) {
            double cx = 0, cy = 0;
            m.tileCenter(c, r, cx, cy);
            int col = -1, row = -1;
            check(m.cellAtWorld(cx, cy, col, row) && col == c && row == r, what);
        }
    }
}

// 六边形的 6 个邻居必须与自己各共享一条边 (= 两个顶点)。
void checkNeighborEdges(const JZTileMap& m, const char* what)
{
    if (!m.isHex())
        return;
    for (int r = 1; r < m.rows() - 1; ++r) {
        for (int c = 1; c < m.columns() - 1; ++c) {
            double va[6][2], vb[6][2];
            m.hexVertices(c, r, va);
            for (int dir = 0; dir < 6; ++dir) {
                int nc = -1, nr = -1;
                m.hexNeighbor(c, r, dir, nc, nr);
                m.hexVertices(nc, nr, vb);
                int shared = 0;
                for (int i = 0; i < 6; ++i)
                    for (int j = 0; j < 6; ++j)
                        if (std::fabs(va[i][0] - vb[j][0]) < 1e-9 &&
                            std::fabs(va[i][1] - vb[j][1]) < 1e-9)
                            ++shared;
                check(shared == 2, what);
            }
        }
    }
}

void testRect()
{
    JZTileMap m = makeMap(JZTileMap::Grid::Rect);
    check(m.grid() == JZTileMap::Grid::Rect, "default grid is Rect");
    checkBody(m.tileBody(2, 3), 80, 108, 40, 36, "rect tileBody");
    int col = -1, row = -1;
    check(m.cellAtWorld(95, 130, col, row) && col == 2 && row == 3,
          "rect cellAtWorld");
    check(m.columnAtWorld(95) == 2 && m.rowAtWorld(130) == 3,
          "rect single-axis lookup");
}

void testPointyOdd()
{
    JZTileMap m = makeMap(JZTileMap::Grid::HexPointy);
    checkBody(m.tileBody(0, 0), 0, 0, 40, 36, "pointy odd (0,0)");
    checkBody(m.tileBody(0, 1), 20, 27, 40, 36, "pointy odd (0,1) shifted right");
    checkBody(m.tileBody(1, 0), 40, 0, 40, 36, "pointy odd (1,0)");

    int col = -1, row = -1;
    check(m.cellAtWorld(20, 18, col, row) && col == 0 && row == 0,
          "pointy odd center (0,0)");
    check(m.cellAtWorld(40, 45, col, row) && col == 0 && row == 1,
          "pointy odd center (0,1)");
    check(!m.cellAtWorld(2, 2, col, row),
          "pointy odd AABB corner is outside hex");

    int hits = 0;
    m.forEachSolid(JZRectF(0, 0, 4, 4), [&](const JZRectF&, int) { ++hits; });
    check(hits == 0, "pointy odd corner has no solid hit");
    hits = 0;
    m.forEachSolid(JZRectF(15, 15, 10, 10), [&](const JZRectF& b, int id) {
        ++hits;
        check(id == 0 && b.x() == 0 && b.y() == 0, "pointy odd center hit payload");
    });
    check(hits == 1, "pointy odd center has exactly one solid hit");

    int q = 9, r = 9;
    m.hexToAxial(3, 4, q, r);
    check(q == 1 && r == 4, "pointy odd axial conversion");
    int c = -1, rr = -1;
    m.hexFromAxial(q, r, c, rr);
    check(c == 3 && rr == 4, "pointy odd axial round trip");
    m.hexNeighbor(3, 4, 0, c, rr);
    check(c == 4 && rr == 4, "pointy odd east neighbor");
    m.hexNeighbor(0, 1, 3, c, rr);
    check(c == -1 && rr == 1, "pointy odd west neighbor on shifted row");

    checkCenterRoundTrip(m, "pointy odd center round trip");
    checkNeighborEdges(m, "pointy odd neighbor shares an edge");
}

void testPointyEven()
{
    JZTileMap m = makeMap(JZTileMap::Grid::HexPointy,
                          JZTileMap::HexOffset::Even);
    checkBody(m.tileBody(0, 0), 20, 0, 40, 36, "pointy even (0,0) shifted right");
    checkBody(m.tileBody(0, 1), 0, 27, 40, 36, "pointy even (0,1)");
    int col = -1, row = -1;
    check(m.cellAtWorld(40, 18, col, row) && col == 0 && row == 0,
          "pointy even center (0,0)");
    checkCenterRoundTrip(m, "pointy even center round trip");
    checkNeighborEdges(m, "pointy even neighbor shares an edge");
}

void testFlatOdd()
{
    JZTileMap m = makeMap(JZTileMap::Grid::HexFlat);
    checkBody(m.tileBody(0, 0), 0, 0, 40, 36, "flat odd (0,0)");
    checkBody(m.tileBody(1, 0), 30, 18, 40, 36, "flat odd (1,0) shifted down");
    checkBody(m.tileBody(0, 1), 0, 36, 40, 36, "flat odd (0,1)");

    int col = -1, row = -1;
    check(m.cellAtWorld(20, 18, col, row) && col == 0 && row == 0,
          "flat odd center (0,0)");
    check(m.cellAtWorld(50, 36, col, row) && col == 1 && row == 0,
          "flat odd center (1,0)");
    check(!m.cellAtWorld(2, 2, col, row), "flat odd AABB corner is outside hex");

    int hits = 0;
    m.forEachSolid(JZRectF(0, 0, 4, 4), [&](const JZRectF&, int) { ++hits; });
    check(hits == 0, "flat odd corner has no solid hit");

    int q = 9, r = 9;
    m.hexToAxial(3, 4, q, r);
    check(q == 3 && r == 3, "flat odd axial conversion");
    int c = -1, rr = -1;
    m.hexFromAxial(q, r, c, rr);
    check(c == 3 && rr == 4, "flat odd axial round trip");

    checkCenterRoundTrip(m, "flat odd center round trip");
    checkNeighborEdges(m, "flat odd neighbor shares an edge");
}

void testFlatEven()
{
    JZTileMap m = makeMap(JZTileMap::Grid::HexFlat,
                          JZTileMap::HexOffset::Even);
    checkBody(m.tileBody(0, 0), 0, 18, 40, 36, "flat even (0,0) shifted down");
    checkBody(m.tileBody(1, 0), 30, 0, 40, 36, "flat even (1,0)");
    int col = -1, row = -1;
    check(m.cellAtWorld(20, 36, col, row) && col == 0 && row == 0,
          "flat even center (0,0)");
    checkCenterRoundTrip(m, "flat even center round trip");
    checkNeighborEdges(m, "flat even neighbor shares an edge");
}

} // namespace

int test_game_hex_map()
{
    testRect();
    testPointyOdd();
    testPointyEven();
    testFlatOdd();
    testFlatEven();
    std::printf("hex_map_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
