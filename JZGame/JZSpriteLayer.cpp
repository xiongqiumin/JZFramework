#include "JZSpriteLayer.h"
#include "JZPainter.h"

#include <algorithm>

void JZSpriteLayer::removeAt(size_t index)
{
    if (index < m_sprites.size()) {
        m_sprites.erase(m_sprites.begin() + (std::ptrdiff_t)index);
        m_indexDirty = true;
    }
}

void JZSpriteLayer::clear()
{
    m_sprites.clear();
    m_index.clear();
    m_indexDirty = true;
}

void JZSpriteLayer::setIndexCellSize(double size)
{
    m_index.setCellSize(size);
    m_indexDirty = true;
}

void JZSpriteLayer::rebuildIndex() const
{
    m_index.clear();
    for (const auto& s : m_sprites) {
        if (!s->visible || s->alpha <= 0.0)
            continue;
        m_index.insert(s.get(), s->body());
    }
    m_indexDirty = false;
}

void JZSpriteLayer::syncIndex() const
{
    if (m_indexDirty)
        rebuildIndex();
}

size_t JZSpriteLayer::queryIndex(const JZRectF& area, std::vector<const JZSprite*>& out) const
{
    out.clear();
    if (m_sprites.empty())
        return 0;

    syncIndex();

    m_index.query(area, m_indexHits);
    const JZShape2D shape = JZShape2D::rect(area);
    for (const void* p : m_indexHits) {
        const JZSprite* s = static_cast<const JZSprite*>(p);
        if (!s->visible || s->alpha <= 0.0)
            continue;
        const JZShape2D sh = s->shapeWorld();
        if (!sh.intersects(shape))
            continue;
        out.push_back(s);
    }
    return out.size();
}

void JZSpriteLayer::draw(JZPainter* painter) const
{
    if (!painter)
        return;

    m_drawList.clear();
    for (const auto& s : m_sprites) {
        if (s->visible && s->alpha > 0.0)
            m_drawList.push_back(s.get());
    }
    // z 稳定排序: 同 z 保持加入顺序 (后加者画在上层)
    std::stable_sort(m_drawList.begin(), m_drawList.end(),
        [](const JZSprite* a, const JZSprite* b) { return a->z < b->z; });
    for (const JZSprite* s : m_drawList)
        s->draw(painter);
}

void JZSpriteLayer::drawVisible(JZPainter* painter, const JZRectF& view) const
{
    if (!painter)
        return;

    m_drawList.clear();
    for (const auto& s : m_sprites) {
        if (!s->visible || s->alpha <= 0.0)
            continue;
        if (!s->body().intersects(view))
            continue;
        m_drawList.push_back(s.get());
    }
    std::stable_sort(m_drawList.begin(), m_drawList.end(),
        [](const JZSprite* a, const JZSprite* b) { return a->z < b->z; });
    for (const JZSprite* s : m_drawList)
        s->draw(painter);
}

size_t JZSpriteLayer::countVisible(const JZRectF& view) const
{
    size_t n = 0;
    for (const auto& s : m_sprites) {
        if (!s->visible || s->alpha <= 0.0)
            continue;
        if (s->body().intersects(view))
            ++n;
    }
    return n;
}
