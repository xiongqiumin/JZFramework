// JZHexMap 自检: axial(q,r) 主坐标 + Pointy/Flat 几何。
#include "JZHexMap.h"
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

JZHexMap makeMap(JZHexMap::Orientation o)
{
    JZHexMap m;
    m.setTileset(JZTileset(JZPixmap::fromImage(JZImage::create(80, 36)), 40, 36));
    m.setOrientation(o);
    m.setTiles(0, 0, 5, 4, std::vector<int>(6 * 5, 0));
    return m;
}

void checkCenterRoundTrip(const JZHexMap& m, const char* what)
{
    for (int r = m.rMin(); r <= m.rMax(); ++r) {
        for (int q = m.qMin(); q <= m.qMax(); ++q) {
            const JZPointF c = m.tileCenter(q, r);
            const auto hit = m.cellAtWorld(c.x(), c.y());
            check(hit.isOk() && hit.value() == JZPointF((double)q, (double)r), what);
        }
    }
}

void checkNeighborEdges(const JZHexMap& m, const char* what)
{
    for (int r = m.rMin() + 1; r < m.rMax(); ++r) {
        for (int q = m.qMin() + 1; q < m.qMax(); ++q) {
            double va[6][2], vb[6][2];
            m.hexVertices(q, r, va);
            for (int dir = 0; dir < 6; ++dir) {
                int nq = 0, nr = 0;
                JZHexMap::neighbor(q, r, dir, nq, nr);
                m.hexVertices(nq, nr, vb);
                int shared = 0;
                for (int i = 0; i < 6; ++i) {
                    for (int j = 0; j < 6; ++j) {
                        if (std::fabs(va[i][0] - vb[j][0]) < 1e-9 &&
                            std::fabs(va[i][1] - vb[j][1]) < 1e-9)
                            ++shared;
                    }
                }
                check(shared == 2, what);
            }
        }
    }
}

void testPointy()
{
    JZHexMap m = makeMap(JZHexMap::Orientation::Pointy);
    checkBody(m.tileBody(0, 0), 0, 0, 40, 36, "pointy (0,0)");
    checkBody(m.tileBody(0, 1), 20, 27, 40, 36, "pointy (0,1) shifted by axial math");
    checkBody(m.tileBody(1, 0), 40, 0, 40, 36, "pointy (1,0)");

    auto hit = m.cellAtWorld(20, 18);
    check(hit.isOk() && hit.value() == JZPointF(0, 0), "pointy center (0,0)");
    hit = m.cellAtWorld(40, 45);
    check(hit.isOk() && hit.value() == JZPointF(0, 1), "pointy center (0,1)");
    check(m.cellAtWorld(2, 2).isError(), "pointy AABB corner is outside hex");

    const auto axial = m.axialAtWorld(40, 45);
    check(axial.isOk() && axial.value() == JZPointF(0, 1), "pointy axialAtWorld center");
    const JZPointF back = m.worldFromAxial(JZPointF(0, 1));
    eq(back.x(), 40, "pointy worldFromAxial x");
    eq(back.y(), 45, "pointy worldFromAxial y");

    int hits = 0;
    m.forEachSolid(JZRectF(0, 0, 4, 4), [&](const JZRectF&, int) { ++hits; });
    check(hits == 0, "pointy corner has no solid hit");
    hits = 0;
    m.forEachSolid(JZRectF(15, 15, 10, 10), [&](const JZRectF& b, int id) {
        ++hits;
        check(id == 0 && b.x() == 0 && b.y() == 0, "pointy center hit payload");
    });
    check(hits == 1, "pointy center has exactly one solid hit");

    checkCenterRoundTrip(m, "pointy center round trip");
    checkNeighborEdges(m, "pointy neighbor shares an edge");
}

void testFlat()
{
    JZHexMap m = makeMap(JZHexMap::Orientation::Flat);
    checkBody(m.tileBody(0, 0), 0, 0, 40, 36, "flat (0,0)");
    checkBody(m.tileBody(1, 0), 30, 18, 40, 36, "flat (1,0) shifted by axial math");
    checkBody(m.tileBody(0, 1), 0, 36, 40, 36, "flat (0,1)");

    auto hit = m.cellAtWorld(20, 18);
    check(hit.isOk() && hit.value() == JZPointF(0, 0), "flat center (0,0)");
    hit = m.cellAtWorld(50, 36);
    check(hit.isOk() && hit.value() == JZPointF(1, 0), "flat center (1,0)");
    check(m.cellAtWorld(2, 2).isError(), "flat AABB corner is outside hex");

    const auto axial = m.axialAtWorld(50, 36);
    check(axial.isOk() && axial.value() == JZPointF(1, 0), "flat axialAtWorld center");
    const JZPointF back = m.worldFromAxial(JZPointF(1, 0));
    eq(back.x(), 50, "flat worldFromAxial x");
    eq(back.y(), 36, "flat worldFromAxial y");

    checkCenterRoundTrip(m, "flat center round trip");
    checkNeighborEdges(m, "flat neighbor shares an edge");
}

void testAxialMath()
{
    check(JZHexMap::distance(0, 0, 3, 0) == 3, "axial distance along q");
    check(JZHexMap::distance(0, 0, 0, 3) == 3, "axial distance along r");
    check(JZHexMap::distance(0, 0, 2, -1) == 2, "axial distance mixed");
    const JZPointF rounded = JZHexMap::cubeRound(1.1, -0.9);
    check(rounded == JZPointF(1, -1), "cubeRound keeps sum zero");
}

} // namespace

int test_game_hex_map()
{
    testPointy();
    testFlat();
    testAxialMath();
    std::printf("hex_map_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
