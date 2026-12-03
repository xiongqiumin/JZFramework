#ifndef JZ_GAME_SPATIAL_INDEX_H_
#define JZ_GAME_SPATIAL_INDEX_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZRectF.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

// ============================================================================
// JZSpatialIndex: 均匀格子宽相 (uniform grid broadphase)。
//
// 用途: 把"每次查询都扫全表"的 O(n) 降成 O(命中格子里的对象数)。
// payload 是**调用方的裸指针** (JZSprite* / JZPhysicsBody*), 索引不拥有对象:
//   * 对象销毁/移动后必须 clear() 或重建;
//   * 查询只给候选, 精确判定仍由调用方做 (可能多报, 不会漏报)。
//
// 同一 payload 可以 insert 多次 (不同位置/不同帧), 但一次 query 对同一 payload
// 只返回一次。
//
// 覆盖格数超过 kMaxCellsPerItem 的对象 (超大地图/超长线段) 会进 "large" 列表,
// 每次 query 无条件附加 —— 防止一个巨型对象把索引撑成上万个格子。
// ============================================================================
class JZGAME_API JZSpatialIndex
{
public:
    static const int kMaxCellsPerItem = 256;

    // 清空内容, 但保留格子尺寸。
    void clear();

    // 格子边长 (世界单位)。改尺寸会清空已插入的内容 (旧键全部失效)。
    void setCellSize(double size);
    double cellSize() const { return m_cell; }

    void insert(const void* payload, const JZRectF& box);

    // 插入次数 (不是去重后的对象数; 同一对象插两次算 2)。
    size_t payloadCount() const { return m_count; }
    // 非空格子数 (调试/统计)。
    size_t cellCount() const { return m_cells.size(); }
    // large 列表里的对象数。
    size_t largeCount() const { return m_large.size(); }

    // 与 area 重叠的候选 (会先 clear out)。同一 payload 只出现一次。
    void query(const JZRectF& area, std::vector<const void*>& out) const;

    // 遍历所有非空格子的世界矩形 (调试绘制)。
    void forEachCell(const std::function<void(const JZRectF&)>& f) const;

private:
    using Key = uint64_t;
    struct Bucket
    {
        std::vector<const void*> items;
    };

    static int cellIndexOf(double v, double cell)
    {
        return (int)std::floor(v / cell);
    }
    static Key keyOf(int cx, int cy)
    {
        return ((Key)(uint32_t)cx << 32) | (Key)(uint32_t)cy;
    }

    double m_cell = 64.0;
    size_t m_count = 0;
    std::unordered_map<Key, Bucket> m_cells;
    std::vector<const void*> m_large;

    // 查询去重: query 自增 id, payload -> 见过的 id。mutable = 查询不改变逻辑状态。
    mutable std::unordered_map<const void*, uint64_t> m_stamp;
    mutable uint64_t m_queryId = 0;
};

#endif // !JZ_GAME_SPATIAL_INDEX_H_
