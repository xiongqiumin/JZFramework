#include "JZTileRegionGraph.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <queue>
#include <utility>

namespace {
const double kInf = 1e100;
const double kEps = 1e-9;
}

bool JZTileRegionGraph::walkableCell(int col, int row) const
{
    if (col < 0 || row < 0 || col >= m_map.columns() || row >= m_map.rows())
        return false;
    const int id = m_map.tileAt(col, row);
    if (m_opt.walkable)
        return m_opt.walkable(col, row, id);
    return id < 0 || !m_map.isSolidId(id);
}

void JZTileRegionGraph::collectNeighbors(int col, int row,
                                         std::vector<Cell>& out) const
{
    out.clear();
    if (m_map.isHex()) {
        for (int dir = 0; dir < 6; ++dir) {
            int nc = 0, nr = 0;
            m_map.hexNeighbor(col, row, dir, nc, nr);
            if (walkableCell(nc, nr))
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
        if (!walkableCell(nc, nr))
            continue;
        if (i >= 4 && !m_opt.cutCorners &&
            (!walkableCell(col + kDirs[i][0], row) ||
             !walkableCell(col, row + kDirs[i][1])))
            continue;
        out.emplace_back(nc, nr);
    }
}

int JZTileRegionGraph::clusterAt(int col, int row) const
{
    if (col < 0 || row < 0 || col >= m_map.columns() || row >= m_map.rows())
        return -1;
    return (row / m_clusterSize) * m_clusterCols + col / m_clusterSize;
}

int JZTileRegionGraph::regionAt(int col, int row) const
{
    if (!m_built || col < 0 || row < 0 ||
        col >= m_map.columns() || row >= m_map.rows())
        return -1;
    return m_regionAt[key(col, row)];
}

bool JZTileRegionGraph::build()
{
    const int cols = m_map.columns();
    const int rows = m_map.rows();
    if (cols <= 0 || rows <= 0)
        return false;

    m_clusterSize = std::max(2, m_opt.clusterSize);
    m_clusterCols = (cols + m_clusterSize - 1) / m_clusterSize;
    m_clusterRows = (rows + m_clusterSize - 1) / m_clusterSize;

    m_regionAt.assign((size_t)cols * rows, -1);
    m_clusterOfRegion.clear();
    m_regionPortals.clear();
    m_portals.clear();
    m_adj.clear();

    std::vector<Cell> ns;
    // 1) 簇内 flood fill => 区域
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            const int k = key(c, r);
            if (m_regionAt[k] >= 0 || !walkableCell(c, r))
                continue;
            const int cluster = clusterAt(c, r);
            const int tag = m_opt.regionTag
                ? m_opt.regionTag(c, r, m_map.tileAt(c, r)) : 0;

            const int rid = (int)m_clusterOfRegion.size();
            m_clusterOfRegion.push_back(cluster);
            m_regionPortals.emplace_back();
            m_regionAt[k] = rid;

            std::vector<int> stack;
            stack.push_back(k);
            while (!stack.empty()) {
                const int cur = stack.back();
                stack.pop_back();
                const int cc = cur % cols;
                const int cr = cur / cols;
                collectNeighbors(cc, cr, ns);
                for (const Cell& n : ns) {
                    const int nk = key(n.first, n.second);
                    if (m_regionAt[nk] >= 0)
                        continue;
                    if (clusterAt(n.first, n.second) != cluster)
                        continue;
                    if (m_opt.regionTag &&
                        m_opt.regionTag(n.first, n.second,
                                        m_map.tileAt(n.first, n.second)) != tag)
                        continue;
                    m_regionAt[nk] = rid;
                    stack.push_back(nk);
                }
            }
        }
    }

    // 2) 跨区域的相邻格子对 => 门户/关键点
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            const int k = key(c, r);
            if (m_regionAt[k] < 0)
                continue;
            collectNeighbors(c, r, ns);
            for (const Cell& n : ns) {
                const int nk = key(n.first, n.second);
                if (nk <= k)          // 每对无向相邻只记一次
                    continue;
                const int ra = m_regionAt[k];
                const int rb = m_regionAt[nk];
                if (ra < 0 || rb < 0 || ra == rb)
                    continue;
                Portal p;
                p.colA = c; p.rowA = r;
                p.colB = n.first; p.rowB = n.second;
                p.regionA = ra; p.regionB = rb;
                const int pi = (int)m_portals.size();
                m_portals.push_back(p);
                m_regionPortals[ra].push_back(pi);
                m_regionPortals[rb].push_back(pi);
            }
        }
    }

    // 3) 区域图邻接
    m_adj.assign(m_clusterOfRegion.size(), {});
    for (size_t pi = 0; pi < m_portals.size(); ++pi) {
        const Portal& p = m_portals[pi];
        double cost = 1.0;
        if (!m_map.isHex() && m_opt.rectDiagonal &&
            p.colA != p.colB && p.rowA != p.rowB)
            cost = std::sqrt(2.0);
        Edge ab;
        ab.to = p.regionB;
        ab.portal = (int)pi;
        ab.cost = cost;
        m_adj[p.regionA].push_back(ab);
        Edge ba;
        ba.to = p.regionA;
        ba.portal = (int)pi;
        ba.cost = cost;
        m_adj[p.regionB].push_back(ba);
    }

    m_built = true;
    return true;
}

