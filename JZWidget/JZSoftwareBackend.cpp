// ============================================================================
// JZSoftwareBackend: 纯软件渲染后端 (CPU 光栅化) —— Linux / headless 用
//
// 为什么需要它:
//   · Windows 上 JZWidget 的唯一后端是 Direct2D (GPU 光栅 + DirectWrite 排版);
//     Linux 上既没有 D2D 也没有 DWrite, 于是整个模块在 Linux 是"不编"的;
//   · 浏览器/Android 的后端要靠 canvas / JNI —— 都需要一个宿主; 无 DISPLAY 的
//     服务器 / CI / 虚拟设备里连窗口系统都没有。本后端只要一块 CPU 内存就能出帧,
//     所以"无 DISPLAY 也能离屏渲染 + 跑完整窗口链路"是它的天然形态。
//
// 与 JZD2DBackend 一一对应 (差别只在"谁来画"):
//   · 帧缓冲 = 一块 32bppPARGB (小端内存 B,G,R,A, R/G/B 按 alpha 预乘) 的 CPU 缓冲,
//     与 windows/JZPixmapWin32.cpp 的口径完全一致 ⇒ targetPixmap() 零拷贝,
//     snapshot() 才反预乘成 RGBA8888;
//   · target != nullptr (窗口): 一样只建帧缓冲 —— headless 没有"上屏"这一步,
//     取帧一律走 snapshot() / targetPixmap();
//   · target == nullptr (离屏): 同一块缓冲 (JZDisplayDevice::initOffscreen 走的就是它);
//   · 绘制口径与 D2D 后端相同: 世界变换 = Scale(s)·Translate(ox,oy)·matrix,
//     裁剪 = 显示坐标的轴对齐矩形, 描边内缩半笔宽, 圆角半径同步减半笔宽。
//
// 自研光栅核心 (零系统依赖: 只有 libstdc++ / libm / libc):
//   · 扫描线多边形填充 + 每像素 4 个水平子采样估覆盖 (nonzero / evenodd 规则);
//   · 折线/路径描边: 垂直偏移四边形 + 圆角矩形环 (evenodd 夹出来);
//   · 三次/二次贝塞尔展平 (路径/曲线); 椭圆与圆弧走 32~48 段多边形;
//   · 线性/径向渐变、纹理平铺、双线性/最近邻贴图 (图像/图集/字形共用一条贴图路径);
//   · 顶点批三角形光栅 (JZShaderSolid, 与 Windows 端 jzRasterTriangle 同算法);
//   · SourceOver 预乘合成 + 裁剪。
//
// 唯一的外部依赖是 vendored stb_truetype.h (stb/ 目录), 只用于字形栅格化与字体度量。
// 不引 freetype (要配 harfbuzz 才够排版) / fontconfig (要带 X11 与一堆配置):
// stb_truetype 是单头、公有领域、随本仓 vendored —— 与 stb_image 同一取舍。
// 文本排版 (折行/对齐/省略) 由本文件自己做, 宽度与 JZFontMetrics 同源 (见 JZSoftwareFontEngine)。
// ============================================================================

#include "JZSoftwareBackend.h"

#include "JZDisplayDevice.h"
#include "JZLayer.h"
#include "JZDrawTask.h"
#include "JZImage.h"
#include "JZPixmap.h"
#include "JZPixmapInternal.h"      // 像素布局/版本号: 平台实现边界(不对外)
#include "JZUtf8Iterator.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// ---- stb_truetype: 字形栅格化 + 字体度量 (唯一第三方依赖) ----
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define STBTT_assert(x) ((void)(x))
#define STBTT_assert2(x, y) ((void)(x))
// ⚠ 必须定义 IMPLEMENTATION 宏: stb_truetype.h 默认只给声明 (STBTT_DEF extern),
//   不定义时 .o 里全是未定义符号 (链接 libJZFramework.so 时报 undefined reference)。
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb/stb_truetype.h"

// 字体文件: stb_truetype 的 fontinfo + 它的字节缓冲。
struct FontFile
{
    std::string path;
    std::string family;            // 归一化族名 (匹配用, 见 familyKey)
    std::vector<unsigned char> data;
    stbtt_fontinfo info;
    bool ok = false;
};

// ============================================================================
// JZSoftwareFontEngine: Impl (字体表 + 度量/宽度缓存)
// ============================================================================
struct JZSoftwareFontEngine::Impl
{
    std::vector<std::string> fontFiles;      // 扫到的字体文件路径 (诊断用, 表是进程级共享)
    bool scanned = false;

    mutable std::mutex mutex;
    std::map<std::string, int> widths;       // "family|size|style|text" -> 宽度
    std::map<std::string, std::pair<int,int>> lines;  // "family|size" -> (ascent, descent)
};

// ⚠ g_fonts / g_fontsSize 定义在本文件级命名空间 (fontFor 上方), Impl 的成员
//   函数要能看到它们 —— 所以下面成员函数定义区与它们同处一个命名空间。
//   真正"只给本文件用"的匿名声明 (kPi / premulTable / familyKey / fontFor ...)
//   在 namespace{} 里, 到 JZSoftwareFontEngine::hasFonts 之前就要闭合。

namespace {

const double kPi = 3.14159265358979323846;
const int kKernCacheMax = 65536;      // (glyph<<16|glyph) -> 字距调整, 防无界增长

// 预乘/反预乘查表 (与 JZD2DBackend 同一做法: 逐像素整数除法太慢; 256x256 表仅 64KB)。
const uint8_t* premulTable()
{
    static uint8_t table[256 * 256];
    static const bool ready = [](){
        for (int a = 0; a < 256; ++a)
            for (int v = 0; v < 256; ++v)
                table[a * 256 + v] = (uint8_t)((v * a + 127) / 255);
        return true;
    }();
    (void)ready;
    return table;
}

const uint8_t* unpremulTable()
{
    static uint8_t table[256 * 256];
    static const bool ready = [](){
        for (int a = 0; a < 256; ++a)
            for (int v = 0; v < 256; ++v)
                table[a * 256 + v] = (uint8_t)(a ? std::min(255, (v * 255 + a / 2) / a) : 0);
        return true;
    }();
    (void)ready;
    return table;
}

inline uint8_t clamp255(float v)
{
    return (uint8_t)(v <= 0.0f ? 0 : (v >= 255.0f ? 255 : (int)(v + 0.5f)));
}

// 两个已打包的预乘色 (0xAABBGGRR) 按 t 插值
inline uint32_t mixPremul(float p, uint32_t ca, uint32_t cb)
{
    const float t = p < 0.0f ? 0.0f : (p > 1.0f ? 1.0f : p);
    auto mix = [&](int shift) {
        const float va = (float)((ca >> shift) & 0xFFu);
        const float vb = (float)((cb >> shift) & 0xFFu);
        return (int)(va + (vb - va) * t + 0.5f);
    };
    return (uint32_t)mix(24) << 24 | (uint32_t)mix(16) << 16 |
           (uint32_t)mix(8) << 8 | (uint32_t)mix(0);
}

inline float lerpStop(float p, const JZColor& a, const JZColor& b)
{
    // 预乘 BGRA 打包成 0xAABBGGRR (与帧缓冲同一字节序)
    const uint32_t ca = ((uint32_t)a.alpha() << 24) | ((uint32_t)a.red() << 16) |
                        ((uint32_t)a.green() << 8) | (uint32_t)a.blue();
    const uint32_t cb = ((uint32_t)b.alpha() << 24) | ((uint32_t)b.red() << 16) |
                        ((uint32_t)b.green() << 8) | (uint32_t)b.blue();
    return mixPremul(p, ca, cb);
}

// 绘制流状态 (与 JZD2DBackend::StreamState 一一对应)
struct StreamState
{
    JZPen pen;
    JZBrush brush;
    JZFont font;
    JZRect clip;
    JZMatrix2D transform;
    int ox = 0;
    int oy = 0;
    bool smooth = true;

    // 笔的不透明度 (0..255): 任务里的 penOpacityByte 覆盖笔自身 alpha,
    // 描边/填充时经 penOpacity() 读出。默认 255 = 完全按笔颜色 alpha 画。
    int penOpacityByte = 255;
    int penOpacity() const { return penOpacityByte; }

    // 当前字体引擎 (Push/Change 时由任务流带上; 与 JZFontMetrics 注册的是同一实例,
    // 保证测宽与画字同源)。无引擎时为空 —— 文本退化为占位框。
    JZSoftwareFontEngine* fontEngine = nullptr;
};

// 字形位图: 8-bit 覆盖率 (stb 灰度抗锯齿) + 相对笔原点的偏移。
struct GlyphBitmap
{
    std::vector<uint8_t> cov;
    int w = 0, h = 0, stride = 0;
    int xoff = 0;          // 相对笔原点 x 的像素偏移 (左边界 bearing)
    int yoff = 0;          // 相对基线 y 的像素偏移 (顶边界)
    bool valid = false;
};

// 顶点 (三角形光栅用; 与 Windows 端 JZRasterVertex 同构)
struct RasterVertex
{
    float x = 0, y = 0;
    float r = 0, g = 0, b = 0, a = 0;
};

// 文本排版: 一行文本按 flags 拆成若干条 (基线 y, 起始 x, 文本) —— 见 layoutText。
// ⚠ 必须在 Rasterizer 的 layoutText 声明之前定义 (签名里用到它)。
struct TextLine
{
    float x = 0;          // 绘制起点 x (逻辑像素, 已按对齐算好)
    float baseline = 0;   // 基线 y (逻辑像素)
    std::string text;
};

inline float edgeFn(float ax, float ay, float bx, float by, float px, float py)
{
    return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
}

} // namespace   ← 只给本文件用的匿名声明到此为止; 以下回到文件级命名空间

// 族名归一化: 小写 + 去空格/连字符/下划线/点 —— "DejaVu Sans" 与 "dejavusans" 互相匹配。
std::string familyKey(const std::string& s)
{
    std::string key;
    for (char c : s) {
        if (c == ' ' || c == '-' || c == '_' || c == '.')
            continue;
        key += (char)std::tolower((unsigned char)c);
    }
    return key;
}

// 进程级共享字体表 (所有 JZSoftwareFontEngine 实例共用一份扫描结果):
// 扫盘只发生一次, 且天然线程安全 (首次构造时填好, 之后只读)。
const FontFile* g_fonts = nullptr;
size_t g_fontsSize = 0;

// 匹配 JZFont -> 字体表条目: 先按归一化族名精确匹配, 再退回"前缀匹配"
// (请求 "DejaVu Sans" 命中 "DejaVu Sans Mono" 之类), 最后**按码点回退**:
// 在表里找一个真含有该码点字形的字体 (默认字体没有中文字形时, 中文测宽/画字会全 0 ——
// 这就是为什么回退不能只取"第一个可用字体")。
const FontFile* fontFor(const JZFont& font)
{
    const FontFile* files = g_fonts;
    if (!files)
        return nullptr;
    const std::string want = familyKey(font.family());
    if (!want.empty()) {
        for (size_t i = 0; i < g_fontsSize; ++i) {
            if (files[i].ok && files[i].family == want)
                return &files[i];
        }
        for (size_t i = 0; i < g_fontsSize; ++i) {
            if (files[i].ok && files[i].family.size() >= want.size() &&
                files[i].family.compare(0, want.size(), want) == 0)
                return &files[i];
        }
    }
    // 族名没命中 (或族名为空): 取第一个可用字体。
    const FontFile* files2 = g_fonts;
    const FontFile* fallback = nullptr;
    for (size_t i = 0; i < g_fontsSize; ++i)
        if (files2[i].ok) {
            fallback = &files2[i];
            break;
        }
    return fallback;
}

// 按码点回退: 在字体表里找一个**真含有该码点字形**的字体 (stbtt_FindGlyphIndex > 0)。
// 用途: 默认字体 (DejaVu Sans) 没有中文字形, textWidth/glyphIndexFor 对 CJK 全 0 ——
// 这时改用第一个有该字形的字体 (DroidSansFallback / NotoSansCJK) 测宽/画字。
const FontFile* fontForCodepoint(int codepoint, const FontFile* preferred)
{
    const FontFile* files = g_fonts;
    if (!files)
        return nullptr;
    if (preferred && preferred->ok &&
        stbtt_FindGlyphIndex(&preferred->info, codepoint) > 0)
        return preferred;
    for (size_t i = 0; i < g_fontsSize; ++i) {
        if (files[i].ok && stbtt_FindGlyphIndex(&files[i].info, codepoint) > 0)
            return &files[i];
    }
    return preferred;
}

// 从文件名猜族名: "DejaVuSans-Bold.ttf" -> "dejavusans"
std::string familyGuessFromPath(const std::string& path)
{
    const size_t slash = path.find_last_of("/\\");
    std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
    const size_t dot = name.find_last_of('.');
    if (dot != std::string::npos)
        name = name.substr(0, dot);
    static const char* kSuffixes[] = {
        "-Bold", "_Bold", "-Regular", "_Regular", "-Light", "_Light", "-Medium",
        "_Medium", "-Italic", "-Oblique", "-Thin", "-Semibold", "-ExtraLight",
        "Bold", "Regular", "Light", "Medium", "Italic", "Oblique", "Thin",
        "Semibold", "ExtraLight"
    };
    for (const char* s : kSuffixes) {
        const size_t pos = name.rfind(s);
        if (pos != std::string::npos && pos + strlen(s) == name.size()) {
            name = name.substr(0, pos);
            break;
        }
    }
    return familyKey(name);
}

