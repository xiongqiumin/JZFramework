#include "JZHexPathFinder.h"

#include <algorithm>
#include <climits>
#include <queue>

namespace {
const double kEps = 1e-9;
}

bool JZHexPathFinder::walkable(int q, int r) const
{
    if (!m_map.containsCell(q, r))
        return false;
    const int id = m_map.tileAt(q, r);
    if (m_opt.walkable)
        return m_opt.walkable(q, r, id);
    return id < 0 || !m_map.isSolidId(id);
}

void JZHexPathFinder::neighbors(int q, int r, std::vector<Cell>& out) const
{
    out.clear();
    for (int dir = 0; dir < 6; ++dir) {
        int nq = 0, nr = 0;
        JZHexMap::neighbor(q, r, dir, nq, nr);
        if (walkable(nq, nr))
            out.emplace_back(nq, nr);
    }
}

double JZHexPathFinder::heuristic(int q, int r, int tq, int tr) const
{
    return JZHexMap::distance(q, r, tq, tr);
}

void JZHexPathFinder::ensureBuffers() const
{
    const size_t n = (size_t)m_map.cellCount();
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

void JZHexPathFinder::prepare() const
{
    ensureBuffers();
}

bool JZHexPathFinder::find(int sq, int sr, int tq, int tr,
                           std::vector<Cell>& out) const
{
    if (!walkable(sq, sr) || !walkable(tq, tr))
        return false;
    ensureBuffers();

    struct Entry {
        double f, h, g;
        int k;
    };
    struct Greater {
        bool operator()(const Entry& a, const Entry& b) const
        {
            if (a.f > b.f + kEps) return true;
            if (b.f > a.f + kEps) return false;
            if (a.h > b.h + kEps) return true;
            if (b.h > a.h + kEps) return false;
            return a.k > b.k;
        }
    };

    std::priority_queue<Entry, std::vector<Entry>, Greater> open;
    std::vector<Cell> ns;

    const int start = key(sq, sr);
    const int goal = key(tq, tr);
    const int gen = ++m_generation;
    m_g[start] = 0.0;
    m_gStamp[start] = gen;

    const double h0 = heuristic(sq, sr, tq, tr);
    open.push({h0, h0, 0.0, start});

    int visits = 0;
    while (!open.empty()) {
        const Entry cur = open.top();
        open.pop();
        if (m_opt.maxCost > 0 && cur.f > m_opt.maxCost + kEps)
            return false;
        if (m_closedStamp[cur.k] == gen)
            continue;
        if (m_gStamp[cur.k] != gen || cur.g > m_g[cur.k] + kEps)
            continue;
        if (m_opt.maxVisits > 0 && ++visits > m_opt.maxVisits)
            return false;
        m_closedStamp[cur.k] = gen;

        if (cur.k == goal) {
            std::vector<Cell> path;
            for (int k = goal;;) {
                path.push_back(m_map.cellFromIndex(k));
                if (k == start)
                    break;
                k = m_parent[k];
            }
            std::reverse(path.begin(), path.end());
            out = std::move(path);
            return true;
        }

        const Cell c = m_map.cellFromIndex(cur.k);
        neighbors(c.first, c.second, ns);
        for (const Cell& n : ns) {
            const int nk = key(n.first, n.second);
            if (m_closedStamp[nk] == gen)
                continue;
            const double ng = cur.g + 1.0;
            if (m_opt.maxCost > 0 && ng > m_opt.maxCost + kEps)
                continue;
            if (m_gStamp[nk] == gen && m_g[nk] <= ng + kEps)
                continue;
            m_g[nk] = ng;
            m_gStamp[nk] = gen;
            m_parent[nk] = cur.k;
            const double h = heuristic(n.first, n.second, tq, tr);
            open.push({ng + h, h, ng, nk});
        }
    }
    return false;
}
