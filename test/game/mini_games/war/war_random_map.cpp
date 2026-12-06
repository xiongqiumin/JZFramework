#include "war_random_map.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <queue>
#include <random>

namespace {

// ---------------------------------------------------------------------------
// 随机图生成器: 纯数据, 不依赖 JZGame。只在本文件内使用, 产物统一转成 WarMapConfig。
// 城堡位置固定, 河/桥/道路/金矿/开局守卫点随机, 并保证两城 8 邻连通。
// ---------------------------------------------------------------------------
using Cell = WarCell;

struct Result {
    int cols = 0;
    int rows = 0;
    uint32_t seed = 0;
    std::vector<int> tiles;          // 行优先, Grass / Road / Sea
    std::vector<Cell> mines;
    std::vector<Cell> blueGuards;
    std::vector<Cell> redGuards;
    std::vector<int> bridgeRows;
    int riverCenter = 0;
    int riverWidth = 0;
};

inline int index(int c, int r, int cols) { return r * cols + c; }
inline bool inside(int c, int r, int cols, int rows)
{
    return c >= 0 && r >= 0 && c < cols && r < rows;
}

const int kNeighbors[8][2] = {
    {1, 0}, {1, -1}, {0, -1}, {-1, -1},
    {-1, 0}, {-1, 1}, {0, 1}, {1, 1}
};

void forEachNeighbor(int c, int r, int cols, int rows,
                     const std::function<void(int, int)>& fn)
{
    for (const auto& d : kNeighbors) {
        const int nc = c + d[0], nr = r + d[1];
        if (inside(nc, nr, cols, rows))
            fn(nc, nr);
    }
}

int chebyshev(int c1, int r1, int c2, int r2)
{
    return std::max(std::abs(c1 - c2), std::abs(r1 - r2));
}

std::vector<Cell> castleCells(int cols, int rows, int team)
{
    const int anchorC = (team == 0) ? 2 : cols - 4;
    const int anchorR = (team == 0) ? rows - 4 : 2;
    std::vector<Cell> out;
    for (int dr = 0; dr < 2; ++dr) {
        for (int dc = 0; dc < 2; ++dc) {
            const int c = anchorC + dc, r = anchorR + dr;
            if (inside(c, r, cols, rows))
                out.push_back(Cell(c, r));
        }
    }
    return out;
}

uint32_t randomSeed()
{
    std::random_device rd;
    const uint32_t a = rd();
    const uint32_t b = (uint32_t)std::time(nullptr);
    const uint32_t seed = a ^ (b * 2654435761u);
    return seed ? seed : 1u;
}

Result generate(int cols, int rows, uint32_t seed)
{
    Result res;
    res.cols = cols;
    res.rows = rows;
    res.seed = seed;

    std::mt19937 rng(seed);
    const auto ri = [&rng](int lo, int hi) {
        return std::uniform_int_distribution<int>(lo, hi)(rng);
    };

    std::vector<int> tiles((size_t)cols * rows, WarMapTile::Grass);
    const auto put = [&](int c, int r, int id) {
        if (inside(c, r, cols, rows))
            tiles[index(c, r, cols)] = id;
    };

    const auto castleCellsBlue = castleCells(cols, rows, 0);
    const auto castleCellsRed = castleCells(cols, rows, 1);
    const auto castleOccupies = [&](int c, int r) {
        for (const auto* list : {&castleCellsBlue, &castleCellsRed})
            for (const Cell& cell : *list)
                if (cell.first == c && cell.second == r)
                    return true;
        return false;
    };

    // 生成顺序: 1 大陆/海洋 -> 2 道路 -> 3 城堡/金矿 -> 4 连通校验
    //           -> 5 图像优化 (由 JZTileAutoTiler 在渲染层完成, 见 WarScene::buildMap)

    // 1) 大陆与海洋: 中部海域宽 6~10 列, 每行中心与宽度都波动, 形成不规则海岸线。
    const int riverCenter = ri(cols * 2 / 5, cols * 3 / 5);
    const int riverWidth = ri(6, 10);
    std::vector<int> centerByRow(rows, riverCenter);
    std::vector<int> widthByRow(rows, riverWidth);
    int wobble = 0;
    for (int r = 0; r < rows; ++r) {
        wobble = std::max(-3, std::min(3, wobble + ri(-1, 1)));
        centerByRow[r] = riverCenter + wobble;
        widthByRow[r] = std::max(4, std::min(12, riverWidth + ri(-2, 2)));
    }
    for (int r = 0; r < rows; ++r) {
        const int w = widthByRow[r];
        for (int d = -w / 2; d <= (w - 1) / 2; ++d) {
            const int c = centerByRow[r] + d;
            if (!castleOccupies(c, r))
                put(c, r, WarMapTile::Sea);
        }
    }

    // 2) 道路 (a): 2~3 条跨海堤道, 每条 3 格宽 (一格宽会把两队挤成一列,
    //    相向而行谁也过不去), 整行海面改成道路。
    const int kBridgeHalfRows = 1;      // 半宽 1 => 3 格宽
    std::vector<int> bridges;
    bridges.push_back(ri(4, rows / 2 - 2));
    bridges.push_back(ri(rows / 2 + 2, rows - 5));
    if (ri(0, 1)) {
        const int extra = ri(4, rows - 5);
        // VS2015 的 lambda 不能隐式捕获局部常量, 显式按值捕获
        const int minGap = kBridgeHalfRows * 2 + 4;
        if (std::all_of(bridges.begin(), bridges.end(), [extra, minGap](int b) {
                return std::abs(b - extra) >= minGap;
            }))
            bridges.push_back(extra);
    }
    std::sort(bridges.begin(), bridges.end());
    for (int br : bridges) {
        for (int dr = -kBridgeHalfRows; dr <= kBridgeHalfRows; ++dr) {
            const int r = br + dr;
            // 别压到城堡行 / 地图边
            if (r < 3 || r >= rows - 3)
                continue;
            for (int c = riverCenter - riverWidth - 4;
                 c <= riverCenter + riverWidth + 4; ++c) {
                if (castleOccupies(c, r))
                    continue;
                put(c, r, WarMapTile::Road);
            }
        }
    }

    // 2) 道路 (b): 城堡 -> 海岸 -> 堤道。城堡格子本身不铺路, 道路固定从城堡下方出来。
    const auto road = [&](int c, int r) {
        if (inside(c, r, cols, rows) && tiles[index(c, r, cols)] != WarMapTile::Sea &&
            !castleOccupies(c, r))
            put(c, r, WarMapTile::Road);
    };
    const int blueExitRow = rows - 2;   // 蓝城占 rows-4 / rows-3, 下沿是 rows-2
    const int redExitRow = 4;           // 红城占 2 / 3, 下沿是 4
    const int westCol = std::max(3, riverCenter - riverWidth - 3);
    const int eastCol = std::min(cols - 4, riverCenter + riverWidth + 3);
    for (int br : bridges) {
        for (int c = 3; c <= westCol; ++c)
            road(c, blueExitRow);
        for (int c = eastCol; c < cols - 3; ++c)
            road(c, redExitRow);
        for (int r = std::min(blueExitRow, br); r <= std::max(blueExitRow, br); ++r)
            road(westCol, r);
        for (int r = std::min(redExitRow, br); r <= std::max(redExitRow, br); ++r)
            road(eastCol, r);
        for (int c = westCol; c <= eastCol; ++c)
            put(c, br, WarMapTile::Road);
    }

    // 3) 城堡与金矿: 城堡 2x2 强制草地 (不占道路), 只从下沿接出道路。
    for (const auto* list : {&castleCellsBlue, &castleCellsRed}) {
        for (const Cell& cell : *list)
            put(cell.first, cell.second, WarMapTile::Grass);
    }
    road(2, blueExitRow);
    road(3, blueExitRow);
    road(cols - 4, redExitRow);
    road(cols - 3, redExitRow);

    // 3) 金矿: 中心对称 4 座, 落在草地且靠近道路。
    std::vector<Cell> candidates;
    for (int r = 1; r < rows - 1; ++r) {
        for (int c = 1; c < cols - 1; ++c) {
            if (tiles[index(c, r, cols)] != WarMapTile::Grass || castleOccupies(c, r))
                continue;
            bool nearRoad = false;
            forEachNeighbor(c, r, cols, rows, [&](int nc, int nr) {
                if (tiles[index(nc, nr, cols)] == WarMapTile::Road)
                    nearRoad = true;
            });
            if (nearRoad)
                candidates.push_back(Cell(c, r));
        }
    }
    std::shuffle(candidates.begin(), candidates.end(), rng);
    std::vector<Cell> mines;
    std::vector<char> used(candidates.size(), 0);
    for (size_t i = 0; i < candidates.size() && mines.size() < 4; ++i) {
        if (used[i])
            continue;
        const Cell c = candidates[i];
        const Cell mirror(cols - 1 - c.first, rows - 1 - c.second);
        size_t j = i;
        for (size_t k = 0; k < candidates.size(); ++k) {
            if (!used[k] && candidates[k] == mirror) {
                j = k;
                break;
            }
        }
        if (j == i)
            continue;
        used[i] = used[j] = 1;
        mines.push_back(c);
        mines.push_back(mirror);
    }

    const auto mineOccupies = [&](int c, int r) {
        for (const Cell& m : mines)
            if (m.first == c && m.second == r)
                return true;
        return false;
    };
    const auto walkable = [&](int c, int r) {
        return inside(c, r, cols, rows) && tiles[index(c, r, cols)] != WarMapTile::Sea &&
               !castleOccupies(c, r) && !mineOccupies(c, r);
    };

    // 5) 守卫: 桥两侧找最近可走格。
    std::vector<Cell> blueGuards, redGuards;
    const auto nearestFree = [&](int c, int r) -> Cell {
        for (int rad = 0; rad <= 4; ++rad) {
            for (int dr = -rad; dr <= rad; ++dr) {
                for (int dc = -rad; dc <= rad; ++dc) {
                    if (chebyshev(0, 0, dc, dr) != rad)
                        continue;
                    if (walkable(c + dc, r + dr))
                        return Cell(c + dc, r + dr);
                }
            }
        }
        return Cell(-1, -1);
    };
    for (int br : bridges) {
        const Cell b = nearestFree(westCol, br);
        const Cell r = nearestFree(eastCol, br);
        if (b.first >= 0 && r.first >= 0) {
            blueGuards.push_back(b);
            redGuards.push_back(r);
        }
        if (blueGuards.size() >= 2)
            break;
    }

    // 4) 连通校验与修复: 两座城堡必须 8 邻可达; 失败则补堤道/清出通路。
    const auto connected = [&]() {
        std::vector<char> seen((size_t)cols * rows, 0), target((size_t)cols * rows, 0);
        std::queue<Cell> q;
        for (const Cell& cell : castleCellsBlue) {
            forEachNeighbor(cell.first, cell.second, cols, rows, [&](int nc, int nr) {
                if (walkable(nc, nr) && !seen[index(nc, nr, cols)]) {
                    seen[index(nc, nr, cols)] = 1;
                    q.push(Cell(nc, nr));
                }
            });
        }
        for (const Cell& cell : castleCellsRed) {
            forEachNeighbor(cell.first, cell.second, cols, rows, [&](int nc, int nr) {
                if (walkable(nc, nr))
                    target[index(nc, nr, cols)] = 1;
            });
        }
        while (!q.empty()) {
            const Cell cur = q.front();
            q.pop();
            if (target[index(cur.first, cur.second, cols)])
                return true;
            forEachNeighbor(cur.first, cur.second, cols, rows, [&](int nc, int nr) {
                if (walkable(nc, nr) && !seen[index(nc, nr, cols)]) {
                    seen[index(nc, nr, cols)] = 1;
                    q.push(Cell(nc, nr));
                }
            });
        }
        return false;
    };
    if (!connected()) {
        for (int br : bridges) {
            for (int c = 0; c < cols; ++c)
                if (!mineOccupies(c, br))
                    put(c, br, WarMapTile::Road);
        }
    }
    if (!connected()) {
        for (int r = 0; r < rows; ++r) {
            for (int c = riverCenter - riverWidth - 1;
                 c <= riverCenter + riverWidth + 1; ++c)
                if (!mineOccupies(c, r))
                    put(c, r, WarMapTile::Grass);
        }
    }

    res.tiles = std::move(tiles);
    res.mines = std::move(mines);
    res.blueGuards = std::move(blueGuards);
    res.redGuards = std::move(redGuards);
    res.bridgeRows = std::move(bridges);
    res.riverCenter = riverCenter;
    res.riverWidth = riverWidth;
    return res;
}

const int kDefaultCols = 40;
const int kDefaultRows = 26;

WarMapUnitConfig guardUnit(int id, WarTeam team, WarUnitKind kind, const Cell& cell)
{
    WarMapUnitConfig u;
    u.id = id;
    u.team = team;
    u.kind = kind;
    // at 与固定图 JSON 同口径: 格中心坐标 (整格索引 + 0.5)。
    u.at = WarWorldPoint((double)cell.first + 0.5, (double)cell.second + 0.5);
    // spawnUnitAt 默认就是 Guard, 这里留 None 不再重复下发命令。
    u.command.type = WarMapUnitCommand::Type::None;
    return u;
}

} // namespace

