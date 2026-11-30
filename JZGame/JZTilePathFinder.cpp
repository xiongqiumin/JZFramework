#include "JZTilePathFinder.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <queue>

namespace {
const double kEps = 1e-9;
}

bool JZTilePathFinder::walkable(int col, int row) const
{
    if (col < 0 || row < 0 || col >= m_map.columns() || row >= m_map.rows())
        return false;
    const int id = m_map.tileAt(col, row);
    if (m_opt.walkable)
        return m_opt.walkable(col, row, id);
    return id < 0 || !m_map.isSolidId(id);   // 空格可走; 非实心瓦片可走
}

void JZTilePathFinder::neighbors(int col, int row, std::vector<Cell>& out) const
{
    out.clear();
    if (m_map.isHex()) {
        for (int dir = 0; dir < 6; ++dir) {
            int nc = 0, nr = 0;
            m_map.hexNeighbor(col, row, dir, nc, nr);
            if (walkable(nc, nr))
                out.emplace_back(nc, nr);
        }
        return;
    }

    static const int kDirs[8][2] = {
        {1, 0}, {-1, 0}, {0, 1}, {0, -1},
        {1, 1}, {1, -1}, {-1, 1}, {-1, -1}
    };
    const int n = m_opt.rectDiagonal ? 8 : 4;
    for (int i = 0; i < n; ++i) {
        const int nc = col + kDirs[i][0];
        const int nr = row + kDirs[i][1];
        if (!walkable(nc, nr))
            continue;
        if (i >= 4 && !m_opt.cutCorners &&
            (!walkable(col + kDirs[i][0], row) || !walkable(col, row + kDirs[i][1])))
            continue;
        out.emplace_back(nc, nr);
    }
}

double JZTilePathFinder::heuristic(int col, int row, int gc, int gr) const
{
    if (m_map.isHex()) {
        int q1 = 0, r1 = 0, q2 = 0, r2 = 0;
        m_map.hexToAxial(col, row, q1, r1);
        m_map.hexToAxial(gc, gr, q2, r2);
        const int dq = q1 - q2;
        const int dr = r1 - r2;
        // axial hex 距离 = (|dq| + |dr| + |dq+dr|) / 2
        return (std::abs(dq) + std::abs(dr) + std::abs(dq + dr)) * 0.5;
    }

    const int dx = std::abs(col - gc);
    const int dy = std::abs(row - gr);
    if (!m_opt.rectDiagonal)
        return dx + dy;
    const double k = std::sqrt(2.0);
    return (double)std::max(dx, dy) + (k - 1.0) * std::min(dx, dy);
}

void JZTilePathFinder::ensureBuffers() const
{
    const size_t n = (size_t)m_map.columns() * m_map.rows();
    if (m_g.size() < n) {
        m_g.assign(n, 0.0);
        m_parent.assign(n, -1);
        m_gStamp.assign(n, 0);
        m_closedStamp.assign(n, 0);
        m_generation = 0;
    }
    if (m_generation == INT_MAX) {
        std::fill(m_gStamp.begin(), m_gStamp.end(), 0);
        std::fill(m_closedStamp.begin(), m_closedStamp.end(), 0);
        m_generation = 0;
    }
}

void JZTilePathFinder::prepare() const
{
    ensureBuffers();
}

bool JZTilePathFinder::find(int sc, int sr, int tc, int tr,
                            std::vector<Cell>& out) const
{
    if (!walkable(sc, sr) || !walkable(tc, tr))
        return false;
    ensureBuffers();

    struct Entry {
        double f;
        double h;
        double g;
        int k;
    };
    // f 小优先; f 相等时 h 小 (更靠近终点) 优先, 避免在等 f 带上横向铺开。
    struct Greater {
        bool operator()(const Entry& a, const Entry& b) const
        {
            if (a.f > b.f + kEps) return true;
            if (b.f > a.f + kEps) return false;
            if (a.h > b.h + kEps) return true;
            if (b.h > a.h + kEps) return false;
            return a.k > b.k;   // 完全相等时给个确定顺序
        }
    };

    std::priority_queue<Entry, std::vector<Entry>, Greater> open;
    std::vector<Cell> ns;   // 全函数只分配一次, 每次扩展复用

    const int cols = m_map.columns();
    const int start = key(sc, sr);
    const int goal = key(tc, tr);
    const int gen = ++m_generation;
    m_g[start] = 0.0;
    m_gStamp[start] = gen;

    const double h0 = heuristic(sc, sr, tc, tr);
    open.push({h0, h0, 0.0, start});

    int visits = 0;
    while (!open.empty()) {
        const Entry cur = open.top();
        open.pop();
        // f 是当前堆里的最小代价下界; 它都超了就不可能还有半径内的路径。
        if (m_opt.maxCost > 0 && cur.f > m_opt.maxCost + kEps)
            return false;
        if (m_closedStamp[cur.k] == gen)
            continue;
        if (m_gStamp[cur.k] != gen || cur.g > m_g[cur.k] + kEps)
            continue;   // 过期堆项
        if (m_opt.maxVisits > 0 && ++visits > m_opt.maxVisits)
            return false;
        m_closedStamp[cur.k] = gen;

        if (cur.k == goal) {
            std::vector<Cell> path;
            for (int k = goal;;) {
                path.emplace_back(k % cols, k / cols);
                if (k == start)
                    break;
                k = m_parent[k];
            }
            std::reverse(path.begin(), path.end());
            out = std::move(path);
            return true;
        }

        const int c = cur.k % cols;
        const int r = cur.k / cols;
        neighbors(c, r, ns);
        for (const Cell& n : ns) {
            const int nk = key(n.first, n.second);
            if (m_closedStamp[nk] == gen)
                continue;
            double cost = 1.0;
            if (!m_map.isHex() && m_opt.rectDiagonal &&
                n.first != c && n.second != r)
                cost = std::sqrt(2.0);
            const double ng = cur.g + cost;
            if (m_opt.maxCost > 0 && ng > m_opt.maxCost + kEps)
                continue;
            if (m_gStamp[nk] == gen && m_g[nk] <= ng + kEps)
                continue;
            m_g[nk] = ng;
            m_gStamp[nk] = gen;
            m_parent[nk] = cur.k;
            const double h = heuristic(n.first, n.second, tc, tr);
            open.push({ng + h, h, ng, nk});
        }
    }
    return false;
}
