#include "JZPixmapInternal.h"

// 三个平台共用的像素搬运: 只在这里写一遍, 各平台实现(JZPixmap*.cpp)都调它。
//   · 换序: 32bpp 预乘 ARGB 在**小端**机上内存字节序是 B,G,R,A, 而 JZImage 是 R,G,B,A;
//   · 预乘/反预乘: 平台的贴图路径吃预乘(省一次转换), 而 JZImage 是非预乘。
// 不透明像素(截图那种) 走纯换序分支, 结果与逐像素预乘完全一致。

std::vector<uint8_t> jzPixmapPackedFromRgba(const uint8_t* rgba, int w, int h)
{
    if (!rgba || w <= 0 || h <= 0)
        return std::vector<uint8_t>();

    const size_t count = (size_t)w * h;
    std::vector<uint8_t> out(count * 4);
    const uint8_t* s = rgba;
    uint8_t* dst = out.data();
    for (size_t i = 0; i < count; ++i, s += 4, dst += 4) {
        const unsigned a = s[3];
        if (a == 255) {                      // 常见情形(截图/图标): 只换序
            dst[0] = s[2];
            dst[1] = s[1];
            dst[2] = s[0];
            dst[3] = 255;
        } else if (a == 0) {                 // 全透明: 预乘数据必须全 0
            dst[0] = dst[1] = dst[2] = dst[3] = 0;
        } else {
            // 四舍五入而不是截断: 预乘把 8bit RGB 压到 alpha 的刻度上, 截断等于再白丢
            // 半个量化步长 (a=17 时反预乘回来能差 15/255, 四舍五入后差 7 左右)。
            dst[0] = (uint8_t)((s[2] * a + 127) / 255);
            dst[1] = (uint8_t)((s[1] * a + 127) / 255);
            dst[2] = (uint8_t)((s[0] * a + 127) / 255);
            dst[3] = (uint8_t)a;
        }
    }
    return out;
}

std::vector<uint8_t> jzPixmapPackedToRgba(const uint8_t* packed, int w, int h)
{
    if (!packed || w <= 0 || h <= 0)
        return std::vector<uint8_t>();

    const size_t count = (size_t)w * h;
    std::vector<uint8_t> out(count * 4);
    const uint8_t* s = packed;
    uint8_t* dst = out.data();
    for (size_t i = 0; i < count; ++i, s += 4, dst += 4) {
        const unsigned a = s[3];
        if (a == 0) {
            dst[0] = dst[1] = dst[2] = dst[3] = 0;
        } else if (a == 255) {
            dst[0] = s[2];
            dst[1] = s[1];
            dst[2] = s[0];
            dst[3] = 255;
        } else {
            // 反预乘: c_rgba = c * 255 / a, 夹到 255 以内(预乘本身有精度损失)
            unsigned r = ((unsigned)s[2] * 255 + a / 2) / a;
            unsigned g = ((unsigned)s[1] * 255 + a / 2) / a;
            unsigned b = ((unsigned)s[0] * 255 + a / 2) / a;
            dst[0] = (uint8_t)(r > 255 ? 255 : r);
            dst[1] = (uint8_t)(g > 255 ? 255 : g);
            dst[2] = (uint8_t)(b > 255 ? 255 : b);
            dst[3] = (uint8_t)a;
        }
    }
    return out;
}