bool JZTileRegionGraph::localPath(int sc, int sr, int tc, int tr,
                                  int region, std::vector<Cell>& out) const
{
    JZTilePathFinder::Options opt;
    opt.rectDiagonal = m_opt.rectDiagonal;
    opt.cutCorners = m_opt.cutCorners;
    opt.walkable = [this, region](int c, int r, int) {
        return m_regionAt[key(c, r)] == region;
    };
    JZTilePathFinder finder(m_map, opt);
    return finder.find(sc, sr, tc, tr, out);
}

void JZTileRegionGraph::appendPath(std::vector<Cell>& dst,
                                   const std::vector<Cell>& part)
{
    if (part.empty())
        return;
    const size_t from = dst.empty() ? 0 : 1;   // 门户端点已在 dst 里
    for (size_t i = from; i < part.size(); ++i)
        dst.push_back(part[i]);
}

bool JZTileRegionGraph::find(int sc, int sr, int tc, int tr,
                             std::vector<Cell>& out) const
{
    if (!m_built)
        return false;
    const int rs = regionAt(sc, sr);
    const int rg = regionAt(tc, tr);
    if (rs < 0 || rg < 0)
        return false;

    std::vector<Cell> result;
    if (rs == rg) {
        if (!localPath(sc, sr, tc, tr, rs, result))
            return false;
        out = std::move(result);
        return true;
    }

    // 1) 区域图上 Dijkstra (区域数远小于格子数, 用 0 启发式即可)
    struct Q { double d; int k; };
    struct Cmp {
        bool operator()(const Q& a, const Q& b) const { return a.d > b.d; }
    };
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
            const double nd = dist[cur.k] + e.cost;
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

    std::vector<int> chain;   // 门户序列
    for (int cur = rg; cur != rs;) {
        const int pi = prevPortal[cur];
        if (pi < 0)
            return false;
        chain.push_back(pi);
        cur = prev[cur];
    }
    std::reverse(chain.begin(), chain.end());

    // 2) 逐段区域内 A* + 跨门户
    int curRegion = rs;
    int curC = sc, curR = sr;
    for (int pi : chain) {
        const Portal& p = m_portals[pi];
        int ec = 0, er = 0, nc = 0, nr = 0;
        if (p.regionA == curRegion) {
            ec = p.colA; er = p.rowA; nc = p.colB; nr = p.rowB;
        } else if (p.regionB == curRegion) {
            ec = p.colB; er = p.rowB; nc = p.colA; nr = p.rowA;
        } else {
            return false;   // 不应发生: 区域序列与门户不自洽
        }
        std::vector<Cell> seg;
        if (!localPath(curC, curR, ec, er, curRegion, seg))
            return false;
        appendPath(result, seg);
        result.emplace_back(nc, nr);
        curRegion = (p.regionA == curRegion) ? p.regionB : p.regionA;
        curC = nc;
        curR = nr;
    }

    std::vector<Cell> seg;
    if (!localPath(curC, curR, tc, tr, curRegion, seg))
        return false;
    appendPath(result, seg);
    out = std::move(result);
    return true;
}