void scanFontDir(const std::string& dir, std::vector<std::string>& out, int depth)
{
    if (depth > 6)
        return;
    DIR* d = opendir(dir.c_str());
    if (!d)
        return;
    struct dirent* e = nullptr;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] == '.')
            continue;
        const std::string full = dir + "/" + e->d_name;
        if (e->d_type == DT_DIR) {
            scanFontDir(full, out, depth + 1);
        } else if (e->d_type == DT_REG) {
            const std::string name = e->d_name;
            const size_t dot = name.rfind('.');
            if (dot == std::string::npos)
                continue;
            const std::string ext = name.substr(dot);
            if (ext == ".ttf" || ext == ".TTF" || ext == ".otf" ||
                ext == ".OTF" || ext == ".ttc" || ext == ".TTC")
                out.push_back(full);
        }
    }
    closedir(d);
}

// 逐码点遍历 UTF-8 (非法/截断字节按单字节跳过, 不中断整串)。
struct Utf8Walker
{
    const std::string& s;
    size_t i = 0;
    bool done() const { return i >= s.size(); }
    char32_t next()
    {
        char32_t cp = 0;
        int len = 0;
        if (JZUtf8Iterator::decode(s.data(), s.size(), i, cp, len) && len > 0) {
            i += (size_t)len;
            return cp;
        }
        cp = (unsigned char)s[i];
        i += 1;
        return cp;
    }
};



bool JZSoftwareFontEngine::hasFonts() const
{
    for (size_t i = 0; i < g_fontsSize; ++i)
        if (g_fonts[i].ok)
            return true;
    return false;
}

// 行度量: textHeight = ascent + descent (与 D2DFontEngine / GdiFontEngine 同口径)。
// stb 的 hhea 度量是 em 单位, 按"像素高 = font.size()"缩放。
bool JZSoftwareFontEngine::lineMetrics(const JZFont& font, int* asc, int* desc) const
{
    const FontFile* ff = fontFor(font);
    if (!ff)
        return false;
    const int px = font.size() > 0 ? font.size() : 12;
    const std::string key = familyKey(font.family()) + "|" + std::to_string(px);
    {
        std::lock_guard<std::mutex> g(m_d->mutex);
        auto it = m_d->lines.find(key);
        if (it != m_d->lines.end()) {
            *asc = it->second.first;
            *desc = it->second.second;
            return true;
        }
    }
    int hAscent = 0, hDescent = 0, lineGap = 0;
    stbtt_GetFontVMetrics(&ff->info, &hAscent, &hDescent, &lineGap);
    const float scale = stbtt_ScaleForPixelHeight(&ff->info, (float)px);
    int a = (int)std::lround((float)hAscent * scale);
    int d = (int)std::lround((float)std::abs(hDescent) * scale);
    if (a <= 0 && d <= 0) {
        a = px * 4 / 5;              // 字体没给度量: 0.8em/0.2em, 至少排版不塌
        d = px - a;
    }
    {
        std::lock_guard<std::mutex> g(m_d->mutex);
        m_d->lines[key] = {a, d};
    }
    *asc = a;
    *desc = d;
    return true;
}

int JZSoftwareFontEngine::textWidth(const std::string& text, const JZFont& font)
{
    if (text.empty())
        return 0;

    // 缓存键用 std::string 全长拼: 曾用 char[1024] 定长缓冲, 超长文本被截断后
    // 尾部不同的串会撞到同一条宽度缓存 (实测 1100 字符的 'a' / 'W' 末位得到同一宽度)。
    const std::string key = font.family() + "|" + std::to_string(font.size()) +
                            "|" + std::to_string(font.style()) + "|" + text;
    {
        std::lock_guard<std::mutex> g(m_d->mutex);
        auto it = m_d->widths.find(key);
        if (it != m_d->widths.end())
            return it->second;
    }

    int total = 0;
    const FontFile* ff = fontFor(font);
    if (!ff) {
        // 无字体: 按 JZFontMetrics 的估算口径给宽度 (控件照样排版, 字画成占位框)
        total = JZFontMetrics::estimateWidth(text, font.size() > 0 ? font.size() : 12);
    } else {
        const int px = font.size() > 0 ? font.size() : 12;
        const float scale = stbtt_ScaleForPixelHeight(&ff->info, (float)px);
        int prevGlyph = -1;
        const FontFile* prevFont = nullptr;
        Utf8Walker walk{ text, 0 };
        while (!walk.done()) {
            const char32_t cp = walk.next();
            // 逐码点回退: 默认字体没有该字形时 (如 CJK), 换含有该字形的字体测宽。
            const FontFile* use = fontForCodepoint((int)cp, ff);
            if (!use)
                use = ff;
            const float useScale = (use == ff)
                ? scale
                : stbtt_ScaleForPixelHeight(&use->info, (float)px);
            const int glyph = stbtt_FindGlyphIndex(&use->info, (int)cp);
            if (glyph <= 0)
                continue;
            int adv = 0, lsb = 0;
            stbtt_GetGlyphHMetrics(&use->info, glyph, &adv, &lsb);
            // kerning 只在相邻字形来自**同一字体表**时才有意义 (跨字体字形索引不通用)
            if (prevGlyph >= 0 && prevFont == use)
                adv += stbtt_GetGlyphKernAdvance(&use->info, prevGlyph, glyph);
            total += (int)std::lround((float)adv * useScale);
            prevGlyph = glyph;
            prevFont = use;
        }
        std::lock_guard<std::mutex> g(m_d->mutex);
        if (m_d->widths.size() > 4096)
            m_d->widths.clear();
        m_d->widths[key] = total;
    }
    return total;
}

int JZSoftwareFontEngine::textHeight(const JZFont& font)
{
    int asc = 0, desc = 0;
    if (!lineMetrics(font, &asc, &desc))
        return (font.size() > 0 ? font.size() : 12) + 4;      // 与 JZFontMetrics 兜底同口径
    const int h = asc + desc;
    return h > 0 ? h : (font.size() > 0 ? font.size() : 12);
}

int JZSoftwareFontEngine::ascent(const JZFont& font)
{
    int asc = 0, desc = 0;
    if (!lineMetrics(font, &asc, &desc))
        return textHeight(font) * 4 / 5;
    return asc;
}

int JZSoftwareFontEngine::descent(const JZFont& font)
{
    int asc = 0, desc = 0;
    if (!lineMetrics(font, &asc, &desc))
        return textHeight(font) - ascent(font);
    return desc;
}

int JZSoftwareFontEngine::internalLeading(const JZFont& font)
{
    int asc = 0, desc = 0;
    if (!lineMetrics(font, &asc, &desc))
        return 0;
    // 行内多余的空白 (字形之上的留白): 行高按 1.2em 估, 差值即 internalLeading。
    const int px = font.size() > 0 ? font.size() : 12;
    return std::max(0, px * 6 / 5 - asc - desc);
}

// ---- 后端文本栅格化专用 ----
bool JZSoftwareFontEngine::beginText(const JZFont& font, float* scale,
                                     int* asc, int* desc, int* lineHeight)
{
    const FontFile* ff = fontFor(font);
    if (!ff)
        return false;
    const int px = font.size() > 0 ? font.size() : 12;
    const float sc = stbtt_ScaleForPixelHeight(&ff->info, (float)px);
    if (scale)
        *scale = sc;
    int a = 0, d = 0;
    lineMetrics(font, &a, &d);
    if (asc)  *asc  = a;
    if (desc) *desc = d;
    if (lineHeight)
        *lineHeight = (a + d) > 0 ? (a + d) : (px * 6 / 5);
    return true;
}

bool JZSoftwareFontEngine::glyphBox(const JZFont& font, int codepoint, int* adv,
                                    int* ix0, int* iy0, int* ix1, int* iy1)
{
    const FontFile* ff0 = fontFor(font);
    if (!ff0)
        return false;
    // 逐码点回退: 默认字体没有该字形时 (如 CJK), 换含有该字形的字体。
    const FontFile* ff = fontForCodepoint(codepoint, ff0);
    if (!ff)
        ff = ff0;
    const int px = font.size() > 0 ? font.size() : 12;
    const float scale = stbtt_ScaleForPixelHeight(&ff->info, (float)px);
    const int glyph = stbtt_FindGlyphIndex(&ff->info, codepoint);
    if (glyph <= 0)
        return false;
    int aw = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(&ff->info, glyph, &aw, &lsb);
    // ⚠ stb 的 y 轴向上为正 (基线=0, 字形顶 y 更大); 屏幕坐标 y 向下为正。
    //   所以顶边界 = -y1*scale (负 = 基线之上), 底边界 = -y0*scale。
    //   不取反的话字形整体画到基线下方 (垂直居中偏低 ~1em)。
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (!stbtt_GetGlyphBox(&ff->info, glyph, &x0, &y0, &x1, &y1))
        x0 = y0 = x1 = y1 = 0;
    if (adv) *adv = (int)std::lround((float)aw * scale);
    if (ix0) *ix0 = (int)std::floor((float)x0 * scale);
    if (iy0) *iy0 = (int)std::floor((float)(-y1) * scale);   // 顶 (基线之上为负)
    if (ix1) *ix1 = (int)std::ceil((float)x1 * scale);
    if (iy1) *iy1 = (int)std::ceil((float)(-y0) * scale);   // 底
    return true;
}

bool JZSoftwareFontEngine::rasterizeGlyph(const JZFont& font, int codepoint,
                                          uint8_t* buf, int w, int h, int stride)
{
    if (!buf || w <= 0 || h <= 0)
        return false;
    const FontFile* ff0 = fontFor(font);
    if (!ff0)
        return false;
    // 逐码点回退: 默认字体没有该字形时 (如 CJK), 换含有该字形的字体。
    const FontFile* ff = fontForCodepoint(codepoint, ff0);
    if (!ff)
        ff = ff0;
    const int px = font.size() > 0 ? font.size() : 12;
    const float scale = stbtt_ScaleForPixelHeight(&ff->info, (float)px);
    const int glyph = stbtt_FindGlyphIndex(&ff->info, codepoint);
    if (glyph <= 0)
        return false;
    int gw = 0, gh = 0, xoff = 0, yoff = 0;
    unsigned char* bmp = stbtt_GetGlyphBitmap(&ff->info, scale, scale, glyph,
                                              &gw, &gh, &xoff, &yoff);
    if (!bmp)
        return false;
    std::memset(buf, 0, (size_t)stride * (size_t)h);
    for (int y = 0; y < gh && y < h; ++y)
        std::memcpy(buf + (size_t)y * stride, bmp + (size_t)y * gw,
                    std::min((size_t)gw, (size_t)stride));
    stbtt_FreeBitmap(bmp, ff->info.userdata);
    return true;
}

// ============================================================================
// JZSoftwareFontEngine: 构造 / scanFonts / glyphIndexFor / kerningFor
// (匿名 namespace 已在 edgeFn 之后闭合, 以下都是文件级命名空间)
// ============================================================================

// 进程级共享字体表的定义 (见上面 fontFor 的注释; 存 vector 本体防指针失效)。
namespace {
std::vector<FontFile>& g_fontStore()
{
    static std::vector<FontFile> store;
    return store;
}
} // namespace

JZSoftwareFontEngine::JZSoftwareFontEngine()
    : m_d(new Impl)
{
    // 进程级共享字体表: 只扫一次盘 (所有引擎实例共用)。
    static std::once_flag once;
    std::call_once(once, [] {
        std::vector<std::string> files;
        scanFontDir("/usr/share/fonts", files, 0);
        scanFontDir("/usr/local/share/fonts", files, 0);
        if (const char* home = std::getenv("HOME"))
            scanFontDir(std::string(home) + "/.fonts", files, 0);

        std::vector<FontFile> opened;
        opened.reserve(files.size());
        for (const std::string& path : files) {
            FontFile ff;
            ff.path = path;
            FILE* fp = std::fopen(path.c_str(), "rb");
            if (!fp)
                continue;
            std::fseek(fp, 0, SEEK_END);
            const long sz = std::ftell(fp);
            std::fseek(fp, 0, SEEK_SET);
            if (sz > 0) {
                ff.data.resize((size_t)sz);
                if (std::fread(ff.data.data(), 1, (size_t)sz, fp) != (size_t)sz)
                    ff.data.clear();
            }
            std::fclose(fp);
            if (ff.data.empty())
                continue;
            int faceIndex = 0;    // TTC: 取第 0 个 face (NotoSansCJK 的第 0 个 face 已覆盖 CJK 全量)
            ff.info = stbtt_fontinfo();
            if (!stbtt_InitFont(&ff.info, ff.data.data(),
                                stbtt_GetFontOffsetForIndex(ff.data.data(), faceIndex))) {
                ff.ok = false;
            } else {
                ff.ok = true;
                // 族名: 优先 name 表, 失败退回文件名猜测 (familyGuessFromPath)。
                char nameBuf[128];
                int len = stbtt_GetFontNameDefault(&ff.info, nameBuf, sizeof(nameBuf));
                if (len > 0 && len < (int)sizeof(nameBuf))
                    ff.family = familyKey(std::string(nameBuf, (size_t)len));
                if (ff.family.empty())
                    ff.family = familyGuessFromPath(path);
            }
            opened.push_back(std::move(ff));
        }

        std::vector<FontFile>& store = g_fontStore();
        store = std::move(opened);
        g_fonts = store.data();
        g_fontsSize = store.size();
    });
    m_d->scanned = true;
}

JZSoftwareFontEngine::~JZSoftwareFontEngine()
{
    // 撤销注册只清"注册的就是我"的情况 (见 JZFontMetrics::currentEngine 的注释)。
    if (JZFontMetrics::currentEngine() == this)
        JZFontMetrics::setEngine(nullptr);
    delete m_d;
    m_d = nullptr;
}

