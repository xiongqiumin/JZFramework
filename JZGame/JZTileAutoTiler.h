#ifndef JZ_GAME_TILE_AUTOTILER_H_
#define JZ_GAME_TILE_AUTOTILER_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZTileMap.h"

#include <vector>

// ============================================================================
// JZTileAutoTiler: 邻接自动选砖 (autotile) —— 语义图 -> 渲染 tile id。
//
// 分工 (与 Unity RuleTile / Tiled terrain / Godot terrain 一致):
//   * 语义层: 一张 JZTileMap 或 vector<int>, 每个格子只记"是什么" (草/水/路/城);
//   * 渲染层: 另一张 JZTileMap, 由本类按**邻居掩码**查表决定画哪块砖;
//   * 一个地形一个 tiler (setTerrainId), 输出一层; 多层地形叠几张渲染层即可。
//
// 三种掩码模式:
//   Four  (Rect 4 邻, 16 case) —— 道路的直/弯/丁字/十字/端点
//   Eight (Rect 8 邻, 256 case, cornerMerge 后归并到 47 blob) —— 区域过渡 (草/水/沙)
//   Hex   (六边形 6 邻, 64 case) —— 战棋/率土六边形地图
//
// 位序表 (与 JZTileMap::sameNeighborMask 一致):
//   Four : bit0=N 1=E 2=S 3=W
//   Eight: bit0=N 1=NE 2=E 3=SE 4=S 5=SW 6=W 7=NW
//   Hex  : bit d = hexNeighbor(dir=d)
// table[mask] 就是该掩码对应的 tile id; 表里 -1 (或表太短) 时用 fallback。
//
// 用法:
//   JZTileMap terrain;                  // 语义图, 已 setTiles(...)
//   JZTileAutoTiler road;
//   road.setTerrainId(5);               // 语义 id 5 = 道路
//   road.setNeighbors(JZTileAutoTiler::Neighbors::Four);
//   road.setTable(roadTiles16);         // 16 项 (美术按位序画)
//   road.setFallback(0);                // 未定义组合退到"普通路"
//   road.apply(terrain, renderMap);     // renderMap 自己 setTileset / setGrid
// ============================================================================
class JZGAME_API JZTileAutoTiler
{
public:
    enum class Neighbors { Four, Eight, Hex };

    void setTerrainId(int id) { m_terrainId = id; }   // 只处理语义图里 == 它的格子
    int terrainId() const { return m_terrainId; }

    // 非本 terrain 的格子写什么 (默认 -1 = 该层透明, 交给别的地形层)。
    void setOtherTile(int id) { m_otherTile = id; }
    int otherTile() const { return m_otherTile; }

    // Hex 模式下按 terrain.isHex() 走 6 邻 (terrain 不是六边形时自动退回 4 邻)。
    void setNeighbors(Neighbors n) { m_neighbors = n; }
    Neighbors neighbors() const { return m_neighbors; }

    // 仅 8 邻有效: 斜角只有在两条相邻边都连通时才算, 任一条边断就清掉该角位
    // (47-blob 语义, 美术只需画 47 张; 与 blob47Index 的合法性判定同一条规则)。
    void setCornerMerge(bool on) { m_cornerMerge = on; }
    bool cornerMerge() const { return m_cornerMerge; }

    // ---- 地图外(越界)怎么算 ----
    //   Same      越界算同一地形 -> 边缘不描边: 海外面还是海, 草地外面还是草。
    //             (= 边缘重复/clamp 补全, 2D 游戏里最常见的做法)
    //   Different 越界算不同地形 -> 地图四周描一圈边界 (断崖/沙滩/围墙)。
    // 另外两种常见策略没有做成开关, 需要的话在生成侧处理更合适:
    //   Wrap   环绕 (左右/上下相接) —— 在取邻居时对坐标取模即可, 属地图数据层面;
    //   Band   显式铺一圈边框地形 (比如整张图最外圈强制是海) —— 生成器一行的事。
    enum class OutOfBounds { Same, Different };
    void setOutOfBounds(OutOfBounds mode) { m_oob = mode; }
    OutOfBounds outOfBounds() const { return m_oob; }

    // 长度 = 16 (Four) / 256 (Eight) / 64 (Hex); 可只填用到的项, 其余留 -1。
    void setTable(std::vector<int> tilesByMask) { m_table = std::move(tilesByMask); }
    const std::vector<int>& table() const { return m_table; }

    // 8 邻的 47-blob 紧凑表 (美术只画 47 张时用): 内部展开成 256 项。
    // 47 个编号由 blob47Index 的升序枚举决定 (合法掩码 = 角位只在其两条边都连通时为 1)。
    void setBlob47Table(const std::vector<int>& tiles47);

    // 8 邻掩码 -> 47-blob 索引 (0..46); 非法/不连续掩码返回 -1。
    static int blob47Index(int mask8);

    void setFallback(int id) { m_fallback = id; }
    int fallback() const { return m_fallback; }

    // 同质变体池: 非空时每格按 (col,row,seed) 的确定性 hash 从池里挑一张, 不看掩码,
    // 也覆盖 otherTile。用于草地这种"只有一种地貌、却有 N 张平铺贴图"的情况
    // (否则整片草地只会用同一张砖)。同一张语义图每次生成结果都一样, 不会每帧闪。
    void setVariantPool(std::vector<int> ids, unsigned seed = 0)
    {
        m_variants = std::move(ids);
        m_variantSeed = seed;
    }
    const std::vector<int>& variantPool() const { return m_variants; }

    // 该模式最多多少种掩码 (16 / 256 / 64), 便于校验表长度。
    int expectedTableSize() const
    {
        switch (m_neighbors) {
        case Neighbors::Eight: return 256;
        case Neighbors::Hex:   return 64;
        default:               return 16;
        }
    }

    // 取某格的邻居掩码 (越界策略与 cornerMerge 都已应用)。非本 terrain 的格子返回 0。
    // 掩码由本类自己按 terrain 的格子数据算 —— JZTileMap 只提供"越界即不同"的纯数据语义。
    int maskAt(const JZTileMap& terrain, int col, int row) const;

    // 掩码 -> tile id; 表里没定义就回落 fallback。
    int tileFor(int mask) const;
    // 带坐标的版本: 变体池非空时按坐标挑, 否则等价于 tileFor(mask)。
    int tileFor(int mask, int col, int row) const;

    // 生成渲染层的行优先数组 (长度 = cols*rows)。
    std::vector<int> build(const JZTileMap& terrain) const;

    // 直接写进 out (out 的 grid/tileset 由调用方先设好; 这里只写 grid 数据)。
    bool apply(const JZTileMap& terrain, JZTileMap& out) const;

private:
    int m_terrainId = 0;
    int m_otherTile = -1;
    int m_fallback = -1;
    bool m_cornerMerge = true;
    Neighbors m_neighbors = Neighbors::Four;
    OutOfBounds m_oob = OutOfBounds::Different;
    std::vector<int> m_table;
    std::vector<int> m_variants;
    unsigned m_variantSeed = 0;
};

#endif // !JZ_GAME_TILE_AUTOTILER_H_
