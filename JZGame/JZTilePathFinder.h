#ifndef JZ_GAME_TILE_PATHFINDER_H_
#define JZ_GAME_TILE_PATHFINDER_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZTileMap.h"

#include <functional>
#include <utility>
#include <vector>

// 基于 JZTileMap 的逐格 A* 寻路 (Rect 4/8 向 / Iso 4 向)。
// 六边形请用 JZHexPathFinder。
//
// 当前是"一个格子一个格子"扩展: 每次查询按需取邻居、判可走, 不做预处理。
// 静态地图上若同一个 map 要跑很多次查询, 可在外层先 flood fill 出连通区域,
// 起点/终点不同区域时直接否决, 再把 A* 限在区域内 —— 这层优化尚未实现。
//
// 实现注: g/parent/closed 用按格子索引的扁平数组 + generation stamp,
// 同一个 finder 多次查询复用缓冲、不需要逐次清零 (见 cpp)。
// 因此缓冲是可变成员, 同一个 finder 的 find() 不可并发调用; 多线程各用一个实例。
class JZGAME_API JZTilePathFinder
{
public:
    using Cell = std::pair<int, int>;   // (col, row)

    struct Options {
        bool rectDiagonal = false;      // Rect: 8 方向 (默认 4 方向)
        bool cutCorners = false;        // Rect 斜向能否穿过两个实心正交邻居之间
        int maxVisits = 0;              // 0 = 不限制; >0 = 扩展节点上限 (防卡死)
        // g 上限 (搜索半径): 0 = 不限制。4 向每步 1, 8 向斜步 sqrt(2)。
        // 超过该代价的路径不再扩展; open 最小 f 超过它时立即失败。
        double maxCost = 0;
        // 自定义可走判定, 返回 true = 可走。为空时默认 "空格 或 非实心 id"。
        std::function<bool(int col, int row, int id)> walkable;
    };

    // 不能用 `Options opt = {}`: Options 带默认成员初始化器, clang/libc++ 在类内默认实参
    // 里求值 NSDMI 会报 "default member initializer needed within definition of enclosing
    // class", 所以拆成两个构造函数。
    explicit JZTilePathFinder(const JZTileMap& map)
        : m_map(map) {}
    JZTilePathFinder(const JZTileMap& map, Options opt)
        : m_map(map), m_opt(std::move(opt)) {}

    const Options& options() const { return m_opt; }
    // 复用实例时换查询参数 (walkable / 对角 / 半径), 工作缓冲保留不重建。
    void setOptions(Options opt) { m_opt = std::move(opt); }

    // 预分配工作缓冲 (g/parent/stamp)。地图尺寸定下来之后调一次即可,
    // 之后 find() 不再分配; 不调也能用 —— 首次查询时惰性分配。
    void prepare() const;

    bool walkable(int col, int row) const;

    // out = 起点到终点的格子序列 (含两端); 失败返回 false 且 out 不变。
    bool find(int startCol, int startRow, int goalCol, int goalRow,
              std::vector<Cell>& out) const;

private:
    void neighbors(int col, int row, std::vector<Cell>& out) const;
    double heuristic(int col, int row, int goalCol, int goalRow) const;
    int key(int col, int row) const { return row * m_map.columns() + col; }
    void ensureBuffers() const;

    const JZTileMap& m_map;
    Options m_opt;

    mutable std::vector<double> m_g;
    mutable std::vector<int> m_parent;
    mutable std::vector<int> m_gStamp;
    mutable std::vector<int> m_closedStamp;
    mutable int m_generation = 0;
};

#endif // JZ_GAME_TILE_PATHFINDER_H_