void JZSoftwareFontEngine::scanFonts() const
{
    // 字体表是进程级共享的 (见构造函数): 这里只需保证"已经扫过"。
    m_d->scanned = true;
}

int JZSoftwareFontEngine::glyphIndexFor(int codepoint, const JZFont& font) const
{
    const FontFile* ff = fontFor(font);
    if (!ff)
        return 0;
    // 逐码点回退: 默认字体没有该字形时 (如 CJK), 换含有该字形的字体。
    const FontFile* use = fontForCodepoint(codepoint, ff);
    if (!use)
        use = ff;
    return stbtt_FindGlyphIndex(&use->info, codepoint);
}

int JZSoftwareFontEngine::kerningFor(const JZFont& font, int g1, int g2, float scale) const
{
    const FontFile* ff = fontFor(font);
    if (!ff)
        return 0;
    return (int)std::lround((float)stbtt_GetGlyphKernAdvance(&ff->info, g1, g2) * scale);
}

// ============================================================================
// JZSoftwareBackend: 生命周期 / init / render / 取帧
// ============================================================================

namespace {

// ---- 进程级字体引擎 (对称 JZD2DBackend::acquireFontEngine) ----
// 字体度量引擎必须早于任何 UI 构造/布局注册 (否则首次布局只能用 estimateWidth 估算,
// 控件被系统性定窄)。虚拟桌面的窗口线程也会 create/destroy 后端, 所以带引用计数与锁。
JZSoftwareFontEngine* g_fontEngine = nullptr;
int g_fontEngineRefs = 0;
std::mutex g_fontEngineLock;

bool ensureFontEngine()
{
    std::lock_guard<std::mutex> lock(g_fontEngineLock);
    if (!g_fontEngine) {
        g_fontEngine = new JZSoftwareFontEngine();
        // 注册进 JZFontMetrics: 控件测宽与后端画字同源 (见头文件注释)。
        JZFontMetrics::setEngine(g_fontEngine);
    }
    ++g_fontEngineRefs;
    return true;
}

void dropFontEngine()
{
    std::lock_guard<std::mutex> lock(g_fontEngineLock);
    if (g_fontEngineRefs > 0)
        --g_fontEngineRefs;
    if (g_fontEngineRefs == 0 && g_fontEngine) {
        delete g_fontEngine;
        g_fontEngine = nullptr;
    }
}

} // namespace

// 进程级申请/释放 (JZDriver::init/deinit 用; 见 JZSoftwareBackend.h 注释)。
bool JZSoftwareFontEngine::acquireFontEngine()
{
    return ensureFontEngine();
}

void JZSoftwareFontEngine::releaseFontEngine()
{
    dropFontEngine();
}

// ============================================================================
// JZSoftwareBackend: Impl (帧缓冲 + 回放状态)
// ============================================================================
struct JZSoftwareBackend::Impl
{
    // 帧缓冲: 32bppPARGB (内存 B,G,R,A, RGB 预乘) —— 与 JZPixmapWin32 同口径
    std::vector<uint8_t> pixels;
    unsigned physW = 0;
    unsigned physH = 0;
    JZDisplayDevice* device = nullptr;
    bool ready = false;
    // 离屏合成时替代 device->scale() 的缩放 (renderToImage 传进来的 scale)
    float imageScale = 1.0f;
    bool hasImageTarget = false;
    // 本实例持有一份进程级字体引擎引用 (init 成功 -> destroy 释放, 严格对称)
    bool fontEngineHeld = false;

    // 注册的外部绘制回调 (backend-neutral; 只作用于 ShaderTask)
    std::map<JZShaderId, JZDrawFunc> drawFuncs;

    // 当前回放流 (replayLayerInCurrentStream 期间有效; 立即模式 JZPainter 靠它
    // 把嵌套绘制流回放到同一块帧缓冲上)
    bool inReplay = false;
    bool nestedReplay = false;

    // 字形缓存: 键 = "family|size|style|codepoint"。
    // 字形按码点直接栅格化并缓存 (不走 stb 的 texture-baking 图集): 排版要在绘制前
    // 就知道每个码点的步进宽, 而 stb 的图集 API 只给"贴到哪儿"的 quad。
    std::vector<GlyphBitmap> glyphs;
    std::map<std::string, size_t> glyphIndex;

    void release()
    {
        glyphs.clear();
        glyphIndex.clear();
        drawFuncs.clear();
        pixels.clear();
        physW = physH = 0;
        device = nullptr;
        ready = false;
        inReplay = false;
        nestedReplay = false;
    }
};

// ---- 生命周期 ----
JZSoftwareBackend::JZSoftwareBackend()
    : m_d(new Impl)
{
}

JZSoftwareBackend::~JZSoftwareBackend()
{
    destroy();
    delete m_d;
    m_d = nullptr;
}

JZRenderBackend* jzCreateSoftwareRenderBackend()
{
    return new JZSoftwareBackend();
}

bool JZSoftwareBackend::addDrawFunc(JZShaderId id, JZDrawFunc func)
{
    if (!m_d || !func || id <= JZShaderTexture)
        return false;
    m_d->drawFuncs[id] = func;
    return true;
}

void JZSoftwareBackend::removeDrawFunc(JZShaderId id)
{
    if (m_d)
        m_d->drawFuncs.erase(id);
}

bool JZSoftwareBackend::init(JZDisplayDevice* device, void* target,
                             unsigned physicalW, unsigned physicalH)
{
    (void)target;      // headless: 窗口目标与离屏目标是同一块 CPU 帧缓冲
    if (!m_d || physicalW == 0 || physicalH == 0)
        return false;

    Impl& d = *m_d;
    if (d.ready && d.physW == physicalW && d.physH == physicalH) {
        d.device = device;   // 同尺寸复用时登记目标 (帧缓冲内容保留)
        return true;
    }

    d.device = device;
    d.physW = physicalW;
    d.physH = physicalH;
    d.pixels.assign((size_t)physicalW * physicalH * 4, 0);
    d.ready = true;

    if (!ensureFontEngine())
        return false;
    d.fontEngineHeld = true;
    return true;
}

void JZSoftwareBackend::destroy()
{
    if (!m_d)
        return;
    Impl& d = *m_d;
    if (d.fontEngineHeld) {
        d.fontEngineHeld = false;
        dropFontEngine();
    }
    d.release();
}

void JZSoftwareBackend::resizeSwapChain(unsigned physicalW, unsigned physicalH)
{
    if (!m_d || physicalW == 0 || physicalH == 0)
        return;
    if ((unsigned)m_d->physW == physicalW && (unsigned)m_d->physH == physicalH)
        return;
    // 尺寸变了: 整块重建 (内容与旧尺寸不再对应, 由调用方重画一帧)
    m_d->physW = physicalW;
    m_d->physH = physicalH;
    m_d->pixels.assign((size_t)physicalW * physicalH * 4, 0);
}

void JZSoftwareBackend::rebuildFonts()
{
    // 字形位图按"字号"缓存: DPI 变了必须整表作废, 否则字还是旧字号的位图。
    if (!m_d)
        return;
    m_d->glyphs.clear();
    m_d->glyphIndex.clear();
}

JZSize JZSoftwareBackend::targetSize() const
{
    if (!m_d)
        return JZSize();
    const float s = (m_d->device && m_d->device->scale() > 0.0f)
        ? m_d->device->scale() : 1.0f;
    return JZSize((int)std::lround((double)m_d->physW / (double)s),
                  (int)std::lround((double)m_d->physH / (double)s));
}

bool JZSoftwareBackend::snapshot(JZImage& out)
{
    out = JZImage();
    if (!m_d || !m_d->ready || m_d->pixels.empty())
        return false;
    const int w = (int)m_d->physW;
    const int h = (int)m_d->physH;
    std::vector<uint8_t> rgba((size_t)w * h * 4);
    const uint8_t* src = m_d->pixels.data();
    const uint8_t* tbl = unpremulTable();
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = src + (size_t)y * (size_t)w * 4;
        uint8_t* dst = rgba.data() + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; ++x) {
            const uint8_t b = row[x * 4 + 0];
            const uint8_t g = row[x * 4 + 1];
            const uint8_t r = row[x * 4 + 2];
            const uint8_t a = row[x * 4 + 3];
            dst[x * 4 + 0] = tbl[a * 256 + r];
            dst[x * 4 + 1] = tbl[a * 256 + g];
            dst[x * 4 + 2] = tbl[a * 256 + b];
            dst[x * 4 + 3] = a;
        }
    }
    out = JZImage::fromRGBA(rgba.data(), w, h);
    return !out.isNull();
}

const uint8_t* JZSoftwareBackend::targetPixels(int& w, int& h, int& stride) const
{
    w = h = stride = 0;
    if (!m_d || !m_d->ready || m_d->pixels.empty())
        return nullptr;
    w = (int)m_d->physW;
    h = (int)m_d->physH;
    stride = (int)m_d->physW * 4;
    return m_d->pixels.data();
}

// 帧缓冲 -> 显示位图(零拷贝)。像素格式(BGRA 预乘)只在本文件与 linux/JZPixmapSoftware.cpp
// 里出现, 框架侧拿到的只是一个只读 JZPixmap。
bool JZSoftwareBackend::targetPixmap(JZPixmap& out) const
{
    out = JZPixmap();
    int w = 0, h = 0, stride = 0;
    const uint8_t* px = targetPixels(w, h, stride);
    if (!px || w <= 0 || h <= 0 || stride != w * 4)
        return false;

    if (!m_targetData || m_targetBase != px ||
        m_targetData->width() != w || m_targetData->height() != h) {
        m_targetData = JZPixmapAccess::wrapPacked(w, h, px).data();
        m_targetBase = px;
    }
    // 同一块缓冲每帧被重画: 对象地址稳定、内容在变 -> 靠版本号让纹理缓存重传
    JZPixmapAccess::bumpRevision(m_targetData.get());
    out = JZPixmap::fromData(m_targetData);
    return true;
}

bool JZSoftwareBackend::renderToImage(JZImage& image, JZLayer* layer, float scale)
{
    if (image.isNull() || !layer)
        return false;
    const int w = image.width();
    const int h = image.height();
    if (w <= 0 || h <= 0)
        return false;

    Impl& d = *m_d;
    // 本实例是**纯离屏**后端 (init 时 device == nullptr, 即 jzRenderLayerToImage 的
    // 线程级复用后端) 且尺寸一致 => 直接用它; 否则另开一次性后端。
    // ⚠ 不能复用窗口/设备的后端 (device != nullptr): replayIntoImage 会往它的帧缓冲里
    //   铺 image 内容再回放, 复用会把该设备当前画面冲掉 (与 D2D 后端的 offscreen 判定同款)。
    JZSoftwareBackend* tmp = nullptr;
    if (!d.ready || d.device != nullptr || (int)d.physW != w || (int)d.physH != h) {
        tmp = new JZSoftwareBackend();
        if (!tmp->init(nullptr, nullptr, (unsigned)w, (unsigned)h) || !tmp->m_d) {
            delete tmp;
            return false;
        }
    }
    Impl& use = tmp ? *tmp->m_d : d;
    use.imageScale = scale > 0.0f ? scale : 1.0f;
    use.hasImageTarget = true;
    const bool ok = replayIntoImage(use, image, layer);
    use.hasImageTarget = false;
    delete tmp;
    return ok;
}

// 把 image 现有内容铺进帧缓冲 -> 回放 -> 反写回 image (与 D2D 的 renderLayerIntoImage 同款)。
bool JZSoftwareBackend::replayIntoImage(Impl& d, JZImage& image, JZLayer* layer)
{
    if (!d.ready || !layer || image.isNull())
        return false;
    const int w = (int)d.physW;
    const int h = (int)d.physH;
    const std::shared_ptr<JZImageData> data = image.data();
    uint8_t* imgPixels = data ? data->pixels() : nullptr;
    if (!imgPixels || d.pixels.size() != (size_t)w * h * 4)
        return false;

    // image 是 RGBA8888 非预乘; 帧缓冲要预乘 BGRA
    const uint8_t* ptbl = premulTable();
    for (int y = 0; y < h; ++y) {
        const uint8_t* srcRow = imgPixels + (size_t)y * (size_t)w * 4;
        uint8_t* dst = d.pixels.data() + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; ++x) {
            const uint8_t r = srcRow[x * 4 + 0];
            const uint8_t g = srcRow[x * 4 + 1];
            const uint8_t b = srcRow[x * 4 + 2];
            const uint8_t a = srcRow[x * 4 + 3];
            dst[x * 4 + 0] = ptbl[a * 256 + b];
            dst[x * 4 + 1] = ptbl[a * 256 + g];
            dst[x * 4 + 2] = ptbl[a * 256 + r];
            dst[x * 4 + 3] = a;
        }
    }

    const bool ok = replayLayer(d, layer);

    const uint8_t* tbl = unpremulTable();
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = d.pixels.data() + (size_t)y * (size_t)w * 4;
        uint8_t* dstRow = imgPixels + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; ++x) {
            const uint8_t b = row[x * 4 + 0];
            const uint8_t g = row[x * 4 + 1];
            const uint8_t r = row[x * 4 + 2];
            const uint8_t a = row[x * 4 + 3];
            dstRow[x * 4 + 0] = tbl[a * 256 + r];
            dstRow[x * 4 + 1] = tbl[a * 256 + g];
            dstRow[x * 4 + 2] = tbl[a * 256 + b];
            dstRow[x * 4 + 3] = a;
        }
    }
    return ok;
}

