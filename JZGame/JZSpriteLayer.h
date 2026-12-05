#ifndef JZ_SPRITE_LAYER_H_
#define JZ_SPRITE_LAYER_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZSprite.h"
#include "JZRectF.h"
#include "JZSpatialIndex.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

class JZPainter;

// ============================================================================
// JZSpriteLayer: 轻量精灵容器 ("这一帧画什么")。
//
// 原 JZScene 的绘制队列部分独立成此类: 可见性过滤 -> z 稳定排序 -> 逐个 draw,
// 外加 forEach/removeIf/forEachOverlap 热路径。不是场景、不是控件, 没有 enter/step,
// 也没有相机/循环 —— 那些归 JZGameScene。一个场景可挂多个层 (默认层 + addLayer())。
//
// ⚠ 回调里不要增删精灵: 先打标记, 循环结束后 removeIf。
// ⚠ create/adopt 之后, 之前取得的指针可能因扩容失效, 不要跨次持有。
// ============================================================================
class JZGAME_API JZSpriteLayer
{
public:
    JZSpriteLayer() = default;
    JZ_DISABLE_COPY(JZSpriteLayer)

    template <class T = JZSprite, class... A>
    T& create(A&&... a)
    {
        m_sprites.emplace_back(new T(std::forward<A>(a)...));
        m_indexDirty = true;
        return static_cast<T&>(*m_sprites.back());
    }

    void adopt(std::unique_ptr<JZSprite> s)
    {
        if (s) {
            m_sprites.push_back(std::move(s));
            m_indexDirty = true;
        }
    }

    void removeAt(size_t index);
    template <class Pred>
    void removeIf(Pred pred)
    {
        const size_t before = m_sprites.size();
        m_sprites.erase(std::remove_if(m_sprites.begin(), m_sprites.end(),
            [&pred](const std::unique_ptr<JZSprite>& s) { return pred(*s); }),
            m_sprites.end());
        if (m_sprites.size() != before)
            m_indexDirty = true;
    }
    void clear();

    size_t size() const { return m_sprites.size(); }
    bool empty() const { return m_sprites.empty(); }
    JZSprite* at(size_t i) { return m_sprites[i].get(); }
    const JZSprite* at(size_t i) const { return m_sprites[i].get(); }
    JZSprite* operator[](size_t i) { return m_sprites[i].get(); }
    const JZSprite* operator[](size_t i) const { return m_sprites[i].get(); }

    template <class F>
    void forEach(F&& f) { for (auto& s : m_sprites) f(*s); }
    template <class F>
    void forEach(F&& f) const { for (const auto& s : m_sprites) f(*s); }

    // 推进所有根精灵及其子树 (逻辑步调用, 不在 draw 里推进)。
    void advanceAnimations(double dt) { for (auto& s : m_sprites) s->advanceTree(dt); }

    void draw(JZPainter* painter) const;
    void drawVisible(JZPainter* painter, const JZRectF& view) const;
    size_t countVisible(const JZRectF& view) const;

    // 与 area 重叠的精灵 (跳过隐藏/全透明的: 死掉的子弹不该再参与碰撞判定)。
    // 两层判定: body (boundingRect) 粗筛 → shapeWorld (精确形状)。
    template <class F>
    void forEachOverlap(const JZRectF& area, F&& f)
    {
        forEachOverlap(JZShape2D::rect(area), std::forward<F>(f));
    }

    template <class F>
    void forEachOverlap(const JZShape2D& area, F&& f)
    {
        const JZRectF box = area.bounds();
        for (auto& s : m_sprites) {
            if (!s->visible || s->alpha <= 0.0)
                continue;
            const JZShape2D shape = s->shapeWorld();
            if (!shape.bounds().intersects(box))
                continue;                       // 精确形状的外接框粗筛 (hitRadius/线段可能伸出 body())
            if (!shape.intersects(area))
                continue;                       // shape 精确
            f(*s);
        }
    }

    // ---- 宽相空间索引 (opt-in) ----
    // forEachOverlap 保持"每次线性扫、结果永远正确"; 索引是给**批量查询**用的:
    //   移动完一批精灵 -> markIndexDirty() (或 refreshIndex()) -> 反复 queryIndex。
    // 结构变化 (create/adopt/removeIf/clear) 会自动置脏, 所以不会漏新增/删除。
    // ⚠ 只改 x/y 不会自动置脏 (公共字段无法拦截): 移动后必须自己 markIndexDirty()。
    void markIndexDirty() { m_indexDirty = true; }
    bool indexDirty() const { return m_indexDirty; }
    void setIndexCellSize(double size);
    double indexCellSize() const { return m_index.cellSize(); }
    // 脏了才重建。
    void syncIndex() const;
    // 无条件重建 (移动后想立刻查就用它)。
    void rebuildIndex() const;
    void refreshIndex()
    {
        m_indexDirty = true;
        syncIndex();
    }
    // 与 forEachOverlap 同语义的候选查询 (仍是精确形状过滤), 结果 drop 进 out。
    size_t queryIndex(const JZRectF& area, std::vector<const JZSprite*>& out) const;
    size_t indexCellCount() const { return m_index.cellCount(); }

private:
    std::vector<std::unique_ptr<JZSprite>> m_sprites;
    mutable std::vector<const JZSprite*> m_drawList;

    mutable JZSpatialIndex m_index;
    mutable bool m_indexDirty = true;
    mutable std::vector<const void*> m_indexHits;
};

#endif // !JZ_SPRITE_LAYER_H_
