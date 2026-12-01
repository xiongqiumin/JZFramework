// JZSvg 自解析 SVG 的纯离屏校验: 不依赖窗口, 直接看渲染后的 RGBA 像素。
// 重点覆盖其余链路最容易静默出错的几件事: 嗅探/自然尺寸、viewBox 缩放、
// path 命令、evenodd 填充规则、transform、渐变、JZImage 构造入口。

#include <cstdio>
#include <string>

#include "JZImage.h"
#include "JZImageReader.h"
#include "JZSvg.h"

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

bool near(int a, int b, int tol = 12)
{
    return a >= b - tol && a <= b + tol;
}

JZImage render(const std::string& svg, int w = 0, int h = 0)
{
    JZSvg s;
    if (!s.loadData(svg.data(), (int)svg.size()))
        return JZImage();
    return s.toImage(w, h);
}

} // namespace

int test_widget_svg()
{
    std::printf("\n----- svg -----\n");

    const std::string rect =
        "<svg xmlns='http://www.w3.org/2000/svg' width='40' height='30'>"
        "<rect x='10' y='5' width='20' height='10' fill='#ff0000'/>"
        "</svg>";

    check(JZSvg::isSvgData(rect.data(), (int)rect.size()), "detect svg text");
    check(JZImageReader::detectFormat(rect.data(), (int)rect.size()) == JZImageReader::Format::Svg,
          "reader detect svg");
    check(JZImageReader::formatFromExtension("a/b.svg") == JZImageReader::Format::Svg,
          "format from .svg");

    int w = 0, h = 0;
    check(JZSvg::naturalSize(rect.data(), (int)rect.size(), w, h) && w == 40 && h == 30,
          "natural size from width/height");

    JZImage img = render(rect);
    check(!img.isNull() && img.width() == 40 && img.height() == 30, "render natural size");
    Px p = at(img, 15, 10);
    check(p.a > 240 && near(p.r, 255) && near(p.g, 0) && near(p.b, 0), "solid red interior");
    check(at(img, 5, 5).a == 0, "outside rect stays transparent");
    check(at(img, 35, 25).a == 0, "right/bottom outside stays transparent");

    const std::string vb =
        "<svg viewBox='0 0 10 10' width='40' height='40'>"
        "<rect width='5' height='5' fill='rgb(0,0,255)'/>"
        "</svg>";
    img = render(vb);
    check(!img.isNull() && img.width() == 40 && img.height() == 40, "render viewBox size");
    p = at(img, 10, 10);
    check(p.a > 240 && near(p.b, 255) && near(p.r, 0), "viewBox scales rect 4x");
    check(at(img, 30, 30).a == 0, "viewBox leaves right half empty");

    const std::string path =
        "<svg width='30' height='30'>"
        "<path d='M5 5 L20 5 L20 20 Z' fill='#00ff00'/>"
        "</svg>";
    img = render(path);
    p = at(img, 18, 8);
    check(p.a > 240 && near(p.g, 255) && near(p.r, 0), "path M/L/Z fill");

    const std::string odd =
        "<svg width='20' height='20'>"
        "<path d='M2 2 H18 V18 H2 Z M6 6 H14 V14 H6 Z' fill-rule='evenodd' fill='#ff0000'/>"
        "</svg>";
    img = render(odd);
    check(at(img, 3, 3).a > 240, "evenodd outer ring filled");
    check(at(img, 10, 10).a == 0, "evenodd inner hole stays empty");

    const std::string tr =
        "<svg width='40' height='20'>"
        "<g transform='translate(10,0)'><rect width='10' height='10' fill='#ff0000'/></g>"
        "</svg>";
    img = render(tr);
    check(at(img, 14, 5).a > 240, "group transform translates shape");
    check(at(img, 4, 5).a == 0, "group transform leaves old position empty");

    const std::string grad =
        "<svg width='40' height='10'>"
        "<defs><linearGradient id='g' x1='0' y1='0' x2='1' y2='0'>"
        "<stop offset='0' stop-color='#ff0000'/><stop offset='1' stop-color='#0000ff'/>"
        "</linearGradient></defs>"
        "<rect width='40' height='10' fill='url(#g)'/>"
        "</svg>";
    img = render(grad);
    const Px left = at(img, 3, 5), right = at(img, 36, 5);
    check(left.a > 240 && right.a > 240 && left.r > right.r + 80 && right.b > left.b + 80,
          "linear gradient stop order");

    const std::string themed =
        "<svg width='40' height='20'>"
        "<rect width='20' height='20' fill='var(--team)'/>"
        "<rect x='20' width='20' height='20' fill='currentColor'/>"
        "</svg>";
    JZSvg themedSvg;
    check(themedSvg.loadData(themed.data(), (int)themed.size()), "load themed svg");
    themedSvg.setColorOverride("team", JZColor(0, 200, 0));
    themedSvg.setColor(JZColor(200, 0, 0));
    img = themedSvg.toImage();
    p = at(img, 5, 10);
    check(p.a > 240 && near(p.g, 200) && near(p.r, 0), "var(--team) override");
    p = at(img, 30, 10);
    check(p.a > 240 && near(p.r, 200) && near(p.g, 0), "currentColor override");
    themedSvg.setColorOverride("team", JZColor(0, 0, 200));
    img = themedSvg.toImage();
    p = at(img, 5, 10);
    check(p.a > 240 && near(p.b, 200) && near(p.g, 0), "override can be changed without reload");

    const std::string cssVars =
        "<svg width='40' height='20' style='--line-color:#f00; --line-width:8px'>"
        "<rect x='5' y='5' width='10' height='10' fill='var(--line-color)'/>"
        "<rect x='20' y='5' width='var(--line-width)' height='10' "
        "fill='var(--missing, #0000ff)'/>"
        "</svg>";
    img = render(cssVars);
    p = at(img, 8, 10);
    check(p.a > 240 && near(p.r, 255) && near(p.g, 0), "style --line-color via var()");
    p = at(img, 25, 10);
    check(p.a > 240 && near(p.b, 255) && near(p.r, 0), "var() fallback value");
    check(at(img, 31, 10).a == 0, "style --line-width:8px resolves to width");

    const std::string inherited =
        "<svg width='30' height='10'><g style='--c:#00ff00'>"
        "<rect width='10' height='10' fill='var(--c)'/>"
        "<rect x='10' width='10' height='10' style='--c:#ffff00' fill='var(--c)'/>"
        "</g></svg>";
    img = render(inherited);
    p = at(img, 5, 5);
    check(p.a > 240 && near(p.g, 255) && near(p.r, 0), "custom property inherits from g");
    p = at(img, 15, 5);
    check(p.a > 240 && near(p.r, 255) && near(p.g, 255) && near(p.b, 0),
          "child style overrides inherited custom property");

    JZSvg external;
    const std::string externalSvg =
        "<svg width='20' height='10'><rect width='var(--w)' height='10' fill='var(--c)'/></svg>";
    check(external.loadData(externalSvg.data(), (int)externalSvg.size()), "load external-vars svg");
    external.setVariables("--w:12; --c:#ff00ff");
    img = external.toImage();
    check(at(img, 10, 5).a > 240 && near(at(img, 10, 5).r, 255) && near(at(img, 10, 5).b, 255),
          "setVariables injects standard custom properties");
    check(at(img, 15, 5).a == 0, "external --w controls geometry");

    const std::string viaCtor =
        "<svg width='12' height='8'><rect width='12' height='8' fill='#123456'/></svg>";
    JZImage direct(viaCtor.c_str(), (int)viaCtor.size());
    check(!direct.isNull() && direct.width() == 12 && direct.height() == 8,
          "JZImage(data,len) decodes svg");
    p = at(direct, 6, 4);
    check(p.a > 240 && near(p.r, 0x12) && near(p.g, 0x34) && near(p.b, 0x56),
          "JZImage(data,len) pixels match");

    const std::string bad = "<svg width='8' height='8'><rect";
    check(JZImage(bad.c_str(), (int)bad.size()).isNull(), "broken svg returns null image");

    std::printf("\n%s (%d failed)\n", g_failed == 0 ? "ALL PASS" : "FAILED", g_failed);
    return g_failed == 0 ? 0 : 1;
}