void JZSoftwareBackend::render(JZLayer* layer)
{
    if (!m_d)
        return;
    Impl& d = *m_d;
    if (!d.ready || !layer) {
        if (layer)
            layer->clearTasks();
        return;
    }
    replayLayer(d, layer);
    layer->clearTasks();
}

void JZSoftwareBackend::replayLayerInCurrentStream(JZLayer* layer)
{
    if (!m_d || !m_d->inReplay || m_d->nestedReplay || !layer)
        return;
    m_d->nestedReplay = true;
    replayLayer(*m_d, layer);
    m_d->nestedReplay = false;
}

// ============================================================================
// Rasterizer: 一次回放的全部状态与光栅原语
// ============================================================================
// ⚠ 必须定义在 replayLayer() **之前**: 成员函数体虽然放在结构体之后, 但
//   结构体本身要先完整可见 (replayLayer 里要 new 它)。
struct JZSoftwareBackend::Rasterizer
{
    JZSoftwareBackend* owner;
    Impl* d;
    float scale;                    // 逻辑像素 -> 物理像素 (DPI 缩放)
    uint8_t* W = nullptr;           // 帧缓冲 (预乘 BGRA)
    int Wpx = 0, Hpx = 0;

    StreamState st;
    std::vector<StreamState> stack;
    std::map<JZShaderId, JZDrawFunc> drawFuncs;
    // 缓存 (const 成员函数里要写): 字形表/字形索引/kerning 表都是"一次回放内
    // 跨调用复用"的性能缓存, 逻辑上不属于绘制流状态。
    mutable std::vector<GlyphBitmap> glyphs;
    mutable std::map<std::string, size_t> glyphIndex;
    mutable std::map<std::string, int> kernCache;   // family|size|g1|g2 -> 字距调整 (物理像素)

    Rasterizer(JZSoftwareBackend* self, Impl* impl, float sc)
        : owner(self), d(impl), scale(sc)
    {
        W = d->pixels.empty() ? nullptr : d->pixels.data();
        Wpx = (int)d->physW;
        Hpx = (int)d->physH;
        drawFuncs = d->drawFuncs;
        glyphs.swap(d->glyphs);            // 字形缓存跨帧复用 (见 rebuildFonts 的作废)
        glyphIndex.swap(d->glyphIndex);
        st.clip = JZRect(0, 0, Wpx > 0 ? Wpx : 1, Hpx > 0 ? Hpx : 1);
        // 字体引擎: 取 JZFontMetrics 当前注册的引擎 (与测宽同源), 由 replayLayer 填入。
        st.fontEngine = dynamic_cast<JZSoftwareFontEngine*>(
            JZFontMetrics::currentEngine());
    }

    ~Rasterizer()
    {
        d->glyphs.swap(glyphs);
        d->glyphIndex.swap(glyphIndex);
    }

    void replay(JZLayer* layer)
    {
        d->inReplay = true;
        for (const auto& task : layer->tasks())
            replayTask(task);
        d->inReplay = false;
    }

    // ---- 成员函数声明 (定义见本结构体之后) ----
    void replayTask(const std::shared_ptr<JZDrawTask>& t);
    void fillWithBrush(const std::vector<std::vector<std::pair<float,float>>>& polys,
                       const JZBrush& brush, uint8_t opacity, bool evenOdd) const;
    void fillGradientPolygon(const std::vector<std::vector<std::pair<float,float>>>& polys,
                             const std::vector<JZGradientStop>& stops, uint8_t opacity,
                             bool radial,
                             float ax, float ay, float bx, float by,
                             float cx, float cy, float rx, float ry,
                             bool evenOdd) const;
    uint8_t opaForOpacity(uint8_t opacity) const;
    uint32_t sampleGradient(const std::vector<std::pair<float,uint32_t>>& table,
                            float t) const;
    void drawArc(const JZArcTask& t) const;
    void drawVertexBatch(const JZVertexBatchTask& t, uint8_t taskOpacity) const;
    void drawImageTask(const JZImageTask& t, uint8_t opacity) const;
    void drawPixmapTask(const JZPixmapTask& t, uint8_t opacity) const;
    void blitPixels(const uint8_t* src, int sw, int sh, const JZRect& area,
                    const JZRect& source, bool smooth, uint8_t opacity, bool tile,
                    bool physicalArea = false) const;
    void sampleSource(const uint8_t* src, int stridePx, int ox, int oy, int sw, int sh,
                      float fx, float fy, bool smooth, uint8_t out[4]) const;
    void blitPixmap(const std::shared_ptr<JZPixmapData>& pm,
                    const std::vector<std::pair<float,float>>& poly,
                    bool tile, uint8_t opacity, bool smooth,
                    const JZRect* clipRect) const;
    void drawPathTask(const JZPathTask& t, uint8_t opacity) const;
    void strokePolyline(const std::vector<std::pair<float,float>>& pts, float w) const;
    void drawTextTask(const JZTextTask& t, uint8_t opacity) const;
    void layoutText(const JZTextTask& t, const JZFont& font, int px,
                    float asc, float desc, std::vector<TextLine>& out) const;
    void drawTextLine(const TextLine& ln, const JZFont& font, uint32_t premul,
                      float gscale, bool hasFont) const;
    int stbGlyphIndex(const JZFont& font, int codepoint) const;
    int kerningFor(const JZFont& font, int g1, int g2, float scale) const;
    const GlyphBitmap* glyphBitmap(const JZFont& font, int codepoint) const;

    // ---- 内联光栅原语 (成员函数体, 就在类内) ----
    // ---- 像素写入 (预乘 BGRA, SourceOver) ----
    inline void blend(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                      float coverage = 1.0f) const
    {
        if (!W || x < 0 || y < 0 || x >= Wpx || y >= Hpx || a == 0)
            return;
        const float cv = coverage > 1.0f ? 1.0f : (coverage < 0.0f ? 0.0f : coverage);
        const float sa = ((float)a / 255.0f) * cv;
        if (sa <= 0.0f)
            return;
        uint8_t* p = W + (size_t)y * (size_t)Wpx * 4 + (size_t)x * 4;
        const float da = (float)p[3] / 255.0f;
        const float outA = sa + da * (1.0f - sa);
        if (outA <= 0.0f) {
            p[0] = p[1] = p[2] = p[3] = 0;
            return;
        }
        const float inv = 1.0f / outA;
        // 源是**预乘**色 (blitPixels 的约定: 调用方已按 alpha 预乘), 目标也是预乘 ——
        // 直接做预乘 SourceOver, **不再二次乘 sa** (否则半透明源被双重衰减)。
        const float sr = (float)r / 255.0f;
        const float sg = (float)g / 255.0f;
        const float sb = (float)b / 255.0f;
        const float dr = (float)p[2] / 255.0f * da;
        const float dg = (float)p[1] / 255.0f * da;
        const float db = (float)p[0] / 255.0f * da;
        p[2] = clamp255((sr + dr * (1.0f - sa)) * inv * 255.0f);
        p[1] = clamp255((sg + dg * (1.0f - sa)) * inv * 255.0f);
        p[0] = clamp255((sb + db * (1.0f - sa)) * inv * 255.0f);
        p[3] = clamp255(outA * 255.0f);
    }

    // 带覆盖率的纯色写入 (渐变/字形/贴图共用)
    inline void blendPremul(int x, int y, uint32_t premul, float coverage) const
    {
        if (!W || coverage <= 0.0f)
            return;
        const uint8_t a = (uint8_t)((premul >> 24) & 0xFFu);
        blend(x, y, (uint8_t)((premul >> 16) & 0xFFu), (uint8_t)((premul >> 8) & 0xFFu),
              (uint8_t)(premul & 0xFFu), a, coverage);
    }

    // ---- 裁剪 (显示坐标的轴对齐矩形; 逻辑坐标 -> 物理像素 = * scale) ----
    // 与 D2D 后端 SetDpi 等效: clip 存的是窗口逻辑坐标 (JZPainter 构造时 mapTo(window)),
    // 这里换算到物理像素; 落在目标外来/越界的部分钳到帧缓冲内。
    inline int clipL() const
    {
        if (st.clip.isEmpty()) return 0;
        return std::max(0, (int)std::floor((double)st.clip.x() * scale));
    }
    inline int clipT() const
    {
        if (st.clip.isEmpty()) return 0;
        return std::max(0, (int)std::floor((double)st.clip.y() * scale));
    }
    inline int clipR() const
    {
        if (st.clip.isEmpty()) return Wpx;
        const int r = (int)std::ceil((double)(st.clip.x() + st.clip.width()) * scale);
        return std::min(Wpx, r);
    }
    inline int clipB() const
    {
        if (st.clip.isEmpty()) return Hpx;
        const int b = (int)std::ceil((double)(st.clip.y() + st.clip.height()) * scale);
        return std::min(Hpx, b);
    }

    // 逻辑点 -> 物理像素: 世界变换 = Scale(s)·Translate(ox,oy)·matrix
    void worldPoint(double lx, double ly, float& ox, float& oy) const
    {
        double dx = 0, dy = 0;
        st.transform.map(lx, ly, dx, dy);
        ox = (float)((dx + st.ox) * scale);
        oy = (float)((dy + st.oy) * scale);
    }

    // ---- 多边形填充 (扫描线 + 每像素 4 水平子采样) ----
    struct Edge
    {
        float x0 = 0, y0 = 0, y1 = 0;
        float invSlope = 0.0f;
        float winding = 0.0f;     // ±1 (nonzero 规则的累计量)
    };

    // 从**多个子路径**收集扫描线边 (每个子路径各自闭合; 不能把所有子路径首尾拼成一条
    // 折线 —— 那样会多出连接边, evenodd/nonzero 的洞会被填掉, 见 SVG path 测试)。
    void collectEdges(const std::vector<std::vector<std::pair<float,float>>>& polys,
                      std::vector<Edge>& edges,
                      float& minX, float& minY, float& maxX, float& maxY) const
    {
        minX = minY = 1e30f;
        maxX = maxY = -1e30f;
        for (const auto& poly : polys) {
            if (poly.size() < 2)
                continue;
            for (size_t i = 0; i < poly.size(); ++i) {
                const std::pair<float,float>& a = poly[i];
                const std::pair<float,float>& b = poly[(i + 1) % poly.size()];
                if (a.second != b.second) {
                    Edge e;
                    e.x0 = a.first;
                    e.y0 = a.second;
                    e.y1 = b.second;
                    e.invSlope = (b.first - a.first) / (b.second - a.second);
                    e.winding = (b.second > a.second) ? 1.0f : -1.0f;
                    edges.push_back(e);
                }
                minY = std::min(minY, std::min(a.second, b.second));
                maxY = std::max(maxY, std::max(a.second, b.second));
                minX = std::min(minX, std::min(a.first, b.first));
                maxX = std::max(maxX, std::max(a.first, b.first));
            }
        }
    }

    // 一行扫描线的填充区间 (x 区间): evenOdd=奇偶配对; 否则 nonzero 绕向累计非零。
    template <typename Emit>
    void rowSpans(const std::vector<Edge>& edges, int y, bool evenOdd, Emit&& emit) const
    {
        const float py = (float)y + 0.5f;
        std::vector<std::pair<float,float>> hits;
        for (const Edge& e : edges) {
            if ((py >= e.y0 && py < e.y1) || (py >= e.y1 && py < e.y0))
                hits.push_back({ e.x0 + e.invSlope * (py - e.y0), e.winding });
        }
        if (hits.empty())
            return;
        std::sort(hits.begin(), hits.end());
        if (evenOdd) {
            for (size_t i = 0; i + 1 < hits.size(); i += 2)
                if (hits[i + 1].first > hits[i].first)
                    emit(hits[i].first, hits[i + 1].first);
            return;
        }
        float acc = 0.0f;
        float spanStart = 0.0f;
        bool inside = false;
        for (const auto& h : hits) {
            acc += h.second;
            const bool nowIn = std::fabs(acc) >= 0.5f;
            if (!inside && nowIn) {
                spanStart = h.first;
                inside = true;
            } else if (inside && !nowIn) {
                if (h.first > spanStart)
                    emit(spanStart, h.first);
                inside = false;
            }
        }
    }

    void fillPolygons(const std::vector<std::vector<std::pair<float,float>>>& polys,
                      uint32_t premul, bool evenOdd) const
    {
        std::vector<Edge> edges;
        float minX = 0, minY = 0, maxX = 0, maxY = 0;
        collectEdges(polys, edges, minX, minY, maxX, maxY);
        if (edges.empty())
            return;
        const int y0 = std::max(clipT(), (int)std::floor(minY));
        const int y1 = std::min(clipB(), (int)std::ceil(maxY));
        const int x0 = std::max(clipL(), (int)std::floor(minX));
        const int x1 = std::min(clipR(), (int)std::ceil(maxX));
        if (y0 >= y1 || x0 >= x1)
            return;
        for (int y = y0; y < y1; ++y) {
            rowSpans(edges, y, evenOdd, [&](float xa, float xb) {
                fillSpan(xa, xb, y, x0, x1, premul);
            });
        }
    }

    void fillPolygon(const std::vector<std::pair<float,float>>& poly,
                     uint32_t premul, bool evenOdd) const
    {
        if (poly.size() < 3)
            return;
        fillPolygons({ poly }, premul, evenOdd);
    }

