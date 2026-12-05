#ifndef JZ_GAME_HEX_MAP_H_
#define JZ_GAME_HEX_MAP_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZTileMap.h"   // JZTileset
#include "JZPointF.h"
#include "JZRectF.h"
#include "JZResult.h"

#include <functional>
#include <vector>

class JZPainter;

// ============================================================================
// JZHexMap: 六边形瓦片地图。
//
// 与 JZTileMap 分开定义: Rect/Iso 用 (col,row) 矩形数组, hex 用标准 axial(q,r)。
// 存储边界是 axial 矩形 [qMin,qMax] x [rMin,rMax], q/r 可以为负; 每个存储单元都有效。
// 朝向只有 Pointy/Flat, 不再保留 offset(Odd/Even) —— 那是旧版为贴合矩形数组做的兼容层。
//
// 约定:
//   tw/th 是六边形外接矩形的宽高 (Pointy: tw=sqrt(3)*size, th=2*size;
//   Flat: tw=2*size, th=sqrt(3)*size)。(q=0,r=0) 的外接矩形左上角落在世界原点。
//   axial 邻居固定增量: (1,0),(1,-1),(0,-1),(-1,0),(-1,1),(0,1)。
// ============================================================================
class JZGAME_API JZHexMap
{
public:
    enum class Orientation { Pointy, Flat };
    using Cell = std::pair<int, int>;   // (q,r)

    void setTileset(const JZTileset& ts) { m_tileset = ts; syncSolid(); }
    const JZTileset& tileset() const { return m_tileset; }

    void setOrientation(Orientation o) { m_orientation = o; }
    Orientation orientation() const { return m_orientation; }

    // 含两端边界; tiles 按 r 行优先、每行 q 从 qMin 到 qMax 排列。
    void setTiles(int qMin, int rMin, int qMax, int rMax, std::vector<int> tiles);
    void clear();

    int qMin() const { return m_qMin; }
    int qMax() const { return m_qMax; }
    int rMin() const { return m_rMin; }
    int rMax() const { return m_rMax; }
    int qCount() const { return m_qMax - m_qMin + 1; }
    int rCount() const { return m_rMax - m_rMin + 1; }
    int cellCount() const { return (m_qMax >= m_qMin && m_rMax >= m_rMin) ? qCount() * rCount() : 0; }
    bool isEmpty() const { return m_tileset.isEmpty() || m_tiles.empty(); }

    bool containsCell(int q, int r) const
    {
        return q >= m_qMin && q <= m_qMax && r >= m_rMin && r <= m_rMax;
    }
    int cellIndex(int q, int r) const
    {
        return containsCell(q, r) ? (r - m_rMin) * qCount() + (q - m_qMin) : -1;
    }
    Cell cellFromIndex(int index) const
    {
        if (index < 0 || index >= cellCount())
            return Cell(0, 0);
        const int qr = index / qCount();
        const int qq = index % qCount();
        return Cell(m_qMin + qq, m_rMin + qr);
    }

    int tileAt(int q, int r) const;
    void setTile(int q, int r, int id);

    bool isSolidId(int id) const;
    void setSolid(int id, bool solid);

    JZRectF tileBody(int q, int r) const;
    JZPointF tileCenter(int q, int r) const;
    JZPointF cellCenter(int q, int r) const { return tileCenter(q, r); }

    // 精确落在某个 hex 内时返回整数 axial 格; 否则 Error。
    JZResult<JZPointF> cellAtWorld(double x, double y) const;
    JZResult<JZPointF> cellAtWorld(const JZPointF& world) const
    {
        return cellAtWorld(world.x(), world.y());
    }
    // 连续 axial 坐标 (不取整), 用于插值/移动。
    JZResult<JZPointF> axialAtWorld(double x, double y) const;
    JZPointF worldFromAxial(const JZPointF& axial) const;

    static void neighbor(int q, int r, int dir, int& nq, int& nr);
    static double distance(int q1, int r1, int q2, int r2);
    static JZPointF cubeRound(double qf, double rf);

    // 六边形 6 个顶点 (世界坐标, 顺时针), 供选中框/调试网格使用。
    void hexVertices(int q, int r, double v[6][2]) const;

    void draw(JZPainter* painter, const JZRectF& view) const;

    // 与 area 重叠的实心 hex 回调 f(const JZRectF& aabb, int id)。
    template <class F>
    void forEachSolid(const JZRectF& area, F&& f) const
    {
        if (isEmpty())
            return;
        for (int r = m_rMin; r <= m_rMax; ++r) {
            for (int q = m_qMin; q <= m_qMax; ++q) {
                const int id = tileAt(q, r);
                if (id < 0 || !isSolidId(id))
                    continue;
                const JZRectF b = tileBody(q, r);
                if (!b.intersects(area) || !hexOverlaps(q, r, area))
                    continue;
                f(b, id);
            }
        }
    }

private:
    void syncSolid();
    bool hexContains(int q, int r, double x, double y) const;
    bool hexOverlaps(int q, int r, const JZRectF& area) const;

    JZTileset m_tileset;
    Orientation m_orientation = Orientation::Pointy;
    int m_qMin = 0, m_qMax = -1;
    int m_rMin = 0, m_rMax = -1;
    std::vector<int> m_tiles;
    std::vector<bool> m_solid;
};

#endif // JZ_GAME_HEX_MAP_H_
