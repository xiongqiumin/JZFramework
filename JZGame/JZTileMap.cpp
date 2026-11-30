#include "JZTileMap.h"
#include "JZPainter.h"

#include <algorithm>
#include <cmath>

namespace {

struct HexPt { double x, y; };

// SAT: 在一条轴上投影两个凸多边形, 区间分离(含仅贴边)即不相交。
bool separatedOnAxis(const HexPt* poly, int n, const HexPt* box, int m,
                     double ax, double ay)
{
    double p0 = poly[0].x * ax + poly[0].y * ay;
    double p1 = p0;
    for (int i = 1; i < n; ++i) {
        const double v = poly[i].x * ax + poly[i].y * ay;
        p0 = std::min(p0, v);
        p1 = std::max(p1, v);
    }
    double b0 = box[0].x * ax + box[0].y * ay;
    double b1 = b0;
    for (int i = 1; i < m; ++i) {
        const double v = box[i].x * ax + box[i].y * ay;
        b0 = std::min(b0, v);
        b1 = std::max(b1, v);
    }
    return p1 <= b0 || b1 <= p0;   // 半开区间: 只贴边不算重叠
}

// 凸六边形 vs AABB: 6 条边法线 + x/y 两轴。
bool polyIntersectsBox(const HexPt* poly, int n, const JZBody& area)
{
    const HexPt box[4] = {
        {area.x, area.y}, {area.x + area.w, area.y},
        {area.x + area.w, area.y + area.h}, {area.x, area.y + area.h}
    };
    if (separatedOnAxis(poly, n, box, 4, 1, 0))
        return false;
    if (separatedOnAxis(poly, n, box, 4, 0, 1))
        return false;
    for (int i = 0; i < n; ++i) {
        const int j = (i + 1) % n;
        const double ax = -(poly[j].y - poly[i].y);
        const double ay = poly[j].x - poly[i].x;
        if (separatedOnAxis(poly, n, box, 4, ax, ay))
            return false;
    }
    return true;
}

bool pointInConvex(const HexPt* poly, int n, double x, double y)
{
    bool pos = false, neg = false;
    for (int i = 0; i < n; ++i) {
        const int j = (i + 1) % n;
        const double cross = (poly[j].x - poly[i].x) * (y - poly[i].y)
                           - (poly[j].y - poly[i].y) * (x - poly[i].x);
        if (cross > 1e-9)
            pos = true;
        else if (cross < -1e-9)
            neg = true;
        if (pos && neg)
            return false;
    }
    return true;
}

} // namespace

JZRect JZTileset::tileRect(int id) const
{
    if (isEmpty() || id < 0)
        return JZRect();
    const int cols = columns();
    if (cols <= 0 || id >= count())
        return JZRect();
    return JZRect((id % cols) * m_tw, (id / cols) * m_th, m_tw, m_th);
}

void JZTileMap::setTileset(const JZTileset& ts)
{
    m_tileset = ts;
    // 只扩展, 不清空: 调用方常先 setSolid(id,false) 再 setTileset, 直接 assign 会把
    // 这些标记全抹掉(默认又变实心)。新 id 仍默认实心。
    const int n = m_tileset.count();
    if (n > (int)m_solid.size())
        m_solid.resize((size_t)n, true);
}

void JZTileMap::setTiles(int cols, int rows, std::vector<int> tiles)
{
    m_cols = std::max(0, cols);
    m_rows = std::max(0, rows);
    m_tiles = std::move(tiles);
    if ((int)m_tiles.size() < m_cols * m_rows)
        m_tiles.resize(m_cols * m_rows, -1);
}

void JZTileMap::clear()
{
    m_tiles.clear();
    m_cols = m_rows = 0;
}

int JZTileMap::tileAt(int col, int row) const
{
    if (col < 0 || row < 0 || col >= m_cols || row >= m_rows)
        return -1;
    return m_tiles[(size_t)row * m_cols + col];
}

void JZTileMap::setTile(int col, int row, int id)
{
    if (col < 0 || row < 0 || col >= m_cols || row >= m_rows)
        return;
    m_tiles[(size_t)row * m_cols + col] = id;
}

