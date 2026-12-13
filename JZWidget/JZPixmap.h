#ifndef JZ_PIXMAP_H_
#define JZ_PIXMAP_H_
#include "JZGlobal.h"

#include <memory>

class JZImage;
struct JZPixmapAccess;   // 平台实现边界, 见 JZPixmapInternal.h(内部头, 不对外)

// ==================== JZPixmap: 显示用位图 (对齐 Qt 的 QImage -> QPixmap) ====================
// JZImage 是"工程像素数据"(RGBA8888, 格式无关); JZPixmap 是"已经按**当前平台的原生布局**
// 转好、可以直接贴"的显示用位图 —— 转换只在 JZPixmap::fromImage() 做一次, 之后每次绘制
// 零转换 (Windows 的 D2D 直接拿它建位图, Android 直接交给 Canvas)。
//
// ⚠ 对外**只读**: 这里不承诺任何像素布局, 也没有"改像素"的入口 ——
//   · 想改像素: 改 JZImage 后重新 fromImage;
//   · 想拿像素 (截图/比较/保存/喂编码器): JZPixmap::toImage()。
//   平台真正的布局 (PARGB / ARGB_8888 / ImageData)、版本号、外部缓冲引用这些细节都在
//   JZWidget/{windows,android,browser}/JZPixmap*.cpp 里, 不属于对外 API。
//
// 用法: 同一张图要反复画 (图标/缩略图/全屏底图) 就先转成 JZPixmap 并持有, 绘制时
// JZPainter::drawPixmap(); 只画一两次的直接 drawImage(JZImage) 即可(后端自己缓存)。
class JZFRAMEWORK_API JZPixmapData
{
public:
    JZPixmapData();
    ~JZPixmapData();
    JZPixmapData(const JZPixmapData&) = delete;
    JZPixmapData& operator=(const JZPixmapData&) = delete;

    int width() const { return m_w; }
    int height() const { return m_h; }
    bool isEmpty() const;

private:
    friend struct JZPixmapAccess;   // 平台实现/平台后端唯一的内部入口
    friend class JZPixmap;

    struct Impl;                    // 像素载体: 定义在各平台子目录的 JZPixmap*.cpp 里

    int m_w = 0;
    int m_h = 0;
    std::unique_ptr<Impl> m_impl;
};

class JZFRAMEWORK_API JZPixmap
{
public:
    JZPixmap() = default;

    bool isNull() const;
    int width() const;
    int height() const;

    // 由 JZImage 生成显示用位图 (一次性转换, O(像素))。空图返回空 pixmap。
    static JZPixmap fromImage(const JZImage& img);

    // 取回像素: 平台布局 -> JZImage(RGBA8888)。
    // 每次调用都是一次全图转换; 反复取请自己缓存。
    JZImage toImage() const;

    // 像素载体句柄 (给绘制后端做纹理缓存用: 以它的地址为键, 内容变化看版本号)。
    // 仍然是只读的 —— 想知道像素请用 toImage()。
    std::shared_ptr<JZPixmapData> data() const { return m_data; }

    // 内部(平台后端 / 离屏设备)用: 共享一份现成的 data, 不做任何转换。
    static JZPixmap fromData(const std::shared_ptr<JZPixmapData>& data);

private:
    friend struct JZPixmapAccess;

    std::shared_ptr<JZPixmapData> m_data;
};

#endif // JZ_PIXMAP_H_
