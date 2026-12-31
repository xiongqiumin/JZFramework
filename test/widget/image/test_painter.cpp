// JZPainter 新增绘制能力校验 (纯离屏, 不需要窗口, 控制台直接跑):
//   渐变画刷 (线性/径向)、纹理平铺、虚线/端点样式、最近邻采样、矩形内文字排版
//   (对齐/折行/省略)。
//
// 为什么值得逐像素校验: 这些能力都是"任务 -> D2D 回放"翻译出来的, 翻译错一个参数
// 不会崩、只会静默画错 (比如渐变停靠点没排序就整块变成纯色), 单靠肉眼看截图漏得掉。

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "JZBrush.h"
#include "JZFont.h"
#include "JZImage.h"
#include "JZPainter.h"
#include "JZPen.h"
#include "JZPixmap.h"
#include "JZRect.h"

namespace
{

int g_failed = 0;

void check(bool ok, const std::string& what)
{
    std::printf("[%s] %s\n", ok ? " OK " : "FAIL", what.c_str());
    if (!ok)
        ++g_failed;
}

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

// 非透明像素的包围盒 (空则返回 false)
bool inkBox(const JZImage& img, int& x0, int& y0, int& x1, int& y1)
{
    const auto d = img.data();
    if (!d || !d->pixels())
        return false;
    bool any = false;
    x0 = y0 = 1 << 30;
    x1 = y1 = -1;
    for (int y = 0; y < d->height(); ++y) {
        for (int x = 0; x < d->width(); ++x) {
            const uint8_t* s = d->pixels() + ((size_t)y * d->width() + x) * 4;
            if (s[3] > 8) {
                any = true;
                if (x < x0) x0 = x;
                if (y < y0) y0 = y;
                if (x > x1) x1 = x;
                if (y > y1) y1 = y;
            }
        }
    }
    return any;
}

// 某一行里有墨迹的列数 (a > 8)
int inkColumns(const JZImage& img, int y0, int y1, int x0, int x1)
{
    const auto d = img.data();
    if (!d || !d->pixels())
        return 0;
    int n = 0;
    for (int x = x0; x <= x1; ++x) {
        for (int y = y0; y <= y1; ++y) {
            if (at(img, x, y).a > 8) { ++n; break; }
        }
    }
    return n;
}

} // namespace

