// JZTileRegionGraph 自检: 自动分区、门户关键点、两级寻路。
#include "JZTileRegionGraph.h"
#include "JZTilePathFinder.h"
#include "JZImage.h"
#include "JZPixmap.h"

#include <algorithm>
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

JZTileMap makeMap(int cols, int rows, const std::vector<int>& tiles,
                  JZTileMap::Grid grid = JZTileMap::Grid::Rect)
{
    JZTileMap m;
    m.setTileset(JZTileset(JZPixmap::fromImage(JZImage::create(8, 8)), 8, 8));
    m.setGrid(grid);
    m.setTiles(cols, rows, tiles);
    return m;
}

bool contains(const std::vector<JZTileRegionGraph::Cell>& path, int c, int r)
{
    return std::find(path.begin(), path.end(),
                     JZTileRegionGraph::Cell(c, r)) != path.end();
}

JZTileRegionGraph::Options opts(int clusterSize)
{
    JZTileRegionGraph::Options o;
    o.clusterSize = clusterSize;
    return o;
}

void testBridge()
{
    // 两个房间只靠 (16,4) 一格窄桥相连; clusterSize=16 正好把桥放在簇边界。
    const int cols = 32, rows = 8;
    std::vector<int> tiles(cols * rows, -1);
    for (int r = 0; r < rows; ++r)
        if (r != 4)
            tiles[r * cols + 16] = 0;

    JZTileMap map = makeMap(cols, rows, tiles);
    JZTileRegionGraph graph(map, opts(16));
    check(graph.build(), "bridge graph builds");
    check(graph.regionCount() == 2, "bridge splits into two regions");
    check(graph.portalCount() == 1, "bridge has exactly one key portal");
    check(graph.portals()[0].colA == 15 && graph.portals()[0].rowA == 4 &&
          graph.portals()[0].colB == 16 && graph.portals()[0].rowB == 4,
          "portal endpoints sit at the bridge");

    std::vector<JZTileRegionGraph::Cell> path;
    check(graph.find(1, 4, 30, 4, path), "bridge path found");
    check(path.size() == 30, "bridge path length is optimal");
    check(contains(path, 16, 4), "bridge path goes through the key point");

    JZTilePathFinder flat(map);
    std::vector<JZTilePathFinder::Cell> direct;
    check(flat.find(1, 4, 30, 4, direct), "flat A* also finds the bridge path");
    check(direct.size() == path.size(), "hierarchical path matches flat length");

    path.clear();
    check(graph.find(1, 4, 10, 4, path) && path.size() == 10,
          "same-region path stays local");
}

void testClosedGate()
{
    const int cols = 32, rows = 8;
    std::vector<int> tiles(cols * rows, -1);
    for (int r = 0; r < rows; ++r)
        tiles[r * cols + 16] = 0;   // 完全封死

    JZTileMap map = makeMap(cols, rows, tiles);
    JZTileRegionGraph graph(map, opts(16));
    check(graph.build(), "closed gate graph builds");
    check(graph.regionCount() == 2, "closed gate still yields two regions");
    check(graph.portalCount() == 0, "closed gate has no portal");
    std::vector<JZTileRegionGraph::Cell> path;
    check(!graph.find(1, 4, 30, 4, path), "closed gate is unreachable");
}

void testRegionTag()
{
    // 连通但用语义标签切开 (高地/水域)。
    const int n = 16;
    JZTileMap map = makeMap(n, n, std::vector<int>(n * n, -1));
    JZTileRegionGraph::Options o = opts(n);
    o.regionTag = [](int c, int, int) { return c < 8 ? 0 : 1; };
    JZTileRegionGraph graph(map, o);
    check(graph.build(), "tagged graph builds");
    check(graph.regionCount() == 2, "regionTag splits one cluster into two regions");
    check(graph.portalCount() == n, "tagged boundary yields one portal per row");

    std::vector<JZTileRegionGraph::Cell> path;
    check(graph.find(1, 1, 14, 14, path), "tagged regions are connected by portals");
    const bool crossed = std::any_of(path.begin(), path.end(),
        [](const JZTileRegionGraph::Cell& c) { return c.first == 7 || c.first == 8; });
    check(crossed, "tagged path crosses a key point");
}

void testHex()
{
    const int cols = 32, rows = 8;
    JZTileMap map = makeMap(cols, rows, std::vector<int>(cols * rows, -1),
                            JZTileMap::Grid::HexPointy);
    JZTileRegionGraph::Options o = opts(16);
    o.regionTag = [](int c, int, int) { return c < 16 ? 0 : 1; };
    JZTileRegionGraph graph(map, o);
    check(graph.build(), "hex graph builds");
    check(graph.regionCount() == 2, "hex tagged regions are two");
    check(graph.portalCount() > 0, "hex regions have cross-boundary portals");

    std::vector<JZTileRegionGraph::Cell> path;
    check(graph.find(1, 4, 30, 4, path), "hex hierarchical path found");
    check(!path.empty() && path.front() == JZTileRegionGraph::Cell(1, 4) &&
          path.back() == JZTileRegionGraph::Cell(30, 4),
          "hex hierarchical path has correct endpoints");
}

} // namespace

int test_game_region_graph()
{
    testBridge();
    testClosedGate();
    testRegionTag();
    testHex();
    std::printf("region_graph_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