WarMapConfig generateRandomWarMap(uint32_t seed)
{
    const uint32_t resolved = seed ? seed : randomSeed();
    const Result gen = generate(kDefaultCols, kDefaultRows, resolved);

    WarMapConfig cfg;
    cfg.name = "random";
    cfg.cols = gen.cols;
    cfg.rows = gen.rows;
    cfg.seed = gen.seed;
    cfg.tiles = gen.tiles;
    cfg.mines.assign(gen.mines.begin(), gen.mines.end());
    // 诊断字段: 日志/调试面板用, 不参与玩法。
    cfg.bridgeRows = gen.bridgeRows;
    cfg.riverCenter = gen.riverCenter;
    cfg.riverWidth = gen.riverWidth;

    // 城堡沿用 2x2 默认位置; 按 team 固定下标 blue=0 / red=1。
    cfg.players = 2;
    int nextId = 1;
    for (int team = 0; team < 2; ++team) {
        WarMapCastleConfig castle;
        castle.id = nextId++;
        castle.team = (team == 0) ? WarTeam::Blue : WarTeam::Red;
        const std::vector<Cell> cells = castleCells(gen.cols, gen.rows, team);
        castle.at = WarWorldPoint((double)cells.front().first + 0.5,
                                  (double)cells.front().second + 0.5);
        cfg.castles.push_back(castle);
    }

    // 桥头守卫: 蓝方剑士 / 红方弓手, 与旧 spawnInitialGuards() 一致。
    for (const Cell& c : gen.blueGuards)
        cfg.units.push_back(guardUnit(nextId++, WarTeam::Blue, WarUnitKind::Sword, c));
    for (const Cell& c : gen.redGuards)
        cfg.units.push_back(guardUnit(nextId++, WarTeam::Red, WarUnitKind::Archer, c));

    // 胜负统一走配置: 拆掉红城(下标 1), 等价于旧随机图的 destroy_enemy_castle。
    cfg.victory.type = WarMapVictoryConfig::Type::DestroyBuilding;
    cfg.victory.team = WarTeam::Blue;
    cfg.victory.building = 1;
    return cfg;
}
