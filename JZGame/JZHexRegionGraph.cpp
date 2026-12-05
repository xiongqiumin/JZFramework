#include "JZHexRegionGraph.h"

#include <algorithm>
#include <queue>

namespace {
const double kInf = 1e100;
const double kEps = 1e-9;
}

bool JZHexRegionGraph::walkableCell(int q, int r) const
{
    if (!m_map.containsCell(q, r))
        return false;
    const int id = m_map.tileAt(q, r);
    if (m_opt.walkable)
        return m_opt.walkable(q, r, id);
    return id < 0 || !m_map.isSolidId(id);
}

void JZHexRegionGraph::collectNeighbors(int q, int r, std::vector<Cell>& out) const
{
    out.clear();
    for (int d = 0; d < 6; ++d) {
        int nq = 0, nr = 0;
        JZHexMap::neighbor(q, r, d, nq, nr);
        if (walkableCell(nq, nr))
            out.emplace_back(nq, nr);
    }
}

int JZHexRegionGraph::clusterAt(int q, int r) const
{
    if (!m_map.containsCell(q, r))
        return -1;
    const int cq = (q - m_map.qMin()) / m_clusterSize;
    const int cr = (r - m_map.rMin()) / m_clusterSize;
    return cr * m_clusterCols + cq;
}

int JZHexRegionGraph::regionAt(int q, int r) const
{
    if (!m_built || !m_map.containsCell(q, r))
        return -1;
    return m_regionAt[key(q, r)];
}

bool JZHexRegionGraph::build()
{
    if (m_map.cellCount() <= 0)
        return false;
    m_clusterSize = std::max(2, m_opt.clusterSize);
    m_clusterCols = (m_map.qCount() + m_clusterSize - 1) / m_clusterSize;
    m_clusterRows = (m_map.rCount() + m_clusterSize - 1) / m_clusterSize;

    m_regionAt.assign(m_map.cellCount(), -1);
    m_clusterOfRegion.clear();
    m_regionPortals.clear();
    m_portals.clear();
    m_adj.clear();

    std::vector<Cell> ns;
    for (int r = m_map.rMin(); r <= m_map.rMax(); ++r) {
        for (int q = m_map.qMin(); q <= m_map.qMax(); ++q) {
            const int k = key(q, r);
            if (m_regionAt[k] >= 0 || !walkableCell(q, r))
                continue;
            const int cluster = clusterAt(q, r);
            const int tag = m_opt.regionTag ? m_opt.regionTag(q, r, m_map.tileAt(q, r)) : 0;
            const int rid = (int)m_clusterOfRegion.size();
            m_clusterOfRegion.push_back(cluster);
            m_regionPortals.emplace_back();
            m_regionAt[k] = rid;

            std::vector<int> stack;
            stack.push_back(k);
            while (!stack.empty()) {
                const int cur = stack.back();
                stack.pop_back();
                const Cell c = m_map.cellFromIndex(cur);
                collectNeighbors(c.first, c.second, ns);
                for (const Cell& n : ns) {
                    const int nk = key(n.first, n.second);
                    if (m_regionAt[nk] >= 0 ||
                        clusterAt(n.first, n.second) != cluster ||
                        (m_opt.regionTag &&
                         m_opt.regionTag(n.first, n.second,
                                         m_map.tileAt(n.first, n.second)) != tag))
                        continue;
                    m_regionAt[nk] = rid;
                    stack.push_back(nk);
                }
            }
        }
    }

    for (int r = m_map.rMin(); r <= m_map.rMax(); ++r) {
        for (int q = m_map.qMin(); q <= m_map.qMax(); ++q) {
            const int k = key(q, r);
            if (m_regionAt[k] < 0)
                continue;
            collectNeighbors(q, r, ns);
            for (const Cell& n : ns) {
                const int nk = key(n.first, n.second);
                if (nk <= k)
                    continue;
                const int ra = m_regionAt[k], rb = m_regionAt[nk];
                if (ra < 0 || rb < 0 || ra == rb)
                    continue;
                Portal p;
                p.qA = q; p.rA = r;
                p.qB = n.first; p.rB = n.second;
                p.regionA = ra; p.regionB = rb;
                const int pi = (int)m_portals.size();
                m_portals.push_back(p);
                m_regionPortals[ra].push_back(pi);
                m_regionPortals[rb].push_back(pi);
            }
        }
    }

    m_adj.assign(m_clusterOfRegion.size(), {});
    for (const Portal& p : m_portals) {
        Edge ab; ab.to = p.regionB; ab.portal = (int)(&p - m_portals.data());
        Edge ba; ba.to = p.regionA; ba.portal = ab.portal;
        m_adj[p.regionA].push_back(ab);
        m_adj[p.regionB].push_back(ba);
    }
    m_built = true;
    return true;
}

