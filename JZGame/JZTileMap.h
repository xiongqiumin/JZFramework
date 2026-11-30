#ifndef JZ_GAME_TILEMAP_H_
#define JZ_GAME_TILEMAP_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZBody.h"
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
// 两种六边形朝向都支持:
//   HexFlat  平顶/"横着的" (上下是平边, 左右是尖角, 常见于策略/棋盘游戏);
//   HexPointy 尖顶/"竖着的" (上下是尖角, 左右是平边)。
//   数据仍用 offset 坐标 (col,row) 存, 内部按 axial 做邻居换算。
//   tileW/tileH 是六边形的**外接矩形**: 尖顶 = 宽对边距/高角距, 平顶反过来。
//   尖顶行距 = 0.75*tileH, 平顶列距 = 0.75*tileW; 奇/偶行(尖顶)或列(平顶)
//   错开半格, 由 HexOffset 指定。
//   图集每格需自己在四角留透明 (六边形形状), 相邻外接矩形会互相覆盖。
// ============================================================================
class JZGAME_API JZTileMap
{
public:
    // Iso = 45° 俯视 (等距菱形): 素材本身就是菱形, 引擎只做排列, 不做旋转/缩放。
    enum class Grid { Rect, HexPointy, HexFlat, Iso };
    // Odd = 奇数行(尖顶)/列(平顶)右移/下移半格; Even = 偶数行/列。
    enum class HexOffset { Odd, Even };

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
    void setGrid(Grid grid, HexOffset offset = HexOffset::Odd);
    Grid grid() const { return m_grid; }
    HexOffset hexOffset() const { return m_hexOffset; }
    bool isHex() const { return m_grid == Grid::HexPointy || m_grid == Grid::HexFlat; }
    bool isIso() const { return m_grid == Grid::Iso; }

    // 格子在世界坐标里的 AABB (六边形 = 外接矩形)。
    JZBody tileBody(int col, int row) const;
    void tileCenter(int col, int row, double& cx, double& cy) const;
    // 世界/场景坐标 -> 格子。六边形用点在多边形内做精确判定 (不落在该格返回 false)。
    // (场景坐标 == 世界坐标, 可直接喂 JZSceneMouseEvent::scenePos)
    bool cellAtWorld(double x, double y, int& col, int& row) const;
    bool cellAtWorld(const JZPoint& world, int& col, int& row) const
    {
        return cellAtWorld(world.x(), world.y(), col, row);
    }
    // 格子中心的世界坐标 (tileCenter 的返回值版本)
    JZPoint cellCenter(int col, int row) const;

    // 存储下标 (行优先: row * columns + col) 与命中判定。
    // 注意这是**数据下标**, 不是六边形的 axial (q,r) 编号 —— 后者见 hexToAxial (q 可为负)。
    bool containsCell(int col, int row) const
    {
        return col >= 0 && row >= 0 && col < m_cols && row < m_rows;
    }
    int cellIndex(int col, int row) const
    {
        return containsCell(col, row) ? row * m_cols + col : -1;
    }
    // 仅 Rect 网格有意义 (按单轴直接换算); 六边形请用 cellAtWorld。
    int columnAtWorld(double x) const;
    int rowAtWorld(double y) const;

    // 六边形 axial 互转与邻居。dir 0..5 对应 axial 增量
    // (1,0),(1,-1),(0,-1),(-1,0),(-1,1),(0,1)。非六边形网格不改输出。
    void hexToAxial(int col, int row, int& q, int& r) const;
    void hexFromAxial(int q, int r, int& col, int& row) const;
    void hexNeighbor(int col, int row, int dir, int& nc, int& nr) const;
    // 六边形 6 个顶点 (世界坐标, 顺时针), 供调用方画选中框/调试网格。
    void hexVertices(int col, int row, double v[6][2]) const;
    // 菱形 (Iso) 4 个顶点 (上/右/下/左, 世界坐标), 用途同上。
    void diamondVertices(int col, int row, double v[4][2]) const;

    // ---- 邻接掩码 (autotile 用) ----
    // 与 (col,row) **同 tile id** 的邻居位; 不同 id 记 0。空格 (id<0) 恒返回 0。
    // 越界怎么算由 outOfBoundsSame 决定:
    //   false (默认) = 越界算"不同地形" -> 地图边缘描一圈边界 (断崖/沙滩);
    //   true         = 越界算"同一地形" (边缘重复/clamp) -> 海外面还是海, 草地外面还是草。
    // 位序固定 (与 JZTileAutoTiler 的表一致):
    //   Rect 4 邻: bit0=N(0,-1) 1=E(1,0) 2=S(0,1) 3=W(-1,0)
    //   Rect 8 邻: bit0=N 1=NE 2=E 3=SE 4=S 5=SW 6=W 7=NW
    //   Hex     : bit d = hexNeighbor(dir=d), dir 顺序见上 (1,0)(1,-1)(0,-1)(-1,0)(-1,1)(0,1)
    int sameNeighborMask(int col, int row, bool eightNeighbor = false,
                         bool outOfBoundsSame = false) const;

    // 绘制可见部分 (view 为世界坐标; 调用前 painter 已施加相机变换)。
    void draw(JZPainter* painter, const JZBody& view) const;

    // 与 area 重叠的实心砖块回调 f(const JZBody&, int id)。
    // 六边形会在 AABB 粗筛后做一次精确的多边形重叠判定, 不会误报外接矩形四角。
    template <class F>
    void forEachSolid(const JZBody& area, F&& f) const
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
                const JZBody b = tileBody(c, r);
                if (!b.intersects(area))   // 范围只是粗筛, 必须再做一次真重叠
                    continue;
                if (isHex() && !hexOverlaps(c, r, area))
                    continue;
                if (m_grid == Grid::Iso && !diamondOverlaps(c, r, area))
                    continue;
                f(b, id);
            }
        }
    }

private:
    // area 覆盖的格子索引范围 (已夹到图内); 六边形按错开后的外接矩形放宽。
    void queryCells(const JZBody& area, int& c0, int& c1, int& r0, int& r1) const;
    bool shifted(int index) const;   // 行(尖顶)/列(平顶)是否错开半格
    void hexCenter(int col, int row, double& cx, double& cy) const;
    bool hexContains(int col, int row, double x, double y) const;
    bool hexOverlaps(int col, int row, const JZBody& area) const;
    // Iso: 菱形中心 = ((c-r)*tw/2 + tw/2, (c+r)*th/2 + th/2), (0,0) 的 AABB 落在原点。
    void isoCenter(int col, int row, double& cx, double& cy) const;
    bool diamondOverlaps(int col, int row, const JZBody& area) const;
    static int floorDiv2(int n) { return n >= 0 ? n / 2 : -((-n + 1) / 2); }
    static int ceilDiv2(int n) { return -floorDiv2(-n); }

    JZTileset m_tileset;
    Grid m_grid = Grid::Rect;
    HexOffset m_hexOffset = HexOffset::Odd;
    int m_cols = 0;
    int m_rows = 0;
    std::vector<int> m_tiles;
    std::vector<bool> m_solid;   // 按 tile id 索引
};

#endif // !JZ_GAME_TILEMAP_H_
