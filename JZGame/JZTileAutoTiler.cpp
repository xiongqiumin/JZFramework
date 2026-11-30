#include "JZTileAutoTiler.h"

#include <array>

namespace {

// 合法 = 每个角位为 1 时, 它相邻的两条边也必须为 1 (否则归并后不该出现)。
bool blobMaskValid(int m)
{
    return (!(m & (1 << 1)) || ((m & (1 << 0)) && (m & (1 << 2))))
        && (!(m & (1 << 3)) || ((m & (1 << 2)) && (m & (1 << 4))))
        && (!(m & (1 << 5)) || ((m & (1 << 4)) && (m & (1 << 6))))
        && (!(m & (1 << 7)) || ((m & (1 << 6)) && (m & (1 << 0))));
}

} // namespace

int JZTileAutoTiler::blob47Index(int mask8)
{
    static const std::array<int, 256> lut = [] {
        std::array<int, 256> t{};
        int next = 0;
        for (int m = 0; m < 256; ++m)
            t[(size_t)m] = blobMaskValid(m) ? next++ : -1;
        return t;
    }();
    if (mask8 < 0 || mask8 > 255)
        return -1;
    return lut[(size_t)mask8];
}

void JZTileAutoTiler::setBlob47Table(const std::vector<int>& tiles47)
{
    m_table.assign(256, -1);
    for (int m = 0; m < 256; ++m) {
        const int idx = blob47Index(m);
        if (idx >= 0 && idx < (int)tiles47.size())
            m_table[(size_t)m] = tiles47[(size_t)idx];
    }
}

int JZTileAutoTiler::maskAt(const JZTileMap& terrain, int col, int row) const
{
    if (terrain.tileAt(col, row) != m_terrainId)
        return 0;

    const bool eight = m_neighbors == Neighbors::Eight;
    int mask = terrain.sameNeighborMask(col, row, eight,
                                        m_oob == OutOfBounds::Same);

    if (eight && m_cornerMerge) {
        // 47-blob 的角位归并: 斜角只有在**两条相邻边都连通**时才算连通,
        // 任一条边断掉, 这个角位就不成立 (与 blob47Index 的合法性判定一致)。
        if (!(mask & (1 << 0)) || !(mask & (1 << 2)))
            mask &= ~(1 << 1);
        if (!(mask & (1 << 2)) || !(mask & (1 << 4)))
            mask &= ~(1 << 3);
        if (!(mask & (1 << 4)) || !(mask & (1 << 6)))
            mask &= ~(1 << 5);
        if (!(mask & (1 << 6)) || !(mask & (1 << 0)))
            mask &= ~(1 << 7);
    }
    return mask;
}

int JZTileAutoTiler::tileFor(int mask) const
{
    if (mask >= 0 && mask < (int)m_table.size() && m_table[(size_t)mask] >= 0)
        return m_table[(size_t)mask];
    return m_fallback;
}

int JZTileAutoTiler::tileFor(int mask, int col, int row) const
{
    if (!m_variants.empty()) {
        unsigned h = (unsigned)col * 73856093u ^ (unsigned)row * 19349663u ^ m_variantSeed;
        h ^= h >> 13;
        h *= 2654435761u;
        h ^= h >> 16;
        return m_variants[(size_t)(h % m_variants.size())];
    }
    return tileFor(mask);
}

std::vector<int> JZTileAutoTiler::build(const JZTileMap& terrain) const
{
    const int cols = terrain.columns();
    const int rows = terrain.rows();
    std::vector<int> out;
    if (cols <= 0 || rows <= 0)
        return out;

    out.assign((size_t)cols * rows, m_otherTile);
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            const bool mine = terrain.tileAt(c, r) == m_terrainId;
            if (!mine && m_variants.empty())
                continue;               // 留给别的地形层 (otherTile)
            out[(size_t)r * cols + c] =
                tileFor(mine ? maskAt(terrain, c, r) : 0, c, r);
        }
    }
    return out;
}

bool JZTileAutoTiler::apply(const JZTileMap& terrain, JZTileMap& out) const
{
    if (terrain.columns() <= 0 || terrain.rows() <= 0)
        return false;
    out.setTiles(terrain.columns(), terrain.rows(), build(terrain));
    return true;
}
