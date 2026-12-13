#ifndef JZ_PIXMAP_INTERNAL_H_
#define JZ_PIXMAP_INTERNAL_H_
#include <cstdint>
#include <vector>

#include "JZPixmap.h"

// ==================== JZPixmap 的**平台实现边界** (内部头, 不是对外 API) ====================
// 只有 windows/ android/ browser/ 下的 JZPixmap*.cpp 与**同平台**的渲染后端 include 它。
// 对外(JZPixmap.h)完全不提像素格式; 想知道"像素长什么样"只能走这里, 而这里每个平台一份。
//
// 三个平台实现(windows/JZPixmapWin32.cpp、android/JZPixmapAndroid.cpp、
// browser/JZPixmapBrowser.cpp)各自定义 JZPixmapData::Impl 并实现下面这些静态成员:
//   · 原生布局: 同一份"预乘 32bpp"(小端内存 B,G,R,A) —— Win32 的 32bppPARGB、
//     Android 的 ARGB_8888(预乘) 都是这个逐字节相同; 浏览器上传前要转回非预乘 RGBA。
struct JZPixmapAccess
{
    // 平台布局的像素 (stride = width()*4); 空 pixmap 返回 nullptr
    static const uint8_t* pixels(const JZPixmapData* data);
    // 内容版本号: 引用外部帧缓冲时由后端每帧 bump, 纹理缓存据此判断要不要重传
    static uint64_t revision(const JZPixmapData* data);
    static void bumpRevision(JZPixmapData* data);

    // 平台布局 -> RGBA8888(非预乘): 各后端上传纹理 / JZPixmap::toImage 共用
    static std::vector<uint8_t> toRgba(const JZPixmapData* data);

    // 由平台布局的缓冲构造 / 零拷贝引用
    static JZPixmap fromPacked(int w, int h, std::vector<uint8_t>&& packed);
    static JZPixmap wrapPacked(int w, int h, const uint8_t* packed);
};

// ---- 三个平台共用的像素搬运 (JZPixmapInternal.cpp, 避免各平台各写一遍再漂移) ----
// RGBA8888(非预乘, 字节序 R,G,B,A) -> 预乘 BGRA(内存 B,G,R,A)
std::vector<uint8_t> jzPixmapPackedFromRgba(const uint8_t* rgba, int w, int h);
// 预乘 BGRA -> RGBA8888(非预乘)
std::vector<uint8_t> jzPixmapPackedToRgba(const uint8_t* packed, int w, int h);

#endif // JZ_PIXMAP_INTERNAL_H_
