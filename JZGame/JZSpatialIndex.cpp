#include "JZSpatialIndex.h"

#include <algorithm>
#include <cmath>

void JZSpatialIndex::clear()
{
    m_cells.clear();
    m_large.clear();
    m_stamp.clear();
    m_count = 0;
    m_queryId = 0;
}

void JZSpatialIndex::setCellSize(double size)
{
    if (!(size > 1e-6))
        return;
    if (std::fabs(size - m_cell) < 1e-9)
        return;
    m_cell = size;
    clear();            // 旧键按旧尺寸算的, 直接作废
}

void JZSpatialIndex::insert(const void* payload, const JZRectF& box)
{
    if (!payload)
        return;

    ++m_count;

    const int c0 = cellIndexOf(box.x(), m_cell);
    const int c1 = cellIndexOf(box.x() + box.width(), m_cell);
    const int r0 = cellIndexOf(box.y(), m_cell);
    const int r1 = cellIndexOf(box.y() + box.height(), m_cell);

    const long long spanX = (long long)c1 - c0 + 1;
    const long long spanY = (long long)r1 - r0 + 1;
    if (spanX * spanY > (long long)kMaxCellsPerItem) {
        m_large.push_back(payload);     // 巨型对象: 不进格子, 每次查询兜底附加
        return;
    }

    for (int r = r0; r <= r1; ++r) {
        for (int c = c0; c <= c1; ++c) {
            m_cells[keyOf(c, r)].items.push_back(payload);
        }
    }
}

void JZSpatialIndex::query(const JZRectF& area, std::vector<const void*>& out) const
{
    out.clear();
    if (m_count == 0)
        return;

    if (++m_queryId == 0) {             // 回绕: 旧 id 全部作废
        m_stamp.clear();
        m_queryId = 1;
    }
    const uint64_t qid = m_queryId;

    for (const void* p : m_large) {
        auto it = m_stamp.find(p);
        if (it != m_stamp.end() && it->second == qid)
            continue;
        m_stamp[p] = qid;
        out.push_back(p);
    }

    const int c0 = cellIndexOf(area.x(), m_cell);
    const int c1 = cellIndexOf(area.x() + area.width(), m_cell);
    const int r0 = cellIndexOf(area.y(), m_cell);
    const int r1 = cellIndexOf(area.y() + area.height(), m_cell);

    for (int r = r0; r <= r1; ++r) {
        for (int c = c0; c <= c1; ++c) {
            auto cell = m_cells.find(keyOf(c, r));
            if (cell == m_cells.end())
                continue;
            for (const void* p : cell->second.items) {
                auto st = m_stamp.find(p);
                if (st != m_stamp.end()) {
                    if (st->second == qid)
                        continue;
                    st->second = qid;
                } else {
                    m_stamp.emplace(p, qid);
                }
                out.push_back(p);
            }
        }
    }
}

void JZSpatialIndex::forEachCell(const std::function<void(const JZRectF&)>& f) const
{
    if (!f)
        return;
    for (const auto& it : m_cells) {
        const int cx = (int)(uint32_t)(it.first >> 32);
        const int cy = (int)(uint32_t)(it.first & 0xFFFFFFFFu);
        f(JZRectF(cx * m_cell, cy * m_cell, m_cell, m_cell));
    }
}