bool JZTileMap::isSolidId(int id) const
{
    if (id < 0)
        return false;
    if (id < (int)m_solid.size())
        return m_solid[id];
    return true;   // 未显式标记的 id 默认实心
}

void JZTileMap::setSolid(int id, bool solid)
{
    if (id < 0)
        return;
    if (id >= (int)m_solid.size())
        m_solid.resize(id + 1, true);
    m_solid[id] = solid;
}

void JZTileMap::setGrid(Grid grid, HexOffset offset)
{
    m_grid = grid;
    m_hexOffset = offset;
}

bool JZTileMap::shifted(int index) const
{
    const int parity = m_hexOffset == HexOffset::Odd ? 1 : 0;
    return (index & 1) == parity;
}

void JZTileMap::isoCenter(int col, int row, double& cx, double& cy) const
{
    // (c-r) 决定横向, (c+r) 决定纵向: 相邻格沿"右下 / 左下"两个方向铺开。
    const double hw = 0.5 * m_tileset.tileWidth();
    const double hh = 0.5 * m_tileset.tileHeight();
    cx = (col - row) * hw + hw;
    cy = (col + row) * hh + hh;
}

void JZTileMap::diamondVertices(int col, int row, double v[4][2]) const
{
    double cx = 0, cy = 0;
    isoCenter(col, row, cx, cy);
    const double hw = 0.5 * m_tileset.tileWidth();
    const double hh = 0.5 * m_tileset.tileHeight();
    v[0][0] = cx;      v[0][1] = cy - hh;   // 上
    v[1][0] = cx + hw; v[1][1] = cy;        // 右
    v[2][0] = cx;      v[2][1] = cy + hh;   // 下
    v[3][0] = cx - hw; v[3][1] = cy;        // 左
}

bool JZTileMap::diamondOverlaps(int col, int row, const JZBody& area) const
{
    double v[4][2];
    diamondVertices(col, row, v);
    HexPt poly[4];
    for (int i = 0; i < 4; ++i)
        poly[i] = {v[i][0], v[i][1]};
    return polyIntersectsBox(poly, 4, area);
}

void JZTileMap::hexCenter(int col, int row, double& cx, double& cy) const
{
    const double tw = m_tileset.tileWidth();
    const double th = m_tileset.tileHeight();
    if (m_grid == Grid::HexPointy) {
        // 尖顶: 水平步距 = tw, 垂直步距 = 0.75*th, 被错开的行右移半格。
        // 两个 +0.5 让 (0,0) 的外接矩形左上角落在世界原点。
        cx = tw * (col + (shifted(row) ? 0.5 : 0.0) + 0.5);
        cy = 0.75 * th * row + 0.5 * th;
    } else {
        // 平顶: 垂直步距 = th, 水平步距 = 0.75*tw, 被错开的列下移半格。
        cx = 0.75 * tw * col + 0.5 * tw;
        cy = th * (row + (shifted(col) ? 0.5 : 0.0)) + 0.5 * th;
    }
}

JZBody JZTileMap::tileBody(int col, int row) const
{
    const double tw = m_tileset.tileWidth();
    const double th = m_tileset.tileHeight();
    if (m_grid == Grid::Rect)
        return JZBody(col * tw, row * th, tw, th);
    double cx = 0, cy = 0;
    if (m_grid == Grid::Iso)
        isoCenter(col, row, cx, cy);
    else
        hexCenter(col, row, cx, cy);
    return JZBody(cx - 0.5 * tw, cy - 0.5 * th, tw, th);
}

void JZTileMap::tileCenter(int col, int row, double& cx, double& cy) const
{
    if (m_grid == Grid::Rect) {
        cx = col * (double)m_tileset.tileWidth() + 0.5 * m_tileset.tileWidth();
        cy = row * (double)m_tileset.tileHeight() + 0.5 * m_tileset.tileHeight();
    } else if (m_grid == Grid::Iso) {
        isoCenter(col, row, cx, cy);
    } else {
        hexCenter(col, row, cx, cy);
    }
}

