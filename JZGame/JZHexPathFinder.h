#ifndef JZ_GAME_HEX_PATHFINDER_H_
#define JZ_GAME_HEX_PATHFINDER_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZHexMap.h"

#include <functional>
#include <utility>
#include <vector>

// 基于 JZHexMap 的逐格 A*: 输入/输出都是 axial(q,r) 整数格。
// 六个方向等代价, 启发式是标准 axial 距离。
class JZGAME_API JZHexPathFinder
{
public:
    using Cell = JZHexMap::Cell;   // (q,r)

    struct Options {
        int maxVisits = 0;
        double maxCost = 0;
        std::function<bool(int q, int r, int id)> walkable;
    };

    explicit JZHexPathFinder(const JZHexMap& map)
        : m_map(map) {}
    JZHexPathFinder(const JZHexMap& map, Options opt)
        : m_map(map), m_opt(std::move(opt)) {}

    const Options& options() const { return m_opt; }
    void setOptions(Options opt) { m_opt = std::move(opt); }

    void prepare() const;
    bool walkable(int q, int r) const;
    bool find(int sq, int sr, int tq, int tr, std::vector<Cell>& out) const;

private:
    void neighbors(int q, int r, std::vector<Cell>& out) const;
    double heuristic(int q, int r, int tq, int tr) const;
    int key(int q, int r) const { return m_map.cellIndex(q, r); }
    void ensureBuffers() const;

    const JZHexMap& m_map;
    Options m_opt;

    mutable std::vector<double> m_g;
    mutable std::vector<int> m_parent;
    mutable std::vector<int> m_gStamp;
    mutable std::vector<int> m_closedStamp;
    mutable int m_generation = 0;
};

#endif // JZ_GAME_HEX_PATHFINDER_H_
