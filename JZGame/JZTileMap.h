#ifndef JZ_GAME_TILEMAP_H_
#define JZ_GAME_TILEMAP_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZRectF.h"
#include "JZPixmap.h"
#include "JZPoint.h"
#include "JZRect.h"

#include <algorithm>
#include <cmath>
#include <vector>

class JZPainter;

// ============================================================================
// JZTileset: 等宽等高的图集, id 按行优先 (0 在左上角)。
// 只负责"id -> 图集源矩形", 不含任何玩法语义 (是否实心由 JZTileMap 管)。
// ============================================================================
class JZGAME_API JZTileset
{
public:
    JZTileset() = default;
    JZTileset(const JZPixmap& atlas, int tileW, int tileH)
        : m_atlas(atlas), m_tw(tileW), m_th(tileH) {}

    bool isEmpty() const { return m_atlas.isNull() || m_tw <= 0 || m_th <= 0; }
    const JZPixmap& atlas() const { return m_atlas; }
    int tileWidth() const { return m_tw; }
    int tileHeight() const { return m_th; }
    int columns() const { return isEmpty() ? 0 : m_atlas.width() / m_tw; }
    int rows() const { return isEmpty() ? 0 : m_atlas.height() / m_th; }
    int count() const { return columns() * rows(); }

    // id 越界返回空矩形 (调用方据此跳过绘制)。
    JZRect tileRect(int id) const;

private:
    JZPixmap m_atlas;
    int m_tw = 0;
    int m_th = 0;
};

// ============================================================================
// JZTileMap: 一层瓦片 + 每类瓦片的实心标记。
//
// 定位: 通用 2D 关卡底座 —— 只管"网格数据 -> 绘制 + AABB 查询", 不解释
// 砖块玩法 (问号块/管道/机关由玩法层自己按 id 分支)。坐标单位与 tileWidth/Height 一致。
// id < 0 = 空格。绘制只遍历 view 覆盖的格子, 不画屏幕外瓦片。
//
// 网格形状 (Grid): Rect 是默认值, 老调用方无需改动。
//   Iso      45° 俯视: 一格一个菱形 (tileW 宽, tileH 高, 2:1 时 tileH = tileW/2)。
//            素材直接是菱形 PNG (四角透明), 引擎只算位置: 中心 = ((c-r)*w/2, (c+r)*h/2);
//            draw() 按 c+r (屏幕纵深) 从后往前画, 否则相邻菱形会互相覆盖。
//
// 六边形已拆到 JZHexMap: 那里用标准 axial(q,r) 存储, 不再在本类里混 offset 兼容。
// ============================================================================
class JZGAME_API JZTileMap
{
public:
    // Iso = 45° 俯视 (等距菱形): 素材本身就是菱形, 引擎只做排列, 不做旋转/缩放。
    enum class Grid { Rect, Iso };

    void setTileset(const JZTileset& ts);
    const JZTileset& tileset() const { return m_tileset; }

    void setTiles(int cols, int rows, std::vector<int> tiles);
    void clear();
    int columns() const { return m_cols; }
    int rows() const { return m_rows; }
    int tileCount() const { return m_cols * m_rows; }
    bool isEmpty() const { return m_tileset.isEmpty() || m_tiles.empty(); }

    int tileAt(int col, int row) const;
    void setTile(int col, int row, int id);

    // 实心标记: 默认所有 id>=0 的瓦片都实心; setSolid(id,false) 可解除。
    bool isSolidId(int id) const;
    void setSolid(int id, bool solid);

    // ---- 网格形状 ----
    void setGrid(Grid grid) { m_grid = grid; }
    Grid grid() const { return m_grid; }
    bool isIso() const { return m_grid == Grid::Iso; }

    // 格子在世界坐标里的 AABB。
    JZRectF tileBody(int col, int row) const;
    void tileCenter(int col, int row, double& cx, double& cy) const;
    // 世界/场景坐标 -> 格子。Iso 也按外接矩形换算。
    // (场景坐标 == 世界坐标, 可直接喂 JZSceneMouseEvent::scenePos)
    bool cellAtWorld(double x, double y, int& col, int& row) const;
    bool cellAtWorld(const JZPoint& world, int& col, int& row) const
    {
        return cellAtWorld(world.x(), world.y(), col, row);
    }
    // 格子中心的世界坐标 (tileCenter 的返回值版本)
    JZPoint cellCenter(int col, int row) const;

    // 存储下标 (行优先: row * columns + col) 与命中判定。
    bool containsCell(int col, int row) const
    {
        return col >= 0 && row >= 0 && col < m_cols && row < m_rows;
    }
    int cellIndex(int col, int row) const
    {
        return containsCell(col, row) ? row * m_cols + col : -1;
    }
    // 仅 Rect 网格有意义 (按单轴直接换算)。
    int columnAtWorld(double x) const;
    int rowAtWorld(double y) const;

    // 菱形 (Iso) 4 个顶点 (上/右/下/左, 世界坐标), 用于选中框/调试网格。
    void diamondVertices(int col, int row, double v[4][2]) const;

    // 绘制可见部分 (view 为世界坐标; 调用前 painter 已施加相机变换)。
    void draw(JZPainter* painter, const JZRectF& view) const;

    // 与 area 重叠的实心砖块回调 f(const JZRectF&, int id)。
    template <class F>
    void forEachSolid(const JZRectF& area, F&& f) const
    {
        if (isEmpty())
            return;
        int c0, c1, r0, r1;
        queryCells(area, c0, c1, r0, r1);
        for (int r = r0; r <= r1; r++) {
            for (int c = c0; c <= c1; c++) {
                const int id = tileAt(c, r);
                if (id < 0 || !isSolidId(id))
                    continue;
                const JZRectF b = tileBody(c, r);
                if (!b.intersects(area))   // 范围只是粗筛, 必须再做一次真重叠
                    continue;
                if (m_grid == Grid::Iso && !diamondOverlaps(c, r, area))
                    continue;
                f(b, id);
            }
        }
    }

private:
    // area 覆盖的格子索引范围 (已夹到图内)。
    void queryCells(const JZRectF& area, int& c0, int& c1, int& r0, int& r1) const;
    // Iso: 菱形中心 = ((c-r)*tw/2 + tw/2, (c+r)*th/2 + th/2), (0,0) 的 AABB 落在原点。
    void isoCenter(int col, int row, double& cx, double& cy) const;
    bool diamondOverlaps(int col, int row, const JZRectF& area) const;

    JZTileset m_tileset;
    Grid m_grid = Grid::Rect;
    int m_cols = 0;
    int m_rows = 0;
    std::vector<int> m_tiles;
    std::vector<bool> m_solid;   // 按 tile id 索引
};

#endif // !JZ_GAME_TILEMAP_H_