JZPoint JZTileMap::cellCenter(int col, int row) const
{
    double cx = 0, cy = 0;
    tileCenter(col, row, cx, cy);
    return JZPoint(cx, cy);
}

void JZTileMap::hexVertices(int col, int row, double v[6][2]) const
{
    double cx = 0, cy = 0;
    hexCenter(col, row, cx, cy);
    const double hw = 0.5 * m_tileset.tileWidth();
    const double hh = 0.5 * m_tileset.tileHeight();

    if (m_grid == Grid::HexPointy) {
        v[0][0] = cx;       v[0][1] = cy - hh;
        v[1][0] = cx + hw;  v[1][1] = cy - 0.5 * hh;
        v[2][0] = cx + hw;  v[2][1] = cy + 0.5 * hh;
        v[3][0] = cx;       v[3][1] = cy + hh;
        v[4][0] = cx - hw;  v[4][1] = cy + 0.5 * hh;
        v[5][0] = cx - hw;  v[5][1] = cy - 0.5 * hh;
    } else {
        v[0][0] = cx - hw;      v[0][1] = cy;
        v[1][0] = cx - 0.5 * hw; v[1][1] = cy - hh;
        v[2][0] = cx + 0.5 * hw; v[2][1] = cy - hh;
        v[3][0] = cx + hw;      v[3][1] = cy;
        v[4][0] = cx + 0.5 * hw; v[4][1] = cy + hh;
        v[5][0] = cx - 0.5 * hw; v[5][1] = cy + hh;
    }
}

bool JZTileMap::hexContains(int col, int row, double x, double y) const
{
    double v[6][2];
    hexVertices(col, row, v);
    HexPt poly[6];
    for (int i = 0; i < 6; ++i)
        poly[i] = {v[i][0], v[i][1]};
    return pointInConvex(poly, 6, x, y);
}

bool JZTileMap::hexOverlaps(int col, int row, const JZBody& area) const
{
    double v[6][2];
    hexVertices(col, row, v);
    HexPt poly[6];
    for (int i = 0; i < 6; ++i)
        poly[i] = {v[i][0], v[i][1]};
    return polyIntersectsBox(poly, 6, area);
}

void JZTileMap::queryCells(const JZBody& area, int& c0, int& c1,
                           int& r0, int& r1) const
{
    const double tw = m_tileset.tileWidth();
    const double th = m_tileset.tileHeight();
    if (m_grid == Grid::Rect) {
        c0 = (int)std::floor(area.x / tw) - 1;
        c1 = (int)std::ceil((area.x + area.w) / tw) + 1;
        r0 = (int)std::floor(area.y / th) - 1;
        r1 = (int)std::ceil((area.y + area.h) / th) + 1;
    } else if (m_grid == Grid::Iso) {
        // 视图四角反算到 (c,r) 空间, 取包围盒 (超集, 逐格再按 AABB 剔除)。
        const double hw = 0.5 * tw;
        const double hh = 0.5 * th;
        const double xs[4] = {area.x, area.x + area.w, area.x, area.x + area.w};
        const double ys[4] = {area.y, area.y, area.y + area.h, area.y + area.h};
        double cmin = 1e30, cmax = -1e30, rmin = 1e30, rmax = -1e30;
        for (int i = 0; i < 4; ++i) {
            const double u = (xs[i] - hw) / hw;
            const double v = (ys[i] - hh) / hh;
            const double c = 0.5 * (u + v);
            const double r = 0.5 * (v - u);
            cmin = std::min(cmin, c);
            cmax = std::max(cmax, c);
            rmin = std::min(rmin, r);
            rmax = std::max(rmax, r);
        }
        c0 = (int)std::floor(cmin) - 2;
        c1 = (int)std::ceil(cmax) + 2;
        r0 = (int)std::floor(rmin) - 2;
        r1 = (int)std::ceil(rmax) + 2;
    } else if (m_grid == Grid::HexPointy) {
        const double stepY = 0.75 * th;
        c0 = (int)std::floor(area.x / tw) - 2;
        c1 = (int)std::ceil((area.x + area.w) / tw) + 2;
        r0 = (int)std::floor(area.y / stepY) - 2;
        r1 = (int)std::ceil((area.y + area.h) / stepY) + 2;
    } else {
        const double stepX = 0.75 * tw;
        c0 = (int)std::floor(area.x / stepX) - 2;
        c1 = (int)std::ceil((area.x + area.w) / stepX) + 2;
        r0 = (int)std::floor(area.y / th) - 2;
        r1 = (int)std::ceil((area.y + area.h) / th) + 2;
    }
    c0 = std::max(0, c0);
    r0 = std::max(0, r0);
    c1 = std::min(m_cols - 1, c1);
    r1 = std::min(m_rows - 1, r1);
}

