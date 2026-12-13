#include "JZPixmapInternal.h"

#include "JZImage.h"

// ==================== JZPixmap 的浏览器(WASM)实现 ====================
// 像素存"预乘 32bpp"(内存 B,G,R,A)。Canvas2D 贴图要的是**非预乘** RGBA(ImageData),
// 所以上传前由 JZPixmapAccess::toRgba() 转一次(见 browser/JZCanvas2DBackend 的
// textureFor(JZPixmapData*)); 不透明像素那段是纯换序。
// 将来若直接让 JZPixmapData 持有一块 ImageData, 只需换掉本文件, 对外接口不动。
//
// ⚠ 本文件是平台实现, 不是对外 API: 只有 browser/ 下的后端 include JZPixmapInternal.h。
//   与 windows/JZPixmapWin32.cpp、android/JZPixmapAndroid.cpp 是同构的三份 —— 改一份
//   请三份一起改, 或者把它改成真正的平台实现。
struct JZPixmapData::Impl
{
    std::vector<uint8_t> owned;       // 自己拥有的像素 (fromImage 转出来的)
    const uint8_t* ref = nullptr;     // 非空 = 零拷贝引用外部缓冲 (离屏帧缓冲)
    uint64_t revision = 0;            // 内容版本 (引用的那块缓冲每帧都会被重画)

    const uint8_t* pixels() const { return ref ? ref : (owned.empty() ? nullptr : owned.data()); }
};

JZPixmapData::JZPixmapData()
    : m_impl(new Impl())
{
}

JZPixmapData::~JZPixmapData() = default;

// ==================== 平台实现边界 (JZPixmapInternal.h) ====================

JZPixmap JZPixmapAccess::fromPacked(int w, int h, std::vector<uint8_t>&& packed)
{
    if (w <= 0 || h <= 0 || packed.size() != (size_t)w * h * 4)
        return JZPixmap();
    auto data = std::make_shared<JZPixmapData>();
    data->m_w = w;
    data->m_h = h;
    data->m_impl->owned = std::move(packed);
    data->m_impl->ref = nullptr;
    return JZPixmap::fromData(data);
}

JZPixmap JZPixmapAccess::wrapPacked(int w, int h, const uint8_t* packed)
{
    if (w <= 0 || h <= 0 || !packed)
        return JZPixmap();
    auto data = std::make_shared<JZPixmapData>();
    data->m_w = w;
    data->m_h = h;
    data->m_impl->owned.clear();
    data->m_impl->ref = packed;
    return JZPixmap::fromData(data);
}

const uint8_t* JZPixmapAccess::pixels(const JZPixmapData* data)
{
    return (data && data->m_impl) ? data->m_impl->pixels() : nullptr;
}

uint64_t JZPixmapAccess::revision(const JZPixmapData* data)
{
    return (data && data->m_impl) ? data->m_impl->revision : 0;
}

void JZPixmapAccess::bumpRevision(JZPixmapData* data)
{
    if (data && data->m_impl)
        ++data->m_impl->revision;
}

std::vector<uint8_t> JZPixmapAccess::toRgba(const JZPixmapData* data)
{
    const uint8_t* px = pixels(data);
    if (!px)
        return std::vector<uint8_t>();
    return jzPixmapPackedToRgba(px, data->width(), data->height());
}

// ==================== 对外入口 ====================

JZPixmap JZPixmap::fromImage(const JZImage& img)
{
    const std::shared_ptr<JZImageData> src = img.data();
    if (!src || !src->pixels() || src->width() <= 0 || src->height() <= 0)
        return JZPixmap();
    const int w = src->width();
    const int h = src->height();
    return JZPixmapAccess::fromPacked(w, h, jzPixmapPackedFromRgba(src->pixels(), w, h));
}

JZImage JZPixmap::toImage() const
{
    if (isNull())
        return JZImage();
    const std::vector<uint8_t> rgba = JZPixmapAccess::toRgba(m_data.get());
    if (rgba.empty())
        return JZImage();
    return JZImage::fromRGBA(rgba.data(), width(), height());
}
