// JZPixmap 自检 (--pixmap-check): 对外只有 fromImage / toImage 两个口子, 这里钉住
//   · 不透明像素往返**逐字节相同**(平台布局只是换序);
//   · 半透明像素往返在容差内(预乘/反预乘本来就有精度损失), alpha 必须原样;
//   · 空 pixmap 的 isNull / toImage 语义。
// 平台布局(PARGB / ARGB_8888)不进这个文件 —— 它只经 JZPixmap 的公开 API 验证。
#include <cstdio>
#include <cstring>
#include <vector>

#include "JZImage.h"
#include "JZPixmap.h"

namespace {

int g_fail = 0;

void check(bool ok, const char* what)
{
    printf("%s %s\n", ok ? "[ok]  " : "[FAIL]", what);
    if (!ok)
        g_fail++;
}

int absDiff(int a, int b)
{
    return a > b ? a - b : b - a;
}

} // namespace

int runPixmapCheck()
{
    // ---- 1) 不透明像素: 往返逐字节相同 ----
    {
        const int w = 5, h = 4;
        std::vector<uint8_t> rgba((size_t)w * h * 4);
        for (int i = 0; i < w * h; ++i) {
            rgba[i * 4 + 0] = (uint8_t)(i * 17 + 1);
            rgba[i * 4 + 1] = (uint8_t)(255 - i * 13);
            rgba[i * 4 + 2] = (uint8_t)(i * 29);
            rgba[i * 4 + 3] = 255;
        }

        const JZImage img = JZImage::fromRGBA(rgba.data(), w, h);
        const JZPixmap pm = JZPixmap::fromImage(img);
        check(!pm.isNull() && pm.width() == w && pm.height() == h, "fromImage 的尺寸正确");

        const JZImage back = pm.toImage();
        check(back.width() == w && back.height() == h, "toImage 的尺寸一致");
        const uint8_t* px = back.data() ? back.data()->pixels() : nullptr;
        check(px != nullptr && std::memcmp(px, rgba.data(), rgba.size()) == 0,
              "不透明像素 fromImage->toImage 逐字节相同");
    }

    // ---- 2) 半透明像素: alpha 精确, RGB 在"预乘能保住的精度"内 ----
    // 预乘是把 8bit 的 RGB 缩到 alpha 的刻度上, 低 alpha 必然丢信息:
    //   a=17(6.7%) 时量化步长 ≈ 255/17 ≈ 15 —— 这不是 bug, 是预乘本身的代价。
    // 所以按 alpha 给容差 (255/(2a)+2), 而不是一律 ±3。
    // a==0 的 RGB 没有意义(预乘后必须为 0), 不参与比较。
    {
        const int w = 4, h = 1;
        const uint8_t alphas[4] = { 0, 17, 128, 254 };
        std::vector<uint8_t> rgba((size_t)w * h * 4);
        for (int i = 0; i < w; ++i) {
            rgba[i * 4 + 0] = (uint8_t)(40 + i * 50);
            rgba[i * 4 + 1] = (uint8_t)(200 - i * 40);
            rgba[i * 4 + 2] = (uint8_t)(90 + i * 30);
            rgba[i * 4 + 3] = alphas[i];
        }

        const JZPixmap pm = JZPixmap::fromImage(JZImage::fromRGBA(rgba.data(), w, h));
        const JZImage back = pm.toImage();
        const uint8_t* px = back.data() ? back.data()->pixels() : nullptr;
        check(px != nullptr, "半透明图 toImage 有像素");

        bool alphaOk = (px != nullptr);
        bool colorOk = (px != nullptr);
        if (px) {
            for (int i = 0; i < w; ++i) {
                const int a = rgba[i * 4 + 3];
                if (px[i * 4 + 3] != a)
                    alphaOk = false;
                if (a == 0) {
                    // 全透明: 预乘后必须全 0
                    for (int c = 0; c < 4; ++c) {
                        if (px[i * 4 + c] != 0)
                            colorOk = false;
                    }
                    continue;
                }
                const int tol = 255 / (2 * a) + 2;
                for (int c = 0; c < 3; ++c) {
                    if (absDiff(px[i * 4 + c], rgba[i * 4 + c]) > tol)
                        colorOk = false;
                }
            }
        }
        check(alphaOk, "半透明像素的 alpha 原样保留");
        check(colorOk, "半透明像素的 RGB 在预乘可保精度内(255/2a+2)");
    }

    // ---- 3) 空 pixmap ----
    {
        const JZPixmap empty;
        check(empty.isNull(), "空 pixmap 的 isNull() 为真");
        check(empty.toImage().isNull(), "空 pixmap 的 toImage() 是空图");
        check(empty.width() == 0 && empty.height() == 0, "空 pixmap 尺寸为 0");
    }

    // ---- 4) 同一次 fromImage 的 data 句柄稳定 (后端拿它当纹理缓存的键) ----
    {
        const int w = 2, h = 2;
        std::vector<uint8_t> rgba((size_t)w * h * 4, 255);
        const JZPixmap pm = JZPixmap::fromImage(JZImage::fromRGBA(rgba.data(), w, h));
        const JZPixmap copy = JZPixmap::fromData(pm.data());
        check(pm.data() && pm.data() == copy.data(), "fromData 共享同一个像素载体");
    }

    if (g_fail == 0)
    {
        printf("pixmap-check: PASS\n");
        return 0;
    }
    printf("pixmap-check: FAIL (%d)\n", g_fail);
    return 1;
}