int JZTileMap::columnAtWorld(double x) const
{
    const int tw = m_tileset.tileWidth();
    return tw > 0 ? (int)std::floor(x / tw) : 0;
}

int JZTileMap::rowAtWorld(double y) const
{
    const int th = m_tileset.tileHeight();
    return th > 0 ? (int)std::floor(y / th) : 0;
}

bool JZTileMap::cellAtWorld(double x, double y, int& col, int& row) const
{
    const double tw = m_tileset.tileWidth();
    const double th = m_tileset.tileHeight();
    if (tw <= 0 || th <= 0)
        return false;

    if (m_grid == Grid::Rect) {
        const int c = (int)std::floor(x / tw);
        const int r = (int)std::floor(y / th);
        if (c < 0 || r < 0 || c >= m_cols || r >= m_rows)
            return false;
        col = c;
        row = r;
        return true;
    }

    if (m_grid == Grid::Iso) {
        // 反算: u = (c-r), v = (c+r), 四舍五入到最近中心, 再判是否落在菱形内。
        const double hw = 0.5 * tw;
        const double hh = 0.5 * th;
        const double u = (x - hw) / hw;
        const double v = (y - hh) / hh;
        const int c = (int)std::lround(0.5 * (u + v));
        const int r = (int)std::lround(0.5 * (v - u));
        if (c < 0 || r < 0 || c >= m_cols || r >= m_rows)
            return false;
        if (std::fabs(u - (c - r)) + std::fabs(v - (c + r)) > 1.0 + 1e-9)
            return false;               // 落在 AABB 四角 (菱形外)
        col = c;
        row = r;
        return true;
    }

    if (m_grid == Grid::HexPointy) {
        const int rMid = (int)std::floor(y / (0.75 * th));
        for (int r = rMid - 1; r <= rMid + 1; ++r) {
            if (r < 0 || r >= m_rows)
                continue;
            const double shift = shifted(r) ? 0.5 : 0.0;
            const int cMid = (int)std::floor(x / tw - shift);
            for (int c = cMid - 1; c <= cMid + 1; ++c) {
                if (c < 0 || c >= m_cols)
                    continue;
                if (hexContains(c, r, x, y)) {
                    col = c;
                    row = r;
                    return true;
                }
            }
        }
    } else {
        const int cMid = (int)std::floor(x / (0.75 * tw));
        for (int c = cMid - 1; c <= cMid + 1; ++c) {
            if (c < 0 || c >= m_cols)
                continue;
            const double shift = shifted(c) ? 0.5 : 0.0;
            const int rMid = (int)std::floor(y / th - shift);
            for (int r = rMid - 1; r <= rMid + 1; ++r) {
                if (r < 0 || r >= m_rows)
                    continue;
                if (hexContains(c, r, x, y)) {
                    col = c;
                    row = r;
                    return true;
                }
            }
        }
    }
    return false;
}

void JZTileMap::hexToAxial(int col, int row, int& q, int& r) const
{
    if (!isHex()) {
        q = col;
        r = row;
        return;
    }
    const bool odd = m_hexOffset == HexOffset::Odd;
    if (m_grid == Grid::HexPointy) {
        r = row;
        q = col - (odd ? floorDiv2(row) : ceilDiv2(row));
    } else {
        q = col;
        r = row - (odd ? floorDiv2(col) : ceilDiv2(col));
    }
}