    // 一行的一段 [xa,xb): 4 个水平子采样估覆盖 (抗锯齿), 覆盖 = 命中率。
    void fillSpan(float xa, float xb, int y, int x0, int x1, uint32_t premul) const
    {
        if (xb <= xa)
            return;
        const int ix0 = std::max(x0, (int)std::floor(xa));
        const int ix1 = std::min(x1, (int)std::ceil(xb));
        for (int x = ix0; x < ix1; ++x) {
            int hit = 0;
            for (int k = 0; k < 4; ++k) {
                const float sx = (float)x + ((float)k + 0.5f) * 0.25f;
                if (sx >= xa && sx < xb)
                    ++hit;
            }
            if (hit == 0)
                continue;
            blendPremul(x, y, premul, (float)hit / 4.0f);
        }
    }

    // ---- 直线 / 线段描边 (垂直偏移四边形; FlatCap 语义) ----
    void strokeSegment(float ax, float ay, float bx, float by, float w) const
    {
        if (w <= 0.0f)
            return;
        const float hw = w * 0.5f;
        std::vector<std::pair<float,float>> quad;
        const float len = std::sqrt((bx - ax) * (bx - ax) + (by - ay) * (by - ay));
        if (std::fabs(bx - ax) < 1e-6f && std::fabs(by - ay) < 1e-6f)
            return;
        if (len < 1e-6f)
            return;
        const float nx = -(by - ay) / len * hw;
        const float ny =  (bx - ax) / len * hw;
        quad.push_back({ax + nx, ay + ny});
        quad.push_back({ax - nx, ay - ny});
        quad.push_back({bx - nx, by - ny});
        quad.push_back({bx + nx, by + ny});
        fillPolygon(quad, premulColor(st.pen.color(), st.penOpacity()), false);
    }

    // 虚线图案 (物理像素): 按笔的 Style/CustomDash 生成 [实,空,实,空,...] 周期表。
    // 与 D2D 的 dash style 同语义 (Dash=3:1, Dot=1:1, DashDot=2:1:1:1, DashDotDot=3:1:1:1:1)。
    // 返回空 = 实线 (Solid)。
    std::vector<float> dashTable() const
    {
        const float w = std::max(1.0f, (float)(st.pen.width() > 0 ? st.pen.width() : 1)) * scale;
        switch (st.pen.style()) {
        // 图案按**线宽倍数**给 (与 D2D/GDI+ 的 dash style 同口径: 实段=3w, 空段=1w ...)。
        case JZPen::Dash:       return { 3.0f * w, 2.0f * w };
        case JZPen::Dot:        return { 0.1f * w, 2.0f * w };   // 圆点近似: 极短实 + 空
        case JZPen::DashDot:    return { 2.0f * w, 1.0f * w, 0.1f * w, 2.0f * w };
        case JZPen::DashDotDot: return { 3.0f * w, 1.0f * w, 0.1f * w, 1.0f * w, 0.1f * w, 2.0f * w };
        case JZPen::CustomDash: {
            std::vector<float> out;
            for (double v : st.pen.dashPattern())
                out.push_back((float)(v > 0.0 ? v : 0.01) * w);
            if (out.size() < 2)
                return std::vector<float>();          // 不足一对 -> 实线
            if (out.size() % 2)
                out.push_back(0.01f * w);             // 奇数段补极短"空" (与 D2D 同款)
            return out;
        }
        case JZPen::Solid:
        default:
            return std::vector<float>();
        }
    }

    // 按虚线图案描一条线段: 沿 (a->b) 方向按图案分段, 实线段各画一个四边形。
    void strokeSegmentDashed(float ax, float ay, float bx, float by, float w) const
    {
        const std::vector<float> pat = dashTable();
        if (pat.empty()) {
            strokeSegment(ax, ay, bx, by, w);
            return;
        }
        const float len = std::sqrt((bx - ax) * (bx - ax) + (by - ay) * (by - ay));
        if (len < 1e-6f)
            return;
        const float ux = (bx - ax) / len, uy = (by - ay) / len;
        float t = 0.0f;
        bool on = true;                    // 图案首段是"实"
        size_t pi = 0;
        while (t < len) {
            const float segLen = pat[pi % pat.size()];
            const float end = std::min(len, t + segLen);
            if (on) {
                const float hw = w * 0.5f;
                const float nx = -uy * hw, ny = ux * hw;
                const float x0 = ax + ux * t,  y0 = ay + uy * t;
                const float x1 = ax + ux * end, y1 = ay + uy * end;
                std::vector<std::pair<float,float>> quad;
                quad.push_back({x0 + nx, y0 + ny});
                quad.push_back({x0 - nx, y0 - ny});
                quad.push_back({x1 - nx, y1 - ny});
                quad.push_back({x1 + nx, y1 + ny});
                fillPolygon(quad, premulColor(st.pen.color(), st.penOpacity()), false);
            }
            t = end;
            on = !on;
            ++pi;
        }
    }

    static uint32_t premulColor(const JZColor& c, uint8_t opacity)
    {
        const int a = ((int)c.alpha() * (int)opacity + 127) / 255;
        const uint8_t pa = (uint8_t)a;
        return ((uint32_t)pa << 24) |
               ((uint32_t)((c.red()   * pa + 127) / 255) << 16) |
               ((uint32_t)((c.green() * pa + 127) / 255) << 8) |
               (uint32_t)((c.blue()   * pa + 127) / 255);
    }

    // ---- 描边矩形 / 圆角矩形 ----
    void drawBorderRect(const JZRect& area, int radius) const
    {
        const float w = std::max(0.0f, (float)(st.pen.width() > 0 ? st.pen.width() : 1)) * scale;
        if (w <= 0.0f)
            return;
        const float hw = w * 0.5f;
        float x0, y0, x1, y1;
        worldPoint(area.x(), area.y(), x0, y0);
        worldPoint(area.x() + area.width(), area.y() + area.height(), x1, y1);
        // 与 D2D/GDI+ 同口径: 内缩半笔宽 (描边外缘恰好贴合像素矩形外圈)
        x0 += hw; y0 += hw; x1 -= hw; y1 -= hw;
        if (x1 < x0) std::swap(x0, x1);
        if (y1 < y0) std::swap(y0, y1);

        if (radius > 0) {
            const float maxR = std::min((x1 - x0) * 0.5f, (y1 - y0) * 0.5f);
            const float r = std::min((float)radius * scale, std::max(0.0f, maxR));
            strokeRoundRect(x0, y0, x1, y1, r, w);
            return;
        }
        strokeSegmentDashed(x0, y0, x1, y0, w);
        strokeSegmentDashed(x1, y0, x1, y1, w);
        strokeSegmentDashed(x1, y1, x0, y1, w);
        strokeSegmentDashed(x0, y1, x0, y0, w);
    }

    static void buildRoundRectOutline(float x0, float y0, float x1, float y1, float r,
                                      int seg, std::vector<std::pair<float,float>>& out)
    {
        out.clear();
        if (r <= 0.0f) {
            out.push_back({x0, y0});
            out.push_back({x1, y0});
            out.push_back({x1, y1});
            out.push_back({x0, y1});
            return;
        }
        r = std::min(r, std::min((x1 - x0) * 0.5f, (y1 - y0) * 0.5f));
        const float cx[4] = { x1 - r, x1 - r, x0 + r, x0 + r };
        const float cy[4] = { y0 + r, y1 - r, y1 - r, y0 + r };
        const float a0[4] = { (float)(-kPi * 0.5), 0.0f, (float)(kPi * 0.5), (float)kPi };
        for (int c = 0; c < 4; ++c) {
            for (int i = 0; i <= seg; ++i) {
                const float a = a0[c] + (float)(kPi * 0.5) * ((float)i / (float)seg);
                out.push_back({ cx[c] + std::cos(a) * r, cy[c] + std::sin(a) * r });
            }
        }
    }

    // 圆角矩形描边 = 外框与内框夹出来的环 (evenodd 填充)
    void strokeRoundRect(float x0, float y0, float x1, float y1, float r, float w) const
    {
        const float hw = w * 0.5f;
        std::vector<std::pair<float,float>> poly;
        buildRoundRectOutline(x0, y0, x1, y1, r, 8, poly);
        const size_t outerCount = poly.size();
        std::vector<std::pair<float,float>> inner;
        buildRoundRectOutline(x0 + hw, y0 + hw, x1 - hw, y1 - hw,
                              std::max(0.0f, r - hw), 8, inner);
        poly.insert(poly.end(), inner.begin(), inner.end());
        (void)outerCount;
        fillPolygon(poly, premulColor(st.pen.color(), st.penOpacity()), true);
    }

    // ---- 填充椭圆 ----
    void fillEllipse(float cx, float cy, float rx, float ry, uint32_t premul) const
    {
        if (rx <= 0.0f || ry <= 0.0f)
            return;
        const int seg = 32;
        std::vector<std::pair<float,float>> poly;
        poly.reserve(seg + 1);
        for (int i = 0; i <= seg; ++i) {
            const float a = (float)(2.0 * kPi * (double)i / (double)seg);
            poly.push_back({ cx + std::cos(a) * rx, cy + std::sin(a) * ry });
        }
        fillPolygon(poly, premul, false);
    }

    // ---- 路径展平 (贝塞尔 -> 折线) ----
    void flattenPath(const JZPainterPath& path,
                     std::vector<std::vector<std::pair<float,float>>>& subpaths,
                     std::vector<std::vector<std::pair<float,float>>>& strokes) const
    {
        subpaths.clear();
        strokes.clear();
        std::vector<std::pair<float,float>> cur;
        float penX = 0, penY = 0;
        bool open = false;
        for (const JZPainterPath::Element& e : path.elements()) {
            switch (e.type) {
            case JZPainterPath::Move: {
                if (open && !cur.empty()) {
                    subpaths.push_back(cur);
                    strokes.push_back(cur);
                }
                cur.clear();
                float ox, oy;
                worldPoint(e.d[0], e.d[1], ox, oy);
                penX = ox; penY = oy;
                cur.push_back({ox, oy});
                open = true;
                break;
            }
            case JZPainterPath::Line: {
                float ox, oy;
                worldPoint(e.d[0], e.d[1], ox, oy);
                penX = ox; penY = oy;
                cur.push_back({ox, oy});
                break;
            }
            case JZPainterPath::Cubic: {
                float ox, oy;
                worldPoint(e.d[4], e.d[5], ox, oy);
                flattenCubic(penX, penY, e.d[0], e.d[1], e.d[2], e.d[3], ox, oy, cur);
                penX = ox; penY = oy;
                cur.push_back({ox, oy});
                break;
            }
            case JZPainterPath::Quad: {
                float ox, oy;
                worldPoint(e.d[2], e.d[3], ox, oy);
                flattenQuad(penX, penY, e.d[0], e.d[1], ox, oy, cur);
                penX = ox; penY = oy;
                cur.push_back({ox, oy});
                break;
            }
            case JZPainterPath::Close: {
                if (open && !cur.empty()) {
                    subpaths.push_back(cur);
                    strokes.push_back(cur);
                    cur.clear();
                }
                open = false;
                break;
            }
            }
        }
        if (open && !cur.empty()) {
            subpaths.push_back(cur);
            strokes.push_back(cur);
        }
    }

    // 控制多边形长度 / 容差 = 段数 (自适应的保守版本, 上限 64)
    void flattenCubic(float x0, float y0, float cx0, float cy0,
                      float cx1, float cy1, float x1, float y1,
                      std::vector<std::pair<float,float>>& out) const
    {
        const float dx = (cx0 - x0) + (cx1 - cx0) + (x1 - cx1);
        const float dy = (cy0 - y0) + (cy1 - cy0) + (y1 - cy1);
        const float span = std::sqrt(dx * dx + dy * dy);
        int n = (int)std::ceil(span / std::max(0.35f, scale * 0.5f));
        n = std::max(2, std::min(n, 64));
        for (int i = 1; i < n; ++i) {
            const float t = (float)i / (float)n;
            const float u = 1.0f - t;
            const float x = u*u*u*x0 + 3*u*u*t*cx0 + 3*u*t*t*cx1 + t*t*t*x1;
            const float y = u*u*u*y0 + 3*u*u*t*cy0 + 3*u*t*t*cy1 + t*t*t*y1;
            out.push_back({x, y});
        }
    }

    void flattenQuad(float x0, float y0, float cx, float cy, float x1, float y1,
                     std::vector<std::pair<float,float>>& out) const
    {
        const float dx = (cx - x0) + (x1 - cx);
        const float dy = (cy - y0) + (y1 - cy);
        const float span = std::sqrt(dx * dx + dy * dy);
        int n = (int)std::ceil(span / std::max(0.35f, scale * 0.5f));
        n = std::max(2, std::min(n, 64));
        for (int i = 1; i < n; ++i) {
            const float t = (float)i / (float)n;
            const float u = 1.0f - t;
            const float x = u*u*x0 + 2*u*t*cx + t*t*x1;
            const float y = u*u*y0 + 2*u*t*cy + t*t*y1;
            out.push_back({x, y});
        }
    }