bool JZHexRegionGraph::localPath(int sq, int sr, int tq, int tr,
                                 int region, std::vector<Cell>& out) const
{
    JZHexPathFinder::Options opt;
    opt.walkable = [this, region](int q, int r, int) {
        return m_regionAt[key(q, r)] == region;
    };
    JZHexPathFinder finder(m_map, opt);
    return finder.find(sq, sr, tq, tr, out);
}

void JZHexRegionGraph::appendPath(std::vector<Cell>& dst, const std::vector<Cell>& part)
{
    if (part.empty())
        return;
    const size_t from = dst.empty() ? 0 : 1;
    for (size_t i = from; i < part.size(); ++i)
        dst.push_back(part[i]);
}

bool JZHexRegionGraph::find(int sq, int sr, int tq, int tr,
                            std::vector<Cell>& out) const
{
    if (!m_built)
        return false;
    const int rs = regionAt(sq, sr), rg = regionAt(tq, tr);
    if (rs < 0 || rg < 0)
        return false;
    std::vector<Cell> result;
    if (rs == rg) {
        if (!localPath(sq, sr, tq, tr, rs, result))
            return false;
        out = std::move(result);
        return true;
    }

    struct Q { double d; int k; };
    struct Cmp { bool operator()(const Q& a, const Q& b) const { return a.d > b.d; } };
    const int n = (int)m_clusterOfRegion.size();
    std::vector<double> dist(n, kInf);
    std::vector<int> prev(n, -1), prevPortal(n, -1);
    std::vector<char> done(n, 0);
    std::priority_queue<Q, std::vector<Q>, Cmp> open;
    dist[rs] = 0;
    open.push({0, rs});
    while (!open.empty()) {
        const Q cur = open.top();
        open.pop();
        if (done[cur.k] || cur.d > dist[cur.k] + kEps)
            continue;
        if (cur.k == rg)
            break;
        done[cur.k] = 1;
        for (const Edge& e : m_adj[cur.k]) {
            if (done[e.to])
                continue;
            const double nd = dist[cur.k] + 1.0;
            if (nd < dist[e.to] - kEps) {
                dist[e.to] = nd;
                prev[e.to] = cur.k;
                prevPortal[e.to] = e.portal;
                open.push({nd, e.to});
            }
        }
    }
    if (dist[rg] >= kInf)
        return false;

    std::vector<int> chain;
    for (int cur = rg; cur != rs;) {
        const int pi = prevPortal[cur];
        if (pi < 0)
            return false;
        chain.push_back(pi);
        cur = prev[cur];
    }
    std::reverse(chain.begin(), chain.end());

    int curRegion = rs;
    Cell cur(sq, sr);
    for (int pi : chain) {
        const Portal& p = m_portals[pi];
        Cell exit, enter;
        if (p.regionA == curRegion) {
            exit = Cell(p.qA, p.rA); enter = Cell(p.qB, p.rB);
        } else if (p.regionB == curRegion) {
            exit = Cell(p.qB, p.rB); enter = Cell(p.qA, p.rA);
        } else {
            return false;
        }
        std::vector<Cell> seg;
        if (!localPath(cur.first, cur.second, exit.first, exit.second, curRegion, seg))
            return false;
        appendPath(result, seg);
        result.push_back(enter);
        curRegion = (p.regionA == curRegion) ? p.regionB : p.regionA;
        cur = enter;
    }
    std::vector<Cell> seg;
    if (!localPath(cur.first, cur.second, tq, tr, curRegion, seg))
        return false;
    appendPath(result, seg);
    out = std::move(result);
    return true;
}
