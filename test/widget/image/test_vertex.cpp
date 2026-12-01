// 顶点批 / 逐顶点色三角形的离屏校验。
// 1000 个小三角形铺在 320x320 画布上; 每个顶点红/绿/蓝不同, 检查:
//   - 三角形内部确实被光栅出来;
//   - 顶点色按重心插值 (靠近红顶点的像素 red 分量占优);
//   - 未覆盖区域保持透明;
//   - 打印整批绘制 + 合成的耗时, 作为后续优化基线。
//
// 另附 3000 条 drawLine 的耗时参考 (三角形三条边)。这不是等价渲染:
// drawLine 只画描边、JZPen 只有单色, 没有逐顶点渐变; 数字只用于判断
// "CPU 三角形光栅" 相对 D2D 原生线段贵多少。

#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

#include "JZImage.h"
#include "JZPainter.h"

namespace
{

struct Px { int r = 0, g = 0, b = 0, a = 0; };

Px at(const JZImage& img, int x, int y)
{
    Px p;
    const auto d = img.data();
    if (!d || !d->pixels() || x < 0 || y < 0 || x >= d->width() || y >= d->height())
        return p;
    const uint8_t* s = d->pixels() + ((size_t)y * d->width() + x) * 4;
    p.r = s[0]; p.g = s[1]; p.b = s[2]; p.a = s[3];
    return p;
}

double nowMs()
{
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace

int test_widget_vertex()
{
    std::printf("\n----- vertex triangles -----\n");

    const int W = 320;
    const int H = 320;
    JZImage img = JZImage::create(W, H);
    if (img.isNull()) {
        std::printf("[FAIL] create image\n");
        return 1;
    }

    // 40 x 25 = 1000 个三角形; 每格 8x12, 顶点色分别 R/G/B。
    std::vector<JZVertex> verts;
    verts.reserve(3000);
    for (int gy = 0; gy < 25; ++gy) {
        for (int gx = 0; gx < 40; ++gx) {
            const int x = gx * 8;
            const int y = gy * 12;

            JZVertex a;
            a.pos = JZPoint(x, y);
            a.color = JZColor(255, 0, 0, 255);

            JZVertex b;
            b.pos = JZPoint(x + 7, y);
            b.color = JZColor(0, 255, 0, 255);

            JZVertex c;
            c.pos = JZPoint(x, y + 11);
            c.color = JZColor(0, 0, 255, 255);

            verts.push_back(a);
            verts.push_back(b);
            verts.push_back(c);
        }
    }

    const double t0 = nowMs();
    {
        JZPainter p(img);
        p.drawTriangles(verts.data(), (int)verts.size());
    } // 析构触发离屏回放
    const double ms = nowMs() - t0;

    // 性能参考: 用 3000 条 drawLine 画同样的三角形轮廓。
    // 仅比较 D2D 原生线段与 CPU 三角形光栅的提交成本; 输出不是同一画面。
    JZImage lineImg = JZImage::create(W, H);
    const double l0 = nowMs();
    {
        JZPainter p(lineImg);
        p.setPen(JZPen(JZColor(255, 255, 255, 255), 1));
        for (size_t i = 0; i + 2 < verts.size(); i += 3) {
            const JZPoint& a = verts[i].pos;
            const JZPoint& b = verts[i + 1].pos;
            const JZPoint& c = verts[i + 2].pos;
            p.drawLine(a.x(), a.y(), b.x(), b.y());
            p.drawLine(b.x(), b.y(), c.x(), c.y());
            p.drawLine(c.x(), c.y(), a.x(), a.y());
        }
    }
    const double lineMs = nowMs() - l0;

    int fail = 0;
    auto check = [&](bool ok, const char* what) {
        std::printf("[%s] %s\n", ok ? " OK " : "FAIL", what);
        if (!ok) ++fail;
    };

    check(!img.isNull() && img.width() == W && img.height() == H, "image stays 320x320");

    const Px inside = at(img, 1, 1);
    check(inside.a > 200, "first triangle interior is opaque");
    check(inside.r > inside.g && inside.r > inside.b, "color interpolates toward red vertex");

    int opaque = 0;
    const auto data = img.data();
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const uint8_t* s = data->pixels() + ((size_t)y * W + x) * 4;
            if (s[3] > 0)
                ++opaque;
        }
    }
    check(opaque > 20000, "1000 triangles cover expected area");
    check(at(img, W - 1, H - 1).a == 0, "uncovered corner stays transparent");

    int lineOpaque = 0;
    const auto lineData = lineImg.data();
    if (lineData && lineData->pixels()) {
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const uint8_t* s = lineData->pixels() + ((size_t)y * W + x) * 4;
                if (s[3] > 0)
                    ++lineOpaque;
            }
        }
    }
    check(lineOpaque > 0, "3000 outline lines have output");

    std::printf("[info] 1000 triangles / 3000 vertices: %.3f ms\n", ms);
    std::printf("[info] 3000 drawLine outlines: %.3f ms (reference only; no fill/gradient)\n", lineMs);
    return fail;
}
