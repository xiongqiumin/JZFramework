#ifndef JZ_GAME_TILE_REGION_GRAPH_H_
#define JZ_GAME_TILE_REGION_GRAPH_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZTileMap.h"
#include "JZTilePathFinder.h"

#include <functional>
#include <utility>
#include <vector>

// 大地图自动分区 + 两级寻路 (HPA* 风格) —— Rect/Iso。
// 六边形请用 JZHexRegionGraph。
//
// 建图: 按 clusterSize 切簇; 簇内对可走格 flood fill 形成区域; 区域之间相邻的
// 格子对就是"关键点/门户"(过桥、窄口天然只产生一个门户)。regionTag 可额外
// 按语义切开连通区域 (高地/水域等)。
//
// 查询: 先在区域图上跑 Dijkstra 得到门户序列, 再对每个区域内段跑
// JZTilePathFinder 局部 A*, 拼成完整路径 —— 即"先到关键点, 再在区域内搜索"。
class JZGAME_API JZTileRegionGraph
{
public:
    using Cell = JZTilePathFinder::Cell;

    struct Portal {
        int colA = 0, rowA = 0;      // 区域 A 侧的格子
        int colB = 0, rowB = 0;      // 区域 B 侧的格子
        int regionA = -1, regionB = -1;
    };

    struct Options {
        int clusterSize = 16;        // 簇边长 (格)
        bool rectDiagonal = false;   // 需与局部寻路一致
        bool cutCorners = false;
        // 可走判定; 为空时默认 "空格 或 非实心 id"
        std::function<bool(int col, int row, int id)> walkable;
        // 语义分区标签: 标签不同的相邻格强制分到不同区域 (高地/水域等)
        std::function<int(int col, int row, int id)> regionTag;
    };

    // 同 JZTilePathFinder: 带 NSDMI 的 Options 不能当类内默认实参, 拆两个构造函数。
    explicit JZTileRegionGraph(const JZTileMap& map)
        : m_map(map) {}
    JZTileRegionGraph(const JZTileMap& map, Options opt)
        : m_map(map), m_opt(std::move(opt)) {}

    bool build();
    bool isBuilt() const { return m_built; }
    int clusterSize() const { return m_clusterSize; }
    int clusterCount() const { return m_clusterCols * m_clusterRows; }
    int regionCount() const { return (int)m_clusterOfRegion.size(); }
    int portalCount() const { return (int)m_portals.size(); }

    int clusterAt(int col, int row) const;   // -1 = 越界
    int regionAt(int col, int row) const;    // -1 = 不可走/未建图
    const std::vector<Portal>& portals() const { return m_portals; }

    // 两级寻路; 失败返回 false 且 out 不变。
    bool find(int startCol, int startRow, int goalCol, int goalRow,
              std::vector<Cell>& out) const;

private:
    struct Edge {
        int to = -1;
        int portal = -1;
        double cost = 1;
    };

    bool walkableCell(int col, int row) const;
    void collectNeighbors(int col, int row, std::vector<Cell>& out) const;
    int key(int col, int row) const { return row * m_map.columns() + col; }
    bool localPath(int sc, int sr, int tc, int tr,
                   int region, std::vector<Cell>& out) const;
    static void appendPath(std::vector<Cell>& dst, const std::vector<Cell>& part);

    const JZTileMap& m_map;
    Options m_opt;
    int m_clusterSize = 16;
    int m_clusterCols = 0;
    int m_clusterRows = 0;
    bool m_built = false;

    std::vector<int> m_regionAt;                     // 每格所属区域, -1=不可走
    std::vector<int> m_clusterOfRegion;              // 区域所属簇
    std::vector<std::vector<int>> m_regionPortals;   // 区域关联的门户索引
    std::vector<Portal> m_portals;
    std::vector<std::vector<Edge>> m_adj;            // 区域图邻接
};

#endif // JZ_GAME_TILE_REGION_GRAPH_H_
