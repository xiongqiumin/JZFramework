#include "JZTileMap.h"
#include "JZPainter.h"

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
    m_solid.assign(m_tileset.count(), true);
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

JZBody JZTileMap::tileBody(int col, int row) const
{
    return JZBody(col * m_tileset.tileWidth(), row * m_tileset.tileHeight(),
                  m_tileset.tileWidth(), m_tileset.tileHeight());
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

void JZTileMap::draw(JZPainter* painter, const JZBody& view) const
{
    if (!painter || isEmpty())
        return;
    const int tw = m_tileset.tileWidth();
    const int th = m_tileset.tileHeight();

    int c0 = (int)std::floor(view.x / tw);
    int c1 = (int)std::ceil((view.x + view.w) / tw);
    int r0 = (int)std::floor(view.y / th);
    int r1 = (int)std::ceil((view.y + view.h) / th);
    c0 = std::max(0, c0); r0 = std::max(0, r0);
    c1 = std::min(m_cols - 1, c1); r1 = std::min(m_rows - 1, r1);

    for (int r = r0; r <= r1; r++) {
        for (int c = c0; c <= c1; c++) {
            const int id = tileAt(c, r);
            if (id < 0)
                continue;
            const JZRect src = m_tileset.tileRect(id);
            if (src.isEmpty())
                continue;
            painter->drawPixmap(m_tileset.atlas(), src, c * tw, r * th, tw, th);
        }
    }
}