    // ---- 顶点批三角形光栅 (JZShaderSolid; 与 Windows 端 jzRasterTriangle 同算法) ----
    void rasterTriangle(const RasterVertex& v0, const RasterVertex& v1,
                        const RasterVertex& v2) const
    {
        const float area = edgeFn(v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
        if (std::fabs(area) < 1e-6f)
            return;
        const float invArea = 1.0f / area;
        const float minX = std::min(v0.x, std::min(v1.x, v2.x));
        const float maxX = std::max(v0.x, std::max(v1.x, v2.x));
        const float minY = std::min(v0.y, std::min(v1.y, v2.y));
        const float maxY = std::max(v0.y, std::max(v1.y, v2.y));
        const int x0 = std::max(clipL(), (int)std::floor(minX));
        const int x1 = std::min(clipR(), (int)std::ceil(maxX));
        const int y0 = std::max(clipT(), (int)std::floor(minY));
        const int y1 = std::min(clipB(), (int)std::ceil(maxY));
        if (x0 >= x1 || y0 >= y1)
            return;
        for (int y = y0; y < y1; ++y) {
            const float py = (float)y + 0.5f;
            for (int x = x0; x < x1; ++x) {
                const float px = (float)x + 0.5f;
                const float w0 = edgeFn(v1.x, v1.y, v2.x, v2.y, px, py) * invArea;
                const float w1 = edgeFn(v2.x, v2.y, v0.x, v0.y, px, py) * invArea;
                const float w2 = edgeFn(v0.x, v0.y, v1.x, v1.y, px, py) * invArea;
                if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f)
                    continue;
                const float a = w0 * v0.a + w1 * v1.a + w2 * v2.a;
                if (a <= 0.0f)
                    continue;
                const float r = w0 * v0.r + w1 * v1.r + w2 * v2.r;
                const float g = w0 * v0.g + w1 * v1.g + w2 * v2.g;
                const float b = w0 * v0.b + w1 * v1.b + w2 * v2.b;
                uint8_t* p = W + (size_t)y * (size_t)Wpx * 4 + (size_t)x * 4;
                const float da = (float)p[3] / 255.0f;
                const float dr = (float)p[2] / 255.0f * da;
                const float dg = (float)p[1] / 255.0f * da;
                const float db = (float)p[0] / 255.0f * da;
                const float invA = 1.0f - a;
                const float outA = a + da * invA;
                p[2] = clamp255((r * a + dr * invA) / (outA > 0 ? outA : 1.0f) * 255.0f);
                p[1] = clamp255((g * a + dg * invA) / (outA > 0 ? outA : 1.0f) * 255.0f);
                p[0] = clamp255((b * a + db * invA) / (outA > 0 ? outA : 1.0f) * 255.0f);
                p[3] = clamp255(outA * 255.0f);
            }
        }
    }
};

// ============================================================================
// 回放: 任务流 -> CPU 光栅
// ============================================================================
bool JZSoftwareBackend::replayLayer(Impl& d, JZLayer* layer)
{
    if (!d.ready || !layer)
        return false;

    // DPI 缩放: 逻辑像素 -> 物理像素。离屏合成时用调用方给的 scale (JZPainter(image,scale))。
    const float s = d.hasImageTarget ? d.imageScale
                                     : (d.device ? d.device->scale() : 1.0f);
    const float scale = (s > 0.0f) ? s : 1.0f;

    Rasterizer rz(this, &d, scale);
    rz.replay(layer);
    return true;
}

// ============================================================================
// Rasterizer 的图元回放 (任务流 -> 光栅)
// ============================================================================
void JZSoftwareBackend::Rasterizer::replayTask(const std::shared_ptr<JZDrawTask>& t)
{
    if (!t)
        return;
    const uint8_t taskOpacity = t->opacity;
    st.penOpacityByte = taskOpacity;

    switch (t->type) {
    case JZDrawTask::Push: {
        auto* d = static_cast<const JZDrawPushTask*>(t.get());
        stack.push_back(st);
        st.pen = d->pen;
        st.brush = d->brush;
        st.font = d->font;
        st.clip = d->clip;
        st.transform = d->matrix;
        st.ox = d->ox;
        st.oy = d->oy;
        st.smooth = d->smoothPixmap;
        break;
    }
    case JZDrawTask::Pop: {
        // 只回退真实存在的 Push (多余的 Pop 必须忽略, 否则状态错乱)
        if (!stack.empty()) {
            st = stack.back();
            stack.pop_back();
        }
        break;
    }
    case JZDrawTask::Change: {
        auto* d = static_cast<const JZDrawChangeTask*>(t.get());
        if (d->pen.isSome())    st.pen = d->pen.value();
        if (d->brush.isSome())  st.brush = d->brush.value();
        if (d->font.isSome())   st.font = d->font.value();
        if (d->clip.isSome())   st.clip = d->clip.value();
        if (d->matrix.isSome()) st.transform = d->matrix.value();
        if (d->smoothPixmap.isSome()) st.smooth = d->smoothPixmap.value();
        break;
    }
    case JZDrawTask::Line: {
        auto* d = static_cast<const JZLineTask*>(t.get());
        float ax, ay, bx, by;
        worldPoint(d->x1, d->y1, ax, ay);
        worldPoint(d->x2, d->y2, bx, by);
        const float w = std::max(0.0f,
            (float)(st.pen.width() > 0 ? st.pen.width() : 1)) * scale;
        strokeSegmentDashed(ax, ay, bx, by, w);
        break;
    }
    case JZDrawTask::Rect: {
        auto* d = static_cast<const JZFillRectTask*>(t.get());
        float x0, y0, x1, y1;
        worldPoint(d->area.x(), d->area.y(), x0, y0);
        worldPoint(d->area.x() + d->area.width(),
                   d->area.y() + d->area.height(), x1, y1);
        std::vector<std::pair<float,float>> poly;
        if (d->radius > 0) {
            const float maxR = std::min(std::fabs(x1 - x0), std::fabs(y1 - y0)) * 0.5f;
            const float r = std::min((float)d->radius * scale, std::max(0.0f, maxR));
            buildRoundRectOutline(std::min(x0, x1), std::min(y0, y1),
                                  std::max(x0, x1), std::max(y0, y1), r, 8, poly);
        } else {
            poly.push_back({x0, y0});
            poly.push_back({x1, y0});
            poly.push_back({x1, y1});
            poly.push_back({x0, y1});
        }
        // 显式给了画刷 (渐变/纹理) 就用它, 否则用 fillRect 传入的纯色
        if (d->brush.isSome())
            fillWithBrush({ poly }, d->brush.value(), taskOpacity, false);
        else
            fillPolygon(poly, premulColor(d->color, taskOpacity), false);
        break;
    }
    case JZDrawTask::Border: {
        auto* d = static_cast<const JZBorderTask*>(t.get());
        drawBorderRect(d->area, d->radius);
        break;
    }
    case JZDrawTask::Arc: {
        auto* d = static_cast<const JZArcTask*>(t.get());
        drawArc(*d);
        break;
    }
    case JZDrawTask::FillEllipse: {
        auto* d = static_cast<const JZFillEllipseTask*>(t.get());
        if (d->area.width() <= 0 || d->area.height() <= 0)
            break;
        float cx, cy;
        worldPoint(d->area.x() + d->area.width() * 0.5f,
                   d->area.y() + d->area.height() * 0.5f, cx, cy);
        fillEllipse(cx, cy,
                    (float)d->area.width() * 0.5f * scale,
                    (float)d->area.height() * 0.5f * scale,
                    premulColor(d->color, taskOpacity));
        break;
    }
    case JZDrawTask::VertexBatch: {
        auto* d = static_cast<const JZVertexBatchTask*>(t.get());
        drawVertexBatch(*d, taskOpacity);
        break;
    }
    case JZDrawTask::Shader: {
        auto* d = static_cast<const JZShaderTask*>(t.get());
        auto it = drawFuncs.find(d->shader);
        if (it != drawFuncs.end() && it->second)
            it->second(owner, d->input.constData(), d->input.size());
        break;
    }
    case JZDrawTask::Text: {
        auto* d = static_cast<const JZTextTask*>(t.get());
        drawTextTask(*d, taskOpacity);
        break;
    }
    case JZDrawTask::Image: {
        auto* d = static_cast<const JZImageTask*>(t.get());
        drawImageTask(*d, taskOpacity);
        break;
    }
    case JZDrawTask::Pixmap: {
        auto* d = static_cast<const JZPixmapTask*>(t.get());
        drawPixmapTask(*d, taskOpacity);
        break;
    }
    case JZDrawTask::Path: {
        auto* d = static_cast<const JZPathTask*>(t.get());
        drawPathTask(*d, taskOpacity);
        break;
    }
    case JZDrawTask::None:
    default:
        break;
    }
}

// ---- 画刷填充 (纯色 / 线性渐变 / 径向渐变 / 纹理平铺) ----
void JZSoftwareBackend::Rasterizer::fillWithBrush(
    const std::vector<std::vector<std::pair<float,float>>>& polys, const JZBrush& brush,
    uint8_t opacity, bool evenOdd) const
{
    const uint8_t opa = (uint8_t)(((int)opacity * (int)brush.opacity() + 127) / 255);

    if (brush.style() == JZBrush::Solid) {
        fillPolygons(polys, premulColor(brush.color(), opa), evenOdd);
        return;
    }

    if (brush.style() == JZBrush::Texture) {
        // 纹理平铺走包围盒 (纹理本身按平铺 pattern 取); 传全部子路径的包围点
        std::vector<std::pair<float,float>> pts;
        for (const auto& sp : polys)
            pts.insert(pts.end(), sp.begin(), sp.end());
        if (pts.empty())
            return;
        const JZPixmap pm = brush.texture();
        blitPixmap(pm.data(), pts, /*tile=*/true, opa, st.smooth, nullptr);
        return;
    }

    // 渐变: 停靠点按位置升序 (D2D 不接受乱序)
    std::vector<JZGradientStop> stops = brush.gradientStops();
    std::stable_sort(stops.begin(), stops.end(),
                     [](const JZGradientStop& a, const JZGradientStop& b) {
                         return a.pos < b.pos;
                     });
    if (stops.size() < 2) {
        fillPolygons(polys, premulColor(brush.color(), opa), evenOdd);
        return;
    }

    const bool radial = (brush.style() == JZBrush::RadialGradient);
    // 渐变坐标是**控件本地坐标**: 先映射到物理像素再插值
    float ax, ay, bx, by;
    worldPoint(brush.gradientFrom().x(), brush.gradientFrom().y(), ax, ay);
    worldPoint(brush.gradientTo().x(),   brush.gradientTo().y(),   bx, by);
    float cx = 0, cy = 0;
    worldPoint(brush.gradientCenter().x(), brush.gradientCenter().y(), cx, cy);
    const float rx = (float)brush.gradientRadiusX() * scale;
    const float ry = (float)brush.gradientRadiusY() * scale;
    fillGradientPolygon(polys, stops, opa, radial, ax, ay, bx, by, cx, cy, rx, ry, evenOdd);
}

// 渐变多边形填充: 扫描线 + 每像素按位置插值停靠点色 (与 fillPolygon 同一套裁剪/规则)。
void JZSoftwareBackend::Rasterizer::fillGradientPolygon(
    const std::vector<std::vector<std::pair<float,float>>>& polys,
    const std::vector<JZGradientStop>& stops, uint8_t opacity, bool radial,
    float ax, float ay, float bx, float by, float cx, float cy,
    float rx, float ry, bool evenOdd) const
{
    std::vector<Edge> edges;
    float minX = 0, minY = 0, maxX = 0, maxY = 0;
    collectEdges(polys, edges, minX, minY, maxX, maxY);
    if (edges.empty())
        return;

    const int y0 = std::max(clipT(), (int)std::floor(minY));
    const int y1 = std::min(clipB(), (int)std::ceil(maxY));
    const int x0 = std::max(clipL(), (int)std::floor(minX));
    const int x1 = std::min(clipR(), (int)std::ceil(maxX));
    if (y0 >= y1 || x0 >= x1)
        return;

    // 预停靠点表: pos 升序, 色按 opacity 预乘
    std::vector<std::pair<float,uint32_t>> table;
    table.reserve(stops.size());
    for (const JZGradientStop& s : stops)
        table.push_back({ (float)std::min(1.0, std::max(0.0, s.pos)),
                          premulColor(s.color, opaForOpacity(opacity)) });

    const float vx = bx - ax, vy = by - ay;
    const float len2 = vx * vx + vy * vy;
    for (int y = y0; y < y1; ++y) {
        const float py = (float)y + 0.5f;
        rowSpans(edges, y, evenOdd, [&](float xa, float xb) {
            const int ix0 = std::max(x0, (int)std::floor(xa));
            const int ix1 = std::min(x1, (int)std::ceil(xb));
            for (int x = ix0; x < ix1; ++x) {
                const float px = (float)x + 0.5f;
                float t;
                if (radial) {
                    const float dx = (rx > 0.0f) ? (px - cx) / rx : 0.0f;
                    const float dy = (ry > 0.0f) ? (py - cy) / ry : 0.0f;
                    t = std::sqrt(dx * dx + dy * dy);
                } else {
                    t = (len2 > 1e-9f) ? ((px - ax) * vx + (py - ay) * vy) / len2 : 0.0f;
                }
                blendPremul(x, y, sampleGradient(table, t), 1.0f);
            }
        });
    }
}

uint8_t JZSoftwareBackend::Rasterizer::opaForOpacity(uint8_t opacity) const
{
    return (uint8_t)(((int)st.brush.opacity() * (int)opacity + 127) / 255);
}

// 按位置 t 取插值后的预乘色 (0xAABBGGRR)
uint32_t JZSoftwareBackend::Rasterizer::sampleGradient(
    const std::vector<std::pair<float,uint32_t>>& table, float t) const
{
    if (table.empty())
        return 0;
    if (t <= table.front().first)
        return table.front().second;
    if (t >= table.back().first)
        return table.back().second;
    for (size_t i = 0; i + 1 < table.size(); ++i) {
        if (t >= table[i].first && t <= table[i + 1].first) {
            const float span = table[i + 1].first - table[i].first;
            const float p = (span > 1e-9f) ? (t - table[i].first) / span : 0.0f;
            return mixPremul(p, table[i].second, table[i + 1].second);
        }
    }
    return table.back().second;
}

