#include "JZHexMap.h"
#include "JZPainter.h"

#include <algorithm>
#include <cmath>

namespace {

struct GeoPt { double x, y; };

bool separatedOnAxis(const GeoPt* poly, int n, const GeoPt* box, int m,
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
    return p1 <= b0 || b1 <= p0;
}

bool polyIntersectsBox(const GeoPt* poly, int n, const JZRectF& area)
{
    const GeoPt box[4] = {
        {area.x(), area.y()},
        {area.x() + area.width(), area.y()},
        {area.x() + area.width(), area.y() + area.height()},
        {area.x(), area.y() + area.height()}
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

bool pointInConvex(const GeoPt* poly, int n, double x, double y)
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

void JZHexMap::syncSolid()
{
    const int n = m_tileset.count();
    if (n > (int)m_solid.size())
        m_solid.resize(n, true);
}

void JZHexMap::setTiles(int qMin, int rMin, int qMax, int rMax, std::vector<int> tiles)
{
    m_qMin = qMin;
    m_qMax = qMax;
    m_rMin = rMin;
    m_rMax = rMax;
    m_tiles = std::move(tiles);
    if ((int)m_tiles.size() < cellCount())
        m_tiles.resize(cellCount(), -1);
}

void JZHexMap::clear()
{
    m_qMin = 0;
    m_qMax = -1;
    m_rMin = 0;
    m_rMax = -1;
    m_tiles.clear();
}

int JZHexMap::tileAt(int q, int r) const
{
    const int k = cellIndex(q, r);
    return k < 0 ? -1 : m_tiles[k];
}

void JZHexMap::setTile(int q, int r, int id)
{
    const int k = cellIndex(q, r);
    if (k >= 0)
        m_tiles[k] = id;
}

bool JZHexMap::isSolidId(int id) const
{
    if (id < 0)
        return false;
    if (id < (int)m_solid.size())
        return m_solid[id];
    return true;
}

void JZHexMap::setSolid(int id, bool solid)
{
    if (id < 0)
        return;
    if (id >= (int)m_solid.size())
        m_solid.resize(id + 1, true);
    m_solid[id] = solid;
}

JZRectF JZHexMap::tileBody(int q, int r) const
{
    const JZPointF c = tileCenter(q, r);
    const double tw = m_tileset.tileWidth();
    const double th = m_tileset.tileHeight();
    return JZRectF(c.x() - 0.5 * tw, c.y() - 0.5 * th, tw, th);
}

JZPointF JZHexMap::tileCenter(int q, int r) const
{
    const double tw = m_tileset.tileWidth();
    const double th = m_tileset.tileHeight();
    if (m_orientation == Orientation::Pointy)
        return JZPointF(tw * (q + 0.5 * r + 0.5), 0.75 * th * r + 0.5 * th);
    return JZPointF(0.75 * tw * q + 0.5 * tw, th * (r + 0.5 * q + 0.5));
}

JZResult<JZPointF> JZHexMap::axialAtWorld(double x, double y) const
{
    const double tw = m_tileset.tileWidth();
    const double th = m_tileset.tileHeight();
    if (tw <= 0 || th <= 0)
        return JZResult<JZPointF>::Error("empty tileset");
    if (m_orientation == Orientation::Pointy) {
        const double rf = (y - 0.5 * th) / (0.75 * th);
        const double qf = (x - 0.5 * tw) / tw - 0.5 * rf;
        return JZResult<JZPointF>::Ok(JZPointF(qf, rf));
    }
    const double qf = (x - 0.5 * tw) / (0.75 * tw);
    const double rf = (y - 0.5 * th) / th - 0.5 * qf;
    return JZResult<JZPointF>::Ok(JZPointF(qf, rf));
}

JZPointF JZHexMap::worldFromAxial(const JZPointF& axial) const
{
    const double tw = m_tileset.tileWidth();
    const double th = m_tileset.tileHeight();
    if (m_orientation == Orientation::Pointy)
        return JZPointF(tw * (axial.x() + 0.5 * axial.y() + 0.5),
                        0.75 * th * axial.y() + 0.5 * th);
    return JZPointF(0.75 * tw * axial.x() + 0.5 * tw,
                    th * (axial.y() + 0.5 * axial.x() + 0.5));
}

JZPointF JZHexMap::cubeRound(double qf, double rf)
{
    double sf = -qf - rf;
    int q = (int)std::round(qf);
    int r = (int)std::round(rf);
    int s = (int)std::round(sf);
    const double dq = std::fabs(q - qf);
    const double dr = std::fabs(r - rf);
    const double ds = std::fabs(s - sf);
    if (dq > dr && dq > ds)
        q = -r - s;
    else if (dr > ds)
        r = -q - s;
    else
        s = -q - r;
    return JZPointF((double)q, (double)r);
}

JZResult<JZPointF> JZHexMap::cellAtWorld(double x, double y) const
{
    const auto axial = axialAtWorld(x, y);
    if (!axial.isOk())
        return axial;
    const JZPointF cell = cubeRound(axial.value().x(), axial.value().y());
    const int q = (int)cell.x();
    const int r = (int)cell.y();
    if (!containsCell(q, r) || !hexContains(q, r, x, y))
        return JZResult<JZPointF>::Error("point is outside hex map");
    return JZResult<JZPointF>::Ok(cell);
}

void JZHexMap::neighbor(int q, int r, int dir, int& nq, int& nr)
{
    static const int kDelta[6][2] = {
        {1, 0}, {1, -1}, {0, -1}, {-1, 0}, {-1, 1}, {0, 1}
    };
    if (dir < 0 || dir > 5) {
        nq = q;
        nr = r;
        return;
    }
    nq = q + kDelta[dir][0];
    nr = r + kDelta[dir][1];
}

double JZHexMap::distance(int q1, int r1, int q2, int r2)
{
    const int dq = q1 - q2;
    const int dr = r1 - r2;
    return (std::abs(dq) + std::abs(dr) + std::abs(dq + dr)) * 0.5;
}

void JZHexMap::hexVertices(int q, int r, double v[6][2]) const
{
    const JZPointF c = tileCenter(q, r);
    const double hw = 0.5 * m_tileset.tileWidth();
    const double hh = 0.5 * m_tileset.tileHeight();
    if (m_orientation == Orientation::Pointy) {
        v[0][0] = c.x();       v[0][1] = c.y() - hh;
        v[1][0] = c.x() + hw;  v[1][1] = c.y() - 0.5 * hh;
        v[2][0] = c.x() + hw;  v[2][1] = c.y() + 0.5 * hh;
        v[3][0] = c.x();       v[3][1] = c.y() + hh;
        v[4][0] = c.x() - hw;  v[4][1] = c.y() + 0.5 * hh;
        v[5][0] = c.x() - hw;  v[5][1] = c.y() - 0.5 * hh;
    } else {
        v[0][0] = c.x() - hw;      v[0][1] = c.y();
        v[1][0] = c.x() - 0.5 * hw; v[1][1] = c.y() - hh;
        v[2][0] = c.x() + 0.5 * hw; v[2][1] = c.y() - hh;
        v[3][0] = c.x() + hw;      v[3][1] = c.y();
        v[4][0] = c.x() + 0.5 * hw; v[4][1] = c.y() + hh;
        v[5][0] = c.x() - 0.5 * hw; v[5][1] = c.y() + hh;
    }
}

bool JZHexMap::hexContains(int q, int r, double x, double y) const
{
    double v[6][2];
    hexVertices(q, r, v);
    GeoPt poly[6];
    for (int i = 0; i < 6; ++i)
        poly[i] = {v[i][0], v[i][1]};
    return pointInConvex(poly, 6, x, y);
}

bool JZHexMap::hexOverlaps(int q, int r, const JZRectF& area) const
{
    double v[6][2];
    hexVertices(q, r, v);
    GeoPt poly[6];
    for (int i = 0; i < 6; ++i)
        poly[i] = {v[i][0], v[i][1]};
    return polyIntersectsBox(poly, 6, area);
}

void JZHexMap::draw(JZPainter* painter, const JZRectF& view) const
{
    if (!painter || isEmpty())
        return;
    for (int r = m_rMin; r <= m_rMax; ++r) {
        for (int q = m_qMin; q <= m_qMax; ++q) {
            const JZRectF body = tileBody(q, r);
            if (!body.intersects(view))
                continue;
            const int id = tileAt(q, r);
            if (id < 0)
                continue;
            const JZRect src = m_tileset.tileRect(id);
            if (src.isEmpty())
                continue;
            painter->drawPixmap(m_tileset.atlas(), src,
                                (int)std::round(body.x()), (int)std::round(body.y()),
                                (int)m_tileset.tileWidth(), (int)m_tileset.tileHeight());
        }
    }
}
