#include "JZPixmap.h"

// 平台无关的那一半: 尺寸/空判断 + 共享 data 的包装。
// 像素怎么存、怎么转, 一律在各平台子目录的 JZPixmap*.cpp 里(见 JZPixmapInternal.h)。

bool JZPixmapData::isEmpty() const
{
    // 不完整类型也能判空指针, 所以这个不必下沉到平台实现
    return m_w <= 0 || m_h <= 0 || !m_impl;
}

bool JZPixmap::isNull() const
{
    return !m_data || m_data->isEmpty();
}

int JZPixmap::width() const
{
    return m_data ? m_data->width() : 0;
}

int JZPixmap::height() const
{
    return m_data ? m_data->height() : 0;
}

JZPixmap JZPixmap::fromData(const std::shared_ptr<JZPixmapData>& data)
{
    JZPixmap pixmap;
    if (data && !data->isEmpty())
        pixmap.m_data = data;
    return pixmap;
}
