#ifndef JZ_GAME_HEX_REGION_GRAPH_H_
#define JZ_GAME_HEX_REGION_GRAPH_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZHexMap.h"
#include "JZHexPathFinder.h"

#include <functional>
#include <utility>
#include <vector>

// JZHexMap 的自动分区 + 两级寻路 (HPA* 风格)。坐标一律 axial(q,r)。
class JZGAME_API JZHexRegionGraph
{
public:
    using Cell = JZHexMap::Cell;

    struct Portal {
        int qA = 0, rA = 0;
        int qB = 0, rB = 0;
        int regionA = -1, regionB = -1;
    };

    struct Options {
        int clusterSize = 16;
        std::function<bool(int q, int r, int id)> walkable;
        std::function<int(int q, int r, int id)> regionTag;
    };

    explicit JZHexRegionGraph(const JZHexMap& map)
        : m_map(map) {}
    JZHexRegionGraph(const JZHexMap& map, Options opt)
        : m_map(map), m_opt(std::move(opt)) {}

    bool build();
    bool isBuilt() const { return m_built; }
    int clusterSize() const { return m_clusterSize; }
    int clusterCount() const { return m_clusterCols * m_clusterRows; }
    int regionCount() const { return (int)m_clusterOfRegion.size(); }
    int portalCount() const { return (int)m_portals.size(); }
    const std::vector<Portal>& portals() const { return m_portals; }

    int clusterAt(int q, int r) const;
    int regionAt(int q, int r) const;
    bool find(int sq, int sr, int tq, int tr, std::vector<Cell>& out) const;

private:
    struct Edge {
        int to = -1;
        int portal = -1;
    };

    bool walkableCell(int q, int r) const;
    void collectNeighbors(int q, int r, std::vector<Cell>& out) const;
    int key(int q, int r) const { return m_map.cellIndex(q, r); }
    bool localPath(int sq, int sr, int tq, int tr,
                   int region, std::vector<Cell>& out) const;
    static void appendPath(std::vector<Cell>& dst, const std::vector<Cell>& part);

    const JZHexMap& m_map;
    Options m_opt;
    int m_clusterSize = 16;
    int m_clusterCols = 0;
    int m_clusterRows = 0;
    bool m_built = false;

    std::vector<int> m_regionAt;
    std::vector<int> m_clusterOfRegion;
    std::vector<std::vector<int>> m_regionPortals;
    std::vector<Portal> m_portals;
    std::vector<std::vector<Edge>> m_adj;
};

#endif // JZ_GAME_HEX_REGION_GRAPH_H_