// ---- 圆弧描边 ----
void JZSoftwareBackend::Rasterizer::drawArc(const JZArcTask& t) const
{
    const float radius = (float)(t.arcRadius > 0 ? t.arcRadius : 1);
    float sweep = (float)(t.arcEndAngle - t.arcStartAngle) / 10.0f;
    if (sweep < 0.0f)
        sweep += 360.0f;
    if (sweep <= 0.0f)
        return;
    float cx, cy;
    worldPoint(t.arcCx, t.arcCy, cx, cy);
    const float r = radius * scale;
    const float w = std::max(0.0f,
        (float)(st.pen.width() > 0 ? st.pen.width() : 1)) * scale;

    if (sweep >= 359.5f) {
        // 整圆: 内外两个椭圆夹成环 (evenodd)
        std::vector<std::pair<float,float>> poly;
        const int seg = 48;
        const float hw = w * 0.5f;
        for (int i = 0; i <= seg; ++i) {
            const float a = (float)(2.0 * kPi * (double)i / (double)seg);
            poly.push_back({ cx + std::cos(a) * (r + hw), cy + std::sin(a) * (r + hw) });
        }
        for (int i = seg; i >= 0; --i) {
            const float a = (float)(2.0 * kPi * (double)i / (double)seg);
            poly.push_back({ cx + std::cos(a) * (r - hw), cy + std::sin(a) * (r - hw) });
        }
        fillPolygon(poly, premulColor(st.pen.color(), st.penOpacity()), true);
        return;
    }

    const double a0 = (double)t.arcStartAngle / 10.0 * kPi / 180.0;
    const double a1 = a0 + (double)sweep * kPi / 180.0;
    const int steps = std::max(4, (int)std::ceil((float)std::fabs(a1 - a0) / 0.1f));
    std::vector<std::pair<float,float>> poly;
    poly.reserve((size_t)steps * 2 + 2);
    const float hw = w * 0.5f;
    for (int i = 0; i <= steps; ++i) {
        const float a = (float)(a0 + (a1 - a0) * ((double)i / (double)steps));
        poly.push_back({ cx + std::cos(a) * (r + hw), cy + std::sin(a) * (r + hw) });
    }
    for (int i = steps; i >= 0; --i) {
        const float a = (float)(a0 + (a1 - a0) * ((double)i / (double)steps));
        poly.push_back({ cx + std::cos(a) * (r - hw), cy + std::sin(a) * (r - hw) });
    }
    fillPolygon(poly, premulColor(st.pen.color(), st.penOpacity()), true);
}

// ---- 顶点批 ----
void JZSoftwareBackend::Rasterizer::drawVertexBatch(const JZVertexBatchTask& t,
                                                    uint8_t taskOpacity) const
{
    if (t.shader != JZShaderSolid)
        return;
    if (t.vertexCount <= 0 || t.vertex.constData() == nullptr)
        return;
    if ((t.vertexCount % 3) != 0)
        return;
    const int64_t need = (int64_t)t.vertexCount * (int64_t)sizeof(JZVertex);
    if (need <= 0 || (int64_t)t.vertex.size() < need)
        return;

    const float taskA = (float)taskOpacity / 255.0f;
    auto load = [&](int idx, RasterVertex& out) {
        JZVertex v;
        std::memcpy(&v, t.vertex.constData() + (size_t)idx * sizeof(JZVertex),
                    sizeof(JZVertex));
        float ox, oy;
        worldPoint(v.pos.x(), v.pos.y(), ox, oy);
        out.x = ox;
        out.y = oy;
        out.a = ((float)v.color.alpha() / 255.0f) *
                ((float)v.opacity / 255.0f) * taskA;
        out.r = (float)v.color.red() / 255.0f;
        out.g = (float)v.color.green() / 255.0f;
        out.b = (float)v.color.blue() / 255.0f;
    };
    for (int i = 0; i + 2 < t.vertexCount; i += 3) {
        RasterVertex v[3];
        for (int k = 0; k < 3; ++k)
            load(i + k, v[k]);
        rasterTriangle(v[0], v[1], v[2]);
    }
}

// ---- 贴图: JZImage / JZPixmap (双线性 / 最近邻) ----
void JZSoftwareBackend::Rasterizer::drawImageTask(const JZImageTask& t,
                                                  uint8_t opacity) const
{
    const std::shared_ptr<JZImageData> data = t.image;
    if (!data || data->width() <= 0 || data->height() <= 0)
        return;
    // JZImage 是 RGBA8888 **非预乘**; blitPixels 按"预乘 BGRA"解释源像素。
    // 先转成预乘 BGRA 再贴 (否则红蓝互换 + blend 二次乘 alpha 双重衰减)。
    const int w = data->width(), h = data->height();
    std::vector<uint8_t> premul((size_t)w * h * 4);
    const uint8_t* src = data->pixels();
    const uint8_t* tbl = premulTable();
    for (int y = 0; y < h; ++y) {
        const uint8_t* srcRow = src + (size_t)y * (size_t)w * 4;
        uint8_t* dst = premul.data() + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; ++x) {
            const uint8_t r = srcRow[x * 4 + 0];
            const uint8_t g = srcRow[x * 4 + 1];
            const uint8_t b = srcRow[x * 4 + 2];
            const uint8_t a = srcRow[x * 4 + 3];
            dst[x * 4 + 0] = tbl[a * 256 + b];    // B (预乘)
            dst[x * 4 + 1] = tbl[a * 256 + g];    // G
            dst[x * 4 + 2] = tbl[a * 256 + r];    // R
            dst[x * 4 + 3] = a;
        }
    }
    blitPixels(premul.data(), w, h,
               t.area, JZRect(), t.smooth, opacity, false, false);
}

void JZSoftwareBackend::Rasterizer::drawPixmapTask(const JZPixmapTask& t,
                                                   uint8_t opacity) const
{
    const uint8_t* px = t.pixmap ? JZPixmapAccess::pixels(t.pixmap.get()) : nullptr;
    if (!px || !t.pixmap || t.pixmap->width() <= 0 || t.pixmap->height() <= 0)
        return;
    blitPixels(px, t.pixmap->width(), t.pixmap->height(),
               t.area, t.source, t.smooth, opacity, false, false);
}

// 贴图核心: 目标矩形 t.area (逻辑), 源矩形 source (源像素, 空 = 整张), smooth 采样。
// 源像素是**预乘 BGRA** (与帧缓冲同布局) —— 与 D2D 的 CreateBitmap(指针) 零转换同思路。
void JZSoftwareBackend::Rasterizer::blitPixels(const uint8_t* src, int sw, int sh,
                                               const JZRect& area, const JZRect& source,
                                               bool smooth, uint8_t opacity,
                                               bool tile, bool physicalArea) const
{
    if (!src || sw <= 0 || sh <= 0 || area.width() <= 0 || area.height() <= 0)
        return;
    const int sx0 = source.isEmpty() ? 0 : std::max(0, source.x());
    const int sy0 = source.isEmpty() ? 0 : std::max(0, source.y());
    const int swide = source.isEmpty() ? sw : std::min(source.width(), sw - sx0);
    const int shigh = source.isEmpty() ? sh : std::min(source.height(), sh - sy0);
    if (swide <= 0 || shigh <= 0)
        return;

    // area 通常是逻辑坐标 (drawImage/drawPixmap), 要经世界变换映射到物理像素;
    // 纹理平铺从已映射好的物理多边形来 (fillWithBrush) => physicalArea=true 不再变换。
    float tx0, ty0, tx1, ty1;
    if (physicalArea) {
        tx0 = (float)area.x();
        ty0 = (float)area.y();
        tx1 = (float)(area.x() + area.width());
        ty1 = (float)(area.y() + area.height());
    } else {
        worldPoint(area.x(), area.y(), tx0, ty0);
        worldPoint(area.x() + area.width(), area.y() + area.height(), tx1, ty1);
    }
    const float opa = (opacity >= 255) ? 1.0f : ((float)opacity / 255.0f);
    // 源是**预乘 BGRA**: 降透明度要连 RGB 一起乘 opacity (只乘 alpha 会变亮/发白)。
    auto blendScaled = [&](int x, int y, uint8_t pr, uint8_t pg, uint8_t pb, uint8_t pa) {
        if (opa < 1.0f) {
            pr = (uint8_t)(pr * opa + 0.5f);
            pg = (uint8_t)(pg * opa + 0.5f);
            pb = (uint8_t)(pb * opa + 0.5f);
            pa = (uint8_t)(pa * opa + 0.5f);
        }
        if (pa == 0)
            return;
        blend(x, y, pr, pg, pb, pa);
    };
    if (tile) {
        // 纹理平铺: 与 D2D 的 bitmap brush WRAP 同语义 —— **1 源像素 = 1 目标物理像素**,
        // 纹理按源图像素平铺 (周期 = 源图尺寸, 与 scale 无关)。
        // ⚠ 不能写成 stepX = swide*scale: 那会把周期算成 swide*scale 个物理像素,
        //   scale=1 时每个源像素占 swide 个目标像素 (swide x 放大), 平铺全错。
        //   正确: 源坐标 = floor((物理坐标 - tx0) / scale) % 源宽 —— 先把物理差换回逻辑差,
        //   再取模平铺。scale=1 时即 sxp = (x - tx0) % swide, 1:1。
        const float invScale = (scale > 1e-6f) ? (1.0f / scale) : 1.0f;
        const int iy0 = std::max(clipT(), (int)std::floor(ty0));
        const int iy1 = std::min(clipB(), (int)std::ceil(ty1));
        const int ix0 = std::max(clipL(), (int)std::floor(tx0));
        const int ix1 = std::min(clipR(), (int)std::ceil(tx1));
        for (int y = iy0; y < iy1; ++y) {
            const int sy = sy0 + (int)std::floor(std::fabs((float)y - ty0) * invScale);
            for (int x = ix0; x < ix1; ++x) {
                const int sxp = sx0 + (int)std::floor(std::fabs((float)x - tx0) * invScale);
                const uint8_t* p = src + (size_t)(sy % shigh) * (size_t)sw * 4 +
                                    (size_t)(sxp % swide) * 4;
                blendScaled(x, y, p[2], p[1], p[0], p[3]);
            }
        }
        return;
    }

    const int py0 = std::max(clipT(), (int)std::floor(ty0));
    const int py1 = std::min(clipB(), (int)std::ceil(ty1));
    const int px0 = std::max(clipL(), (int)std::floor(tx0));
    const int px1 = std::min(clipR(), (int)std::ceil(tx1));

    for (int y = py0; y < py1; ++y) {
        const float fy = (ty1 - ty0) > 1e-6f ? ((float)y - ty0) / (ty1 - ty0) : 0.0f;
        const float syF = fy * (float)shigh;
        for (int x = px0; x < px1; ++x) {
            const float fx = (tx1 - tx0) > 1e-6f ? ((float)x - tx0) / (tx1 - tx0) : 0.0f;
            const float sxF = fx * (float)swide;
            uint8_t out[4];
            sampleSource(src, sw, sx0, sy0, swide, shigh, sxF, syF, smooth, out);
            blendScaled(x, y, out[2], out[1], out[0], out[3]);
        }
    }
}

// 从源图取一个像素 (smooth = 双线性; 否则最近邻)。输出与帧缓冲同布局 (B,G,R,A 预乘)。
// ox/oy = 源子矩形左上角 (已钳到源图内), sw/sh = 子矩形宽高; stridePx = 整张源图行宽(像素)。
void JZSoftwareBackend::Rasterizer::sampleSource(const uint8_t* src, int stridePx,
                                                 int ox, int oy, int sw, int sh,
                                                 float fx, float fy, bool smooth,
                                                 uint8_t out[4]) const
{
    auto at = [&](int x, int y, uint8_t o[4]) {
        const int xx = std::min(sw - 1, std::max(0, x)) + ox;
        const int yy = std::min(sh - 1, std::max(0, y)) + oy;
        const uint8_t* p = src + (size_t)yy * (size_t)stridePx * 4 + (size_t)xx * 4;
        o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = p[3];
    };
    if (!smooth) {
        at((int)(fx + 0.5f), (int)(fy + 0.5f), out);
        return;
    }
    const int x0 = (int)std::floor(fx), y0 = (int)std::floor(fy);
    const float tx = fx - (float)x0, ty = fy - (float)y0;
    uint8_t a[4], b[4], c[4], d[4];
    at(x0,     y0,     a);
    at(x0 + 1, y0,     b);
    at(x0,     y0 + 1, c);
    at(x0 + 1, y0 + 1, d);
    for (int k = 0; k < 4; ++k) {
        const float top = a[k] + (b[k] - a[k]) * tx;
        const float bot = c[k] + (d[k] - c[k]) * tx;
        out[k] = (uint8_t)(top + (bot - top) * ty + 0.5f);
    }
}

