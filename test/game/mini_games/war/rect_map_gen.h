#ifndef RECT_MAP_GEN_H_
#define RECT_MAP_GEN_H_

#include <cstdint>
#include <utility>
#include <vector>

// 方格冒险地图生成器 (纯数据, 不依赖 JZGame, 便于日后上收到 JZGame)。
// 语义层: 0 草地 / 1 道路 / 2 河流(不可走); 渲染层由 JZTileAutoTiler 选砖。
// 城堡位置固定, 河/桥/道路/金矿/开局守卫点随机, 并保证两城 8 邻连通。
namespace rectmap {

constexpr int Grass = 0;
constexpr int Road = 1;
constexpr int River = 2;

using Cell = std::pair<int, int>;

struct Result {
    int cols = 0;
    int rows = 0;
    uint32_t seed = 0;
    std::vector<int> tiles;          // 行优先, Grass / Road / River
    std::vector<Cell> mines;
    std::vector<Cell> blueGuards;
    std::vector<Cell> redGuards;
    std::vector<int> bridgeRows;
    int riverCenter = 0;
    int riverWidth = 0;
};

std::vector<Cell> castleCells(int cols, int rows, int team);
Result generate(int cols, int rows, uint32_t seed);
uint32_t randomSeed();

} // namespace rectmap

#endif // RECT_MAP_GEN_H_
