// JZTilePathFinder / JZHexPathFinder 自检: 矩形 4/8 向与六边形 6 向。
#include "JZTilePathFinder.h"
#include "JZHexPathFinder.h"
#include "JZImage.h"
#include "JZPixmap.h"

#include <cmath>
#include <cstdio>
#include <vector>

namespace {

using Cell = JZTilePathFinder::Cell;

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

JZTileMap makeMap(int cols, int rows, const std::vector<int>& tiles)
{
    JZTileMap m;
    m.setTileset(JZTileset(JZPixmap::fromImage(JZImage::create(8, 8)), 8, 8));
    m.setTiles(cols, rows, tiles);
    return m;
}

JZHexMap makeHexMap(JZHexMap::Orientation o, const std::vector<int>& tiles)
{
    JZHexMap m;
    m.setTileset(JZTileset(JZPixmap::fromImage(JZImage::create(8, 8)), 8, 8));
    m.setOrientation(o);
    m.setTiles(0, 0, 5, 4, tiles);
    return m;
}

void expectPath(const JZTileMap& m, const std::vector<Cell>& path,
                int sc, int sr, int tc, int tr, const char* what)
{
    check(!path.empty() && path.front() == Cell(sc, sr) &&
          path.back() == Cell(tc, tr), what);
    JZTilePathFinder finder(m);
    for (size_t i = 0; i < path.size(); ++i) {
        check(finder.walkable(path[i].first, path[i].second), what);
        if (i == 0)
            continue;
        check(std::abs(path[i].first - path[i - 1].first) <= 1 &&
              std::abs(path[i].second - path[i - 1].second) <= 1 &&
              path[i] != path[i - 1], what);
    }
}

void testRectFour()
{
    std::vector<int> tiles(5 * 5, -1);
    for (int r = 0; r < 4; ++r)
        tiles[r * 5 + 2] = 0;   // 竖墙, 只在最下面一行留缺口
    JZTileMap m = makeMap(5, 5, tiles);
    JZTilePathFinder finder(m);

    std::vector<Cell> path;
    check(finder.find(0, 2, 4, 2, path), "rect4 corridor reachable");
    check(path.size() == 9, "rect4 corridor needs 8 steps");
    expectPath(m, path, 0, 2, 4, 2, "rect4 corridor path validity");

    for (int r = 0; r < 5; ++r)
        tiles[r * 5 + 2] = 0;   // 封死缺口
    JZTileMap blocked = makeMap(5, 5, tiles);
    JZTilePathFinder blockedFinder(blocked);
    check(!blockedFinder.find(0, 2, 4, 2, path), "rect4 fully blocked is unreachable");
}

void testRectEight()
{
    JZTileMap m = makeMap(3, 3, std::vector<int>(9, -1));
    JZTilePathFinder::Options opt;
    opt.rectDiagonal = true;
    JZTilePathFinder finder(m, opt);
    std::vector<Cell> path;
    check(finder.find(0, 0, 2, 2, path), "rect8 diagonal reachable");
    check(path.size() == 3, "rect8 diagonal needs 2 steps");
    expectPath(m, path, 0, 0, 2, 2, "rect8 diagonal path validity");

    std::vector<int> corner(9, -1);
    corner[0 * 3 + 1] = 0;
    corner[1 * 3 + 0] = 0;
    JZTileMap cutMap = makeMap(3, 3, corner);
    JZTilePathFinder cutOff(cutMap, opt);
    check(!cutOff.find(0, 0, 1, 1, path), "rect8 cannot cut a blocked corner");

    JZTilePathFinder::Options cutOpt = opt;
    cutOpt.cutCorners = true;
    JZTilePathFinder cutOn(cutMap, cutOpt);
    check(cutOn.find(0, 0, 1, 1, path) && path.size() == 2,
          "rect8 cutCorners allows the diagonal");
}

void testHexGrid(JZHexMap::Orientation o, const char* what)
{
    JZHexMap m = makeHexMap(o, std::vector<int>(6 * 5, -1));
    JZHexPathFinder finder(m);
    std::vector<Cell> path;
    check(finder.find(0, 2, 5, 2, path), what);
    check(path.size() == 6, what);
    check(!path.empty() && path.front() == Cell(0, 2) && path.back() == Cell(5, 2), what);
    for (size_t i = 1; i < path.size(); ++i) {
        bool adjacent = false;
        for (int d = 0; d < 6; ++d) {
            int nq = 0, nr = 0;
            JZHexMap::neighbor(path[i - 1].first, path[i - 1].second, d, nq, nr);
            if (nq == path[i].first && nr == path[i].second)
                adjacent = true;
        }
        check(adjacent, what);
    }

    std::vector<int> isolated(6 * 5, 0);   // 全实心, 只留起点/终点空格
    isolated[2 * 6 + 0] = -1;
    isolated[2 * 6 + 5] = -1;
    JZHexMap isoMap = makeHexMap(o, isolated);
    JZHexPathFinder isoFinder(isoMap);
    check(!isoFinder.find(0, 2, 5, 2, path), what);
}

void testEdges()
{
    JZTileMap m = makeMap(3, 3, std::vector<int>(9, -1));
    JZTilePathFinder finder(m);
    std::vector<Cell> path;
    check(finder.find(1, 1, 1, 1, path) && path.size() == 1,
          "start equals goal gives a one-cell path");

    std::vector<int> solid(9, 0);
    solid[2 * 3 + 2] = -1;
    JZTileMap goalSolid = makeMap(3, 3, solid);
    JZTilePathFinder solidFinder(goalSolid);
    check(!solidFinder.find(0, 0, 1, 1, path), "solid goal is unreachable");

    JZTilePathFinder::Options custom;
    custom.walkable = [](int, int, int id) { return id == 0; };
    JZTilePathFinder customFinder(goalSolid, custom);
    check(customFinder.find(0, 0, 1, 1, path) && path.size() == 3,
          "custom walkable predicate is honored");

    JZTilePathFinder::Options bounded;
    bounded.maxVisits = 3;
    JZTileMap big = makeMap(20, 20, std::vector<int>(400, -1));
    JZTilePathFinder boundedFinder(big, bounded);
    check(!boundedFinder.find(0, 0, 19, 19, path), "maxVisits bounds the search");
}

void testMaxCost()
{
    JZTileMap big = makeMap(20, 20, std::vector<int>(400, -1));
    JZTilePathFinder::Options opt;
    opt.maxCost = 5;
    JZTilePathFinder finder(big, opt);
    std::vector<Cell> path;
    check(finder.find(0, 0, 5, 0, path) && path.size() == 6,
          "maxCost admits a path at exactly the radius");
    check(!finder.find(0, 0, 6, 0, path), "maxCost rejects a longer path");
    check(!finder.find(0, 0, 19, 19, path), "maxCost aborts a far search");

    JZTileMap small = makeMap(3, 3, std::vector<int>(9, -1));
    JZTilePathFinder::Options diagOpt;
    diagOpt.rectDiagonal = true;
    diagOpt.maxCost = 2.0;
    JZTilePathFinder diagFinder(small, diagOpt);
    check(!diagFinder.find(0, 0, 2, 2, path),
          "maxCost counts diagonal steps as sqrt(2)");
    JZTilePathFinder::Options diagOpt2 = diagOpt;
    diagOpt2.maxCost = 3.0;
    JZTilePathFinder diagFinder2(small, diagOpt2);
    check(diagFinder2.find(0, 0, 2, 2, path) && path.size() == 3,
          "maxCost admits 2*sqrt(2)");
}

} // namespace

int test_game_tile_path()
{
    testRectFour();
    testRectEight();
    testHexGrid(JZHexMap::Orientation::Pointy, "hex pointy path");
    testHexGrid(JZHexMap::Orientation::Flat, "hex flat path");
    testEdges();
    testMaxCost();
    std::printf("tile_path_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