void JZTileMap::hexFromAxial(int q, int r, int& col, int& row) const
{
    if (!isHex()) {
        col = q;
        row = r;
        return;
    }
    const bool odd = m_hexOffset == HexOffset::Odd;
    if (m_grid == Grid::HexPointy) {
        row = r;
        col = q + (odd ? floorDiv2(r) : ceilDiv2(r));
    } else {
        col = q;
        row = r + (odd ? floorDiv2(q) : ceilDiv2(q));
    }
}

int JZTileMap::sameNeighborMask(int col, int row, bool eightNeighbor,
                               bool outOfBoundsSame) const
{
    const int self = tileAt(col, row);
    if (self < 0)
        return 0;                        // 空格不参与拼接

    // 越界的那一格: 按策略算"同一地形"(边缘不描边) 或 "不同地形"(描一圈边界)。
    const auto sameAt = [&](int c, int r) {
        if (!containsCell(c, r))
            return outOfBoundsSame;
        return tileAt(c, r) == self;
    };

    int mask = 0;
    if (isHex()) {
        for (int d = 0; d < 6; ++d) {
            int nc = col, nr = row;
            hexNeighbor(col, row, d, nc, nr);
            if (sameAt(nc, nr))
                mask |= 1 << d;
        }
        return mask;
    }

    if (eightNeighbor) {
        static const int dx[8] = {0, 1, 1, 1, 0, -1, -1, -1};
        static const int dy[8] = {-1, -1, 0, 1, 1, 1, 0, -1};
        for (int d = 0; d < 8; ++d) {
            if (sameAt(col + dx[d], row + dy[d]))
                mask |= 1 << d;
        }
        return mask;
    }

    static const int dx[4] = {0, 1, 0, -1};
    static const int dy[4] = {-1, 0, 1, 0};
    for (int d = 0; d < 4; ++d) {
        if (sameAt(col + dx[d], row + dy[d]))
            mask |= 1 << d;
    }
    return mask;
}

void JZTileMap::hexNeighbor(int col, int row, int dir, int& nc, int& nr) const
{
    nc = col;
    nr = row;
    if (!isHex() || dir < 0 || dir > 5)
        return;
    static const int kDelta[6][2] = {
        {1, 0}, {1, -1}, {0, -1}, {-1, 0}, {-1, 1}, {0, 1}
    };
    int q = 0, r = 0;
    hexToAxial(col, row, q, r);
    hexFromAxial(q + kDelta[dir][0], r + kDelta[dir][1], nc, nr);
}

void JZTileMap::draw(JZPainter* painter, const JZBody& view) const
{
    if (!painter || isEmpty())
        return;
    const int tw = m_tileset.tileWidth();
    const int th = m_tileset.tileHeight();

    int c0, c1, r0, r1;
    queryCells(view, c0, c1, r0, r1);

    if (m_grid == Grid::Iso) {
        // 等距必须按屏幕纵深 (c+r) 从后往前画: 行优先会把前排菱形盖到后排上。
        const int dMin = c0 + r0;
        const int dMax = c1 + r1;
        for (int d = dMin; d <= dMax; ++d) {
            const int cStart = std::max(c0, d - r1);
            const int cEnd = std::min(c1, d - r0);
            for (int c = cStart; c <= cEnd; ++c) {
                const int r = d - c;
                const int id = tileAt(c, r);
                if (id < 0)
                    continue;
                const JZRect src = m_tileset.tileRect(id);
                if (src.isEmpty())
                    continue;
                const JZBody b = tileBody(c, r);
                if (!b.intersects(view))
                    continue;
                painter->drawPixmap(m_tileset.atlas(), src,
                                    (int)std::round(b.x), (int)std::round(b.y),
                                    tw, th);
            }
        }
        return;
    }

    for (int r = r0; r <= r1; r++) {
        for (int c = c0; c <= c1; c++) {
            const int id = tileAt(c, r);
            if (id < 0)
                continue;
            const JZRect src = m_tileset.tileRect(id);
            if (src.isEmpty())
                continue;
            const JZBody b = tileBody(c, r);
            painter->drawPixmap(m_tileset.atlas(), src,
                                (int)std::round(b.x), (int)std::round(b.y),
                                tw, th);
        }
    }
}