// 纹理画刷 (brush.texture()): 把整张 pixmap 当平铺图案填进多边形。
void JZSoftwareBackend::Rasterizer::blitPixmap(const std::shared_ptr<JZPixmapData>& pm,
                                               const std::vector<std::pair<float,float>>& poly,
                                               bool tile, uint8_t opacity, bool smooth,
                                               const JZRect* clipRect) const
{
    if (!pm)
        return;
    const uint8_t* px = JZPixmapAccess::pixels(pm.get());
    if (!px || pm->width() <= 0 || pm->height() <= 0)
        return;
    // 多边形包围盒 -> 目标矩形 (平铺时逐像素查源)
    float minX = poly[0].first, maxX = poly[0].first;
    float minY = poly[0].second, maxY = poly[0].second;
    for (const auto& p : poly) {
        minX = std::min(minX, p.first);
        maxX = std::max(maxX, p.first);
        minY = std::min(minY, p.second);
        maxY = std::max(maxY, p.second);
    }
    JZRect area((int)std::floor(minX), (int)std::floor(minY),
                (int)std::ceil(maxX) - (int)std::floor(minX),
                (int)std::ceil(maxY) - (int)std::floor(minY));
    // poly 已是世界(物理)坐标 (fillWithBrush 的调用方都先 worldPoint 过) =>
    // physicalArea=true, 不能再让 blitPixels 做第二次世界变换。
    blitPixels(px, pm->width(), pm->height(), area, JZRect(), smooth, opacity, tile, true);
    (void)clipRect;
}

// ---- 路径 ----
void JZSoftwareBackend::Rasterizer::drawPathTask(const JZPathTask& t,
                                                 uint8_t opacity) const
{
    if (t.path.isEmpty())
        return;
    std::vector<std::vector<std::pair<float,float>>> subpaths;
    std::vector<std::vector<std::pair<float,float>>> strokes;
    flattenPath(t.path, subpaths, strokes);

    if (t.fill) {
        // 按**子路径**填充: 不能首尾拼成一条折线 (会多出连接边, 挖洞/evenodd 失效)
        if (!subpaths.empty()) {
            if (t.fillColor.isSome())
                fillPolygons(subpaths, premulColor(t.fillColor.value(), opacity), t.evenOdd);
            else
                fillWithBrush(subpaths, st.brush, opacity, t.evenOdd);
        }
    }
    if (t.stroke) {
        const float w = std::max(0.0f,
            (float)(st.pen.width() > 0 ? st.pen.width() : 1)) * scale;
        for (const auto& sp : strokes)
            strokePolyline(sp, w);
    }
}

// 折线描边: 逐段四边形 (接头处靠相邻段的四边形重叠补齐, 与 D2D 的粗描边近似等价)
void JZSoftwareBackend::Rasterizer::strokePolyline(
    const std::vector<std::pair<float,float>>& pts, float w) const
{
    if (pts.size() < 2)
        return;
    for (size_t i = 0; i + 1 < pts.size(); ++i)
        strokeSegmentDashed(pts[i].first, pts[i].second,
                            pts[i + 1].first, pts[i + 1].second, w);
}

// ---- 文本 ----
void JZSoftwareBackend::Rasterizer::drawTextTask(const JZTextTask& t,
                                                 uint8_t opacity) const
{
    if (t.text.empty())
        return;
    const JZFont& font = st.font;
    const int px = font.size() > 0 ? font.size() : 12;

    int iasc = 0, idesc = 0;
    float gscale = 1.0f;
    const bool hasFont = st.fontEngine &&
        st.fontEngine->beginText(font, &gscale, &iasc, &idesc, nullptr);
    const float asc = (float)iasc, desc = (float)idesc;
    const int lineHeight = iasc + idesc;

    // 对齐/折行: 宽度全部按 JZFontMetrics 同源测得 (见 JZSoftwareFontEngine::textWidth)
    std::vector<TextLine> lines;
    layoutText(t, font, px, asc, desc, lines);

    const uint32_t premul = premulColor(st.pen.color(), opacity);
    for (const TextLine& ln : lines)
        drawTextLine(ln, font, premul, gscale, hasFont);
}

// 文本排版: flags == 0 是"老接口"(area 当左上角锚点, 单行不换行), 其余按对齐/折行/省略。
// ⚠ 排版与度量全部在**逻辑坐标**里算 (area 是控件本地逻辑像素, 字号也是逻辑像素),
//   最后每个 TextLine 的 (x, baseline) 再经 worldPoint 一次性映射到物理像素 ——
//   否则控件不在 (0,0) 时 (每个子控件的 painter 都有 ox/oy 偏移) 对齐文本的 y
//   会留在窗口顶部而不是落在控件里。
void JZSoftwareBackend::Rasterizer::layoutText(const JZTextTask& t, const JZFont& font,
                                               int px, float asc, float desc,
                                               std::vector<TextLine>& out) const
{
    out.clear();
    TextLine one;
    if (t.flags == 0) {
        float x, y;
        // 老语义: y 是"文字顶"(与 Canvas 桥的 textBaseline=alphabetic 分支一致)
        worldPoint(t.area.x(), t.area.y() + px, x, y);
        one.text = t.text;
        one.x = x;
        one.baseline = y;
        out.push_back(one);
        return;
    }

    const int wrapW = std::max(1, t.area.width());
    const bool wrap = (t.flags & JZTextFlag::WordWrap) != 0;

    // 折行: 按空格/CJK 边界贪心断行 (无空格时按码点硬断)
    std::vector<std::string> raw;
    if (wrap) {
        std::string line;
        Utf8Walker walk{ t.text, 0 };
        while (!walk.done()) {
            const char32_t cp = walk.next();
            std::string ch;
            JZUtf8Iterator::encode(cp, ch);
            const int w = st.fontEngine
                ? st.fontEngine->textWidth(line + ch, font)
                : JZFontMetrics::textWidth(line + ch, font);
            if (w > wrapW && !line.empty()) {
                raw.push_back(line);
                line = ch;
            } else {
                line += ch;
            }
        }
        if (!line.empty())
            raw.push_back(line);
    } else {
        raw.push_back(t.text);
    }

    const int lineCount = std::max(1, (int)raw.size());
    const float lh = (asc + desc) > 0 ? (float)(asc + desc) : (float)(px * 6 / 5);
    // internalLeading = 字符 cell 顶部、字形之上的空白 (与 JZFontMetrics::centeredTextTop
    // 同口径): 垂直/底部居中必须扣掉它, 否则墨迹整体偏低 1~2px (中文尤其明显)。
    const float leading = st.fontEngine
        ? (float)st.fontEngine->internalLeading(font)
        : (float)JZFontMetrics::internalLeading(font);
    // 逻辑基线 (控件本地坐标)
    float baseY = 0;
    if (t.flags & JZTextFlag::AlignVCenter) {
        baseY = ((float)t.area.y() + (float)t.area.height() * 0.5f) -
                (lh * (float)(lineCount - 1)) * 0.5f + asc - leading;
    } else if (t.flags & JZTextFlag::AlignBottom) {
        baseY = (float)t.area.y() + (float)t.area.height() -
                lh * (float)(lineCount - 1) + asc - leading;
    } else {
        baseY = (float)t.area.y() + asc - leading;
    }

    for (size_t i = 0; i < raw.size(); ++i) {
        TextLine ln;
        ln.text = raw[i];
        const int w = st.fontEngine ? st.fontEngine->textWidth(ln.text, font)
                                    : JZFontMetrics::textWidth(ln.text, font);
        float anchorX;
        if (t.flags & JZTextFlag::AlignHCenter)
            anchorX = (float)t.area.x() + (float)t.area.width() * 0.5f - (float)w * 0.5f;
        else if (t.flags & JZTextFlag::AlignRight)
            anchorX = (float)t.area.x() + (float)t.area.width() - (float)w;
        else
            anchorX = (float)t.area.x();
        float ox, oy;
        worldPoint(anchorX, baseY + lh * (float)i, ox, oy);
        ln.x = ox;
        ln.baseline = oy;
        out.push_back(ln);
    }
}

// 画一行文本: 逐码点取字形位图 (stb 灰度覆盖) 按笔原点贴上去。
// ln.x / ln.baseline 已是**物理像素**; 字形按设备缩放后的字号栅格化 (scale 在字号里),
// 这里不再对 penX/penY 二次乘 scale。
void JZSoftwareBackend::Rasterizer::drawTextLine(const TextLine& ln, const JZFont& font,
                                                 uint32_t premul, float gscale,
                                                 bool hasFont) const
{
    if (ln.text.empty())
        return;
    const int pxLogical = font.size() > 0 ? font.size() : 12;
    const int pxPhys = std::max(1, (int)std::lround((double)pxLogical * (double)scale));
    float penX = ln.x;
    const float penY = ln.baseline;

    if (!hasFont) {
        // 无字体: 每个码点画一个占位框 (与 JZFontMetrics 的估算宽度同宽, 排版不塌)
        Utf8Walker walk{ ln.text, 0 };
        while (!walk.done()) {
            const char32_t cp = walk.next();
            if (cp == U' ') {
                penX += (float)pxPhys * 0.3f;
                continue;
            }
            const int w = (cp >= 0x2E80) ? pxPhys : (pxPhys * 11) / 20;
            std::vector<std::pair<float,float>> box = {
                {penX, penY - (float)pxPhys * 0.8f},
                {penX + (float)w, penY - (float)pxPhys * 0.8f},
                {penX + (float)w, penY},
                {penX, penY}
            };
            fillPolygon(box, premul, false);
            penX += (float)w;
        }
        return;
    }

    // 物理字号字体 (DPI/deviceScale 缩放后的字形): 测宽与栅格化都用它。
    JZFont physFont = font;
    physFont.setSize(pxPhys);
    const float physGscale = gscale * scale;

    Utf8Walker walk{ ln.text, 0 };
    int prevGlyph = -1;
    while (!walk.done()) {
        const char32_t cp = walk.next();
        if (cp == U'\n' || cp == U'\r')
            continue;
        if (cp == U' ') {
            int adv = 0;
            if (st.fontEngine && st.fontEngine->glyphBox(physFont, (int)cp, &adv,
                                                         nullptr, nullptr, nullptr, nullptr))
                penX += (float)adv;
            else
                penX += (float)pxPhys * 0.3f;
            prevGlyph = -1;
            continue;
        }
        const int glyph = stbGlyphIndex(physFont, (int)cp);
        if (glyph <= 0) {
            prevGlyph = -1;
            continue;
        }
        int adv = 0, kern = 0;
        st.fontEngine->glyphBox(physFont, (int)cp, &adv, nullptr, nullptr, nullptr, nullptr);
        if (prevGlyph >= 0)
            kern = kerningFor(physFont, prevGlyph, glyph, physGscale);
        const GlyphBitmap* gb = glyphBitmap(physFont, (int)cp);
        if (gb && gb->valid) {
            const int dx = (int)std::lround(penX) + gb->xoff;
            const int dy = (int)std::lround(penY) + gb->yoff;
            for (int y = 0; y < gb->h; ++y) {
                for (int x = 0; x < gb->w; ++x) {
                    const uint8_t cov = gb->cov[(size_t)y * (size_t)gb->stride + (size_t)x];
                    if (cov == 0)
                        continue;
                    blendPremul(dx + x, dy + y, premul, (float)cov / 255.0f);
                }
            }
        }
        penX += (float)(adv + kern);
        prevGlyph = glyph;
    }
}

// 字形索引 (与测宽用同一份字体表)
// ⚠ st.fontEngine 由 render() 回放前设置 (见 JZSoftwareBackend::render):
//   取 JZFontMetrics 当前注册的引擎 —— 与测宽同源。
int JZSoftwareBackend::Rasterizer::stbGlyphIndex(const JZFont& font, int codepoint) const
{
    if (!st.fontEngine)
        return 0;
    return (int)st.fontEngine->glyphIndexFor(codepoint, font);
}

// 字距调整 (kerning): 缓存 (g1,g2) -> 像素偏移
int JZSoftwareBackend::Rasterizer::kerningFor(const JZFont& font, int g1, int g2,
                                              float scale) const
{
    const std::string key = font.family() + "|" + std::to_string(font.size()) +
                            "|" + std::to_string(g1) + "|" + std::to_string(g2);
    auto it = kernCache.find(key);
    if (it != kernCache.end())
        return it->second;
    int v = 0;
    if (st.fontEngine)
        v = (int)std::lround((float)st.fontEngine->kerningFor(font, g1, g2, scale));
    if (kernCache.size() > 4096)
        kernCache.clear();
    kernCache[key] = v;
    return v;
}

// 字形位图缓存: 键 = "family|size|style|codepoint"
const GlyphBitmap*
JZSoftwareBackend::Rasterizer::glyphBitmap(const JZFont& font, int codepoint) const
{
    // 缓存键拼接用 std::string (不用定长短缓冲, 家族名再长也不会截断撞键)
    const std::string key = font.family() + "|" + std::to_string(font.size()) +
                            "|" + std::to_string(font.style()) + "|" + std::to_string(codepoint);
    auto it = glyphIndex.find(key);
    if (it != glyphIndex.end())
        return &glyphs[it->second];

    GlyphBitmap gb;
    gb.valid = false;
    if (st.fontEngine) {
        float gscale = 1.0f;
        int asc = 0, desc = 0;
        if (st.fontEngine->beginText(font, &gscale, &asc, &desc, nullptr)) {
            int adv = 0, ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
            if (st.fontEngine->glyphBox(font, codepoint, &adv, &ix0, &iy0, &ix1, &iy1)) {
                const int w = std::max(1, ix1 - ix0);
                const int h = std::max(1, iy1 - iy0);
                // 上限保护: 超大字形(异常字体)不栅格化, 免得一次吃掉几百 KB
                if (w * h <= 64 * 64 * 16) {
                    gb.w = w;
                    gb.h = h;
                    gb.stride = w;
                    gb.xoff = ix0;
                    gb.yoff = iy0;
                    gb.cov.assign((size_t)w * (size_t)h, 0);
                    gb.valid = st.fontEngine->rasterizeGlyph(font, codepoint,
                                                             gb.cov.data(), w, h, w);
                }
            }
        }
    }

    glyphIndex[key] = glyphs.size();
    glyphs.push_back(gb);
    return &glyphs.back();
}