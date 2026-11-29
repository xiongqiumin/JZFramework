#ifndef JZ_GAME_TILEMAP_H_
#define JZ_GAME_TILEMAP_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZBody.h"
#include "JZPixmap.h"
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
// ============================================================================
class JZGAME_API JZTileMap
{
public:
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

    // 格子在世界坐标里的 AABB。
    JZBody tileBody(int col, int row) const;
    int columnAtWorld(double x) const;
    int rowAtWorld(double y) const;

    // 绘制可见部分 (view 为世界坐标; 调用前 painter 已施加相机变换)。
    void draw(JZPainter* painter, const JZBody& view) const;

    // 与 area 重叠的实心砖块回调 f(const JZBody&, int id)。
    template <class F>
    void forEachSolid(const JZBody& area, F&& f) const
    {
        if (isEmpty())
            return;
        const int tw = m_tileset.tileWidth();
        const int th = m_tileset.tileHeight();
        int c0 = (int)std::floor(area.x / tw) - 1;
        int c1 = (int)std::ceil((area.x + area.w) / tw) + 1;
        int r0 = (int)std::floor(area.y / th) - 1;
        int r1 = (int)std::ceil((area.y + area.h) / th) + 1;
        c0 = std::max(0, c0); r0 = std::max(0, r0);
        c1 = std::min(m_cols - 1, c1); r1 = std::min(m_rows - 1, r1);
        for (int r = r0; r <= r1; r++) {
            for (int c = c0; c <= c1; c++) {
                const int id = tileAt(c, r);
                if (id < 0 || !isSolidId(id))
                    continue;
                const JZBody b(c * tw, r * th, tw, th);
                if (b.intersects(area))   // 范围只是粗筛, 必须再做一次真重叠
                    f(b, id);
            }
        }
    }

private:
    JZTileset m_tileset;
    int m_cols = 0;
    int m_rows = 0;
    std::vector<int> m_tiles;
    std::vector<bool> m_solid;   // 按 tile id 索引
};

#endif // !JZ_GAME_TILEMAP_H_