int test_widget_painter()
{
    // ================= 线性渐变 =================
    {
        const int W = 64, H = 8;
        JZImage img = JZImage::create(W, H);
        {
            JZPainter p(img);
            JZBrush b;
            b.setLinearGradient(JZPoint(0, 0), JZPoint(W - 1, 0),
                                { JZGradientStop(0.0, JZColor(255, 0, 0)),
                                  JZGradientStop(1.0, JZColor(0, 0, 255)) });
            p.fillRect(JZRect(0, 0, W, H), b);
        }
        const Px l = at(img, 1, H / 2);
        const Px m = at(img, W / 2, H / 2);
        const Px r = at(img, W - 2, H / 2);
        check(l.a > 250 && l.r > 200 && l.b < 70, "线性渐变左端为红");
        check(r.a > 250 && r.b > 200 && r.r < 70, "线性渐变右端为蓝");
        check(m.r > 40 && m.b > 40 && m.r < 220 && m.b < 220, "线性渐变中段为过渡色 (非纯色块)");
    }

    // ================= 径向渐变 =================
    {
        const int W = 48, H = 48;
        JZImage img = JZImage::create(W, H);
        {
            JZPainter p(img);
            JZBrush b;
            b.setRadialGradient(JZPoint(W / 2, H / 2), W / 2.0, H / 2.0,
                                { JZGradientStop(0.0, JZColor(255, 255, 255)),
                                  JZGradientStop(1.0, JZColor(0, 0, 0)) });
            p.fillRect(JZRect(0, 0, W, H), b);
        }
        const Px c = at(img, W / 2, H / 2);
        const Px e = at(img, 1, 1);
        check(c.a > 250 && c.r > 200, "径向渐变中心为白");
        check(e.a > 250 && e.r < 80, "径向渐变角落为暗");
    }

    // ================= 渐变停靠点乱序也要正确 (内部会排序) =================
    {
        const int W = 32, H = 4;
        JZImage img = JZImage::create(W, H);
        {
            JZPainter p(img);
            JZBrush b;
            b.setLinearGradient(JZPoint(0, 0), JZPoint(W - 1, 0),
                                { JZGradientStop(1.0, JZColor(0, 0, 255)),
                                  JZGradientStop(0.0, JZColor(255, 0, 0)) });
            p.fillRect(JZRect(0, 0, W, H), b);
        }
        const Px l = at(img, 1, 2);
        const Px r = at(img, W - 2, 2);
        check(l.r > 200 && l.b < 70, "乱序停靠点: 左端仍是红 (按 pos 排序而非数组序)");
        check(r.b > 200 && r.r < 70, "乱序停靠点: 右端仍是蓝");
    }

    // ================= 纹理平铺 =================
    {
        // 2x2 花纹: 左上红、右上绿、左下蓝、右下白
        const uint8_t src[2 * 2 * 4] = {
            255, 0, 0, 255,   0, 255, 0, 255,
            0, 0, 255, 255,   255, 255, 255, 255
        };
        const JZPixmap pm = JZPixmap::fromImage(JZImage::fromRGBA(src, 2, 2));
        check(!pm.isNull(), "纹理源 pixmap 生成成功");

        const int W = 16, H = 16;
        JZImage img = JZImage::create(W, H);
        {
            JZPainter p(img);
            p.setSmoothPixmapTransform(false);   // 避免插值把 2x2 花纹糊在一起
            JZBrush b;
            b.setTexture(pm);
            p.fillRect(JZRect(0, 0, W, H), b);
        }
        const Px p00 = at(img, 0, 0);
        const Px p20 = at(img, 2, 0);
        const Px p42 = at(img, 4, 2);
        const Px p10 = at(img, 1, 0);
        check(p00.r > 200 && p00.g < 60, "纹理 (0,0) 为源图左上红");
        check(p20.r > 200 && p20.g < 60, "纹理 (2,0) 重复出现同一花纹 (WRAP 平铺)");
        check(p42.r > 200 && p42.g < 60, "纹理 (4,2) 仍是同一相位的红 (二维平铺)");
        check(p10.g > 200, "纹理 (1,0) 为源图右上绿");
    }

    // ================= 虚线 =================
    {
        const int W = 80, H = 6;
        JZImage solid = JZImage::create(W, H);
        JZImage dashed = JZImage::create(W, H);
        {
            JZPainter p(solid);
            p.setPen(JZPen(JZColor(255, 255, 255), 2));
            p.drawLine(2, H / 2, W - 3, H / 2);
        }
        {
            JZPainter p(dashed);
            JZPen pen(JZColor(255, 255, 255), 2, JZPen::Dash);
            p.setPen(pen);
            p.drawLine(2, H / 2, W - 3, H / 2);
        }
        const int solidCols = inkColumns(solid, 0, H - 1, 2, W - 3);
        const int dashCols = inkColumns(dashed, 0, H - 1, 2, W - 3);
        check(solidCols > (W - 6) * 9 / 10, "实线几乎覆盖整段 (基线)");
        check(dashCols > 0, "虚线有可见线段");
        check(dashCols < solidCols * 3 / 4, "虚线存在空档 (覆盖率明显低于实线)");
    }

    // ================= 线端点/连接样式不崩且仍成线 =================
    {
        const int W = 40, H = 40;
        JZImage img = JZImage::create(W, H);
        {
            JZPainter p(img);
            JZPen pen(JZColor(255, 255, 255), 4);
            pen.setCapStyle(JZPen::RoundCap);
            pen.setJoinStyle(JZPen::RoundJoin);
            pen.setStyle(JZPen::DashDot);
            p.setPen(pen);
            p.drawRect(4, 4, W - 9, H - 9);
        }
        int x0, y0, x1, y1;
        check(inkBox(img, x0, y0, x1, y1), "圆帽/圆角/点划线矩形有输出");
        check(x0 <= 6 && y0 <= 6 && x1 >= W - 7 && y1 >= H - 7, "描边覆盖整个矩形周边");
    }

    // ================= 最近邻 vs 平滑 =================
    {
        // 2x1: 左红右蓝, 放大到 16x8
        const uint8_t src[2 * 4] = { 255, 0, 0, 255,  0, 0, 255, 255 };
        const JZImage tiny = JZImage::fromRGBA(src, 2, 1);

        JZImage near = JZImage::create(16, 8);
        {
            JZPainter p(near);
            p.setSmoothPixmapTransform(false);
            p.drawImage(tiny, 0, 0, 16, 8);
        }
        JZImage smooth = JZImage::create(16, 8);
        {
            JZPainter p(smooth);
            p.setSmoothPixmapTransform(true);
            p.drawImage(tiny, 0, 0, 16, 8);
        }
        // 左半区 (0..6 列) 在最近邻下必须是纯红, 不会有中间色
        const Px n3 = at(near, 3, 4);
        check(n3.r > 250 && n3.g < 5 && n3.b < 5, "最近邻: 左半区像素保持源色 (无插值)");
        const Px n14 = at(near, 14, 4);
        check(n14.b > 250 && n14.r < 5, "最近邻: 右半区像素保持源色");
        // 平滑模式下靠近分界的列必然出现混合色
        bool blended = false;
        for (int x = 6; x <= 9 && !blended; ++x) {
            const Px q = at(smooth, x, 4);
            blended = (q.r > 20 && q.b > 20);
        }
        check(blended, "平滑: 分界附近出现过渡色 (线性插值生效)");
    }

    // ================= 文字: 右对齐 =================
    {
        const int W = 200, H = 30;
        JZImage img = JZImage::create(W, H);
        {
            JZPainter p(img);
            p.setFont(JZFont("Microsoft YaHei", 16));
            p.setPen(JZPen(JZColor(0, 0, 0), 1));
            p.drawText(JZRect(0, 0, W, H), JZTextFlag::AlignRight | JZTextFlag::AlignTop, "R");
        }
        int x0, y0, x1, y1;
        check(inkBox(img, x0, y0, x1, y1), "右对齐文字有输出");
        check(x1 >= W - 6, "右对齐: 墨迹贴近右边界");
        check(x0 > W / 2, "右对齐: 左半区没有墨迹");
    }

    // ================= 文字: 水平垂直居中 =================
    {
        const int W = 160, H = 40;
        JZImage img = JZImage::create(W, H);
        {
            JZPainter p(img);
            p.setFont(JZFont("Microsoft YaHei", 16));
            p.setPen(JZPen(JZColor(0, 0, 0), 1));
            p.drawText(JZRect(0, 0, W, H),
                       JZTextFlag::AlignHCenter | JZTextFlag::AlignVCenter, "R");
        }
        int x0, y0, x1, y1;
        check(inkBox(img, x0, y0, x1, y1), "居中文字有输出");
        const int cx = (x0 + x1) / 2;
        const int cy = (y0 + y1) / 2;
        check(std::abs(cx - W / 2) <= 4, "水平居中 (墨迹中心接近区域中线)");
        check(std::abs(cy - H / 2) <= 8, "垂直居中 (墨迹中心接近区域中线)");
    }

    // ================= 文字: 尾部省略不越界 =================
    {
        const int W = 60, H = 22;
        JZImage img = JZImage::create(W, H);
        {
            JZPainter p(img);
            p.setFont(JZFont("Microsoft YaHei", 16));
            p.setPen(JZPen(JZColor(0, 0, 0), 1));
            p.drawText(JZRect(0, 0, W, H), JZTextFlag::AlignLeft | JZTextFlag::ElideEnd,
                       "ABCDEFGHIJKLMNOPQRSTUVWXYZ");
        }
        int x0, y0, x1, y1;
        check(inkBox(img, x0, y0, x1, y1), "省略文字有输出");
        check(x1 <= W - 1, "尾部省略: 墨迹不超出给定宽度");
        check(x1 >= W - 12, "尾部省略: 尽量填满可用宽度 (而不是过早截断)");
    }

    // ================= 文字: 折行 =================
    {
        const int W = 46, H = 90;
        JZImage img = JZImage::create(W, H);
        {
            JZPainter p(img);
            p.setFont(JZFont("Microsoft YaHei", 16));
            p.setPen(JZPen(JZColor(0, 0, 0), 1));
            p.drawText(JZRect(0, 0, W, H), JZTextFlag::AlignLeft | JZTextFlag::WordWrap,
                       "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");
        }
        int x0, y0, x1, y1;
        check(inkBox(img, x0, y0, x1, y1), "折行文字有输出");
        check(x1 <= W - 1, "折行: 不超出给定宽度");
        check(y1 - y0 > 20, "折行: 墨迹高度跨越多行");
    }

    // ================= 离屏后端复用的语义安全 =================
    // jzRenderLayerToImage 现在按线程缓存一份离屏 D2D 后端 (docs/todo.md T7 ①):
    // 消除"每次 JZPainter(JZImage&) 都新建 D2D/WIC 全套 ~15ms"的固定开销。
    // 复用引入的风险是"上一次的状态/像素内容串到下一次", 下面逐条钉住:
    //   (a) 后画的只叠加, 不会把已有底色冲掉 (SourceOver + 每次重写源像素);
    //   (b) 每次重置 DPI/scale, 缩放不会沿用上一次;
    //   (c) 尺寸变化会重建后端, 并且换回原尺寸也照样正确;
    //   (d) 同一块 image 连续画两次是叠加 (与一次性后端同口径)。
    {
        const int W = 120, H = 80;

        // (a) 底色保留
        JZImage img = JZImage::create(W, H);
        {
            JZPainter p(img);
            p.fillRect(0, 0, W, H, JZColor(10, 200, 30, 255));
        }
        {
            JZPainter p(img);
            p.fillRect(20, 20, 40, 30, JZColor(255, 0, 0, 255));
        }
        const Px bg = at(img, 4, 4);
        const Px fg = at(img, 40, 35);
        check(bg.g > 180 && bg.r < 40, "复用后端: 后画的块不影响已有底色");
        check(fg.r > 240 && fg.g < 20, "复用后端: 新块覆盖旧底色");

        // (b) 连续两次同样的绘制, 结果必须一致 (状态不残留)
        JZImage again = JZImage::create(W, H);
        {
            JZPainter p(again);
            p.fillRect(0, 0, W, H, JZColor(10, 200, 30, 255));
        }
        {
            JZPainter p(again);
            p.fillRect(20, 20, 40, 30, JZColor(255, 0, 0, 255));
        }
        const Px bg2 = at(again, 4, 4);
        const Px fg2 = at(again, 40, 35);
        check(bg2.g == bg.g && bg2.r == bg.r && fg2.r == fg.r,
              "复用后端: 同样的绘制得到逐像素相同的结果 (无状态残留)");

        // (c) 尺寸变化 (触发后端重建) 后, 换回原尺寸也正确
        JZImage big = JZImage::create(200, 100);
        {
            JZPainter p(big);
            p.fillRect(0, 0, 200, 100, JZColor(0, 0, 255, 255));
        }
        check(at(big, 150, 80).b > 240, "复用后端: 换尺寸后新尺寸绘制正确");
        JZImage back = JZImage::create(W, H);
        {
            JZPainter p(back);
            p.fillRect(80, 50, 30, 20, JZColor(255, 255, 0, 255));
        }
        const Px y = at(back, 95, 60);
        check(y.r > 240 && y.g > 240 && y.b < 20, "复用后端: 换回原尺寸仍绘制正确");
        check(at(back, 2, 2).a == 0, "复用后端: 换尺寸重建后不会把上一张的像素带过来");

        // (d) 半透明叠加 (预乘/反预乘查表口径; 与 float 逐像素一致)
        JZImage blend = JZImage::create(8, 8);
        {
            JZPainter p(blend);
            p.fillRect(0, 0, 8, 8, JZColor(255, 255, 255, 255));
        }
        {
            JZPainter p(blend);
            p.fillRect(0, 0, 8, 8, JZColor(255, 0, 0, 128));
        }
        const Px b = at(blend, 4, 4);
        check(std::abs(b.r - 255) <= 3 && std::abs(b.g - 127) <= 3 && std::abs(b.b - 127) <= 3,
              "复用后端: 50% 半透明叠加仍是预期的混合色");
    }

    std::printf("\n%s (%d failed)\n", g_failed == 0 ? "ALL PASS" : "FAILED", g_failed);
    return g_failed == 0 ? 0 : 1;
}
