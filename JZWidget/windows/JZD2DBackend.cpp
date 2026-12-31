#include "JZD2DBackend.h"
#include "JZDisplayDevice.h"
#include "JZLayer.h"
#include "JZDrawTask.h"
#include "JZPixmap.h"
#include "JZPixmapInternal.h"   // 像素布局/版本号: 平台实现边界(不对外)
#include "JZImage.h"
#include "JZScreen.h"
#include "JZFontMetrics.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX          // 否则 windows.h 的 min/max 宏会把 std::min/std::max 顶掉
#endif
#include <windows.h>
#include <objbase.h>      // CoInitializeEx / CoCreateInstance (WIC 工厂)
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>     // IWICImagingFactory / IWICBitmap (离屏目标)
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <list>
#include <map>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

// ============================================================================
// 为什么 D2D 而不是 OpenGL (2026-11-27 决策)
//
// 1) 图元形状完全对口: 绘制流只有 Rect/RoundRect/Border/Line/Arc/Path/Text/Pixmap,
//    外加"仿射变换 + 轴对齐裁剪"。这些是 D2D 的原生 API (FillRectangle / DrawRoundedRectangle
//    / DrawLine / PathGeometry / DrawText / DrawBitmap)。换 OpenGL 要自己写: 三角化圆角与
//    贝塞尔、线宽/接头的几何展开、字形图集与排版 (或再挂一层 FreeType+ 图集)、以及所有
//    抗锯齿 AA。工作量与维护成本高一个数量级, 收益只是"跨平台"——而本项目 UI 只有 Windows。
//
// 2) 像素格式天然一致: JZPixmap 是 32bppPARGB (内存序 B,G,R,A, 已预乘), D2D 的
//    B8G8R8A8_UNORM + PREMULTIPLIED 就是它。贴图 = CreateBitmap(指针直接给), 零转换;
//    OpenGL 要 RGBA + 非预乘 (或自己在 shader 里预乘), 每张图都要转一次。
//
// 3) 窗口与呈现: D2D 的 HwndRenderTarget 内部就是 D3D11+DXGI 交换链, 由系统管 resize/
//    设备丢失/DWM 合成; OpenGL 在 Win32 上要自建 WGL 上下文 + 双缓冲 + vsync 策略, 还得
//    和现有 GDI 双缓冲路径 (JZWin32WindowBackend 的 DIB/BitBlt) 互斥切换, 窗口子控件
//    自绘 (整窗一块 BitBlt) 的模型也得改。
//
// 4) 退化路径: 远程桌面/虚拟机里 D2D 自动落到 WARP (软件 D3D), 不需要另写后端;
//    OpenGL 在 RDP 下常常直接是 1.1 软件实现甚至没有。
//
// 5) 离屏/虚拟桌面: init(target==nullptr) 用 ID2D1WicBitmapRenderTarget 绑一张 WIC 位图,
//    像素本来就在 CPU 侧 (32bppPBGRA), targetPixels 直接 Lock 取指针 => 零拷贝帧。
//    这里**不用** ID2D1DCRenderTarget: 它是 GDI 兼容层, 经 HDC 间接写像素, 跨帧复用会丢
//    绘制 (实测只有 Clear 生效), 只能每帧重建 target 换确定性, 代价是状态全丢 + GdiFlush。
// ============================================================================

namespace {

std::wstring toWide(const std::string& s)
{
    if (s.empty())
        return std::wstring();
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out((size_t)len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], len);
    return out;
}

D2D1_COLOR_F toD2DColor(const JZColor& c, uint8_t opacity)
{
    const float a = (float)c.alpha() / 255.0f * ((float)opacity / 255.0f);
    return D2D1::ColorF(c.red() / 255.0f, c.green() / 255.0f, c.blue() / 255.0f, a);
}

D2D1_RECT_F toD2DRect(const JZRect& r)
{
    return D2D1::RectF((float)r.x(), (float)r.y(),
                       (float)(r.x() + r.width()), (float)(r.y() + r.height()));
}

D2D1_MATRIX_3X2_F toD2DMatrix(const JZMatrix2D& m)
{
    // JZMatrix2D 行主序: x' = m00*x + m01*y + m02。
    // D2D Matrix3x2F 的 (_11,_12,_21,_22,_31,_32) 对应 x' = _11*x + _21*y + _31。
    return D2D1::Matrix3x2F((float)m.at(0, 0), (float)m.at(1, 0),
                            (float)m.at(0, 1), (float)m.at(1, 1),
                            (float)m.at(0, 2), (float)m.at(1, 2));
}

// 绘制流状态 (与前 GDI+ 后端的 StreamState 一一对应)
struct StreamState {
    JZPen pen;
    JZBrush brush;
    JZFont font;
    JZRect clip;
    JZMatrix2D transform;
    int ox = 0;
    int oy = 0;
    bool smoothPixmap = true;
};

// ---- JZPen 样式 -> D2D 枚举 ----
D2D1_CAP_STYLE toD2DCap(JZPen::Cap cap)
{
    switch (cap) {
    case JZPen::SquareCap: return D2D1_CAP_STYLE_SQUARE;
    case JZPen::RoundCap:  return D2D1_CAP_STYLE_ROUND;
    case JZPen::FlatCap:
    default:               return D2D1_CAP_STYLE_FLAT;
    }
}

D2D1_LINE_JOIN toD2DJoin(JZPen::Join join)
{
    switch (join) {
    case JZPen::BevelJoin: return D2D1_LINE_JOIN_BEVEL;
    case JZPen::RoundJoin: return D2D1_LINE_JOIN_ROUND;
    case JZPen::MiterJoin:
    default:               return D2D1_LINE_JOIN_MITER;
    }
}

D2D1_DASH_STYLE toD2DDash(JZPen::Style style)
{
    switch (style) {
    case JZPen::Dash:       return D2D1_DASH_STYLE_DASH;
    case JZPen::Dot:        return D2D1_DASH_STYLE_DOT;
    case JZPen::DashDot:    return D2D1_DASH_STYLE_DASH_DOT;
    case JZPen::DashDotDot: return D2D1_DASH_STYLE_DASH_DOT_DOT;
    case JZPen::CustomDash: return D2D1_DASH_STYLE_CUSTOM;
    case JZPen::Solid:
    default:                return D2D1_DASH_STYLE_SOLID;
    }
}

// JZPainterPath -> D2D 路径几何 (Move/Line/Cubic/Quad/Close)
HRESULT buildGeometry(ID2D1Factory* factory, const JZPainterPath& src, bool evenOdd,
                      ID2D1PathGeometry** out)
{
    ComPtr<ID2D1PathGeometry> geo;
    HRESULT hr = factory->CreatePathGeometry(&geo);
    if (FAILED(hr))
        return hr;

    ComPtr<ID2D1GeometrySink> sink;
    hr = geo->Open(&sink);
    if (FAILED(hr))
        return hr;
    // D2D 1.0 的接口名是 SetFillMode: ALTERNATE = SVG evenodd, WINDING = nonzero。
    sink->SetFillMode(evenOdd ? D2D1_FILL_MODE_ALTERNATE : D2D1_FILL_MODE_WINDING);

    double curX = 0, curY = 0;
    bool open = false;
    for (const auto& e : src.elements()) {
        switch (e.type) {
        case JZPainterPath::Move:
            if (open)
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
            curX = e.d[0];
            curY = e.d[1];
            sink->BeginFigure(D2D1::Point2F((float)curX, (float)curY),
                              D2D1_FIGURE_BEGIN_FILLED);
            open = true;
            break;
        case JZPainterPath::Line:
            if (!open) {
                sink->BeginFigure(D2D1::Point2F((float)curX, (float)curY),
                                  D2D1_FIGURE_BEGIN_FILLED);
                open = true;
            }
            sink->AddLine(D2D1::Point2F((float)e.d[0], (float)e.d[1]));
            curX = e.d[0];
            curY = e.d[1];
            break;
        case JZPainterPath::Cubic:
            if (!open) {
                sink->BeginFigure(D2D1::Point2F((float)curX, (float)curY),
                                  D2D1_FIGURE_BEGIN_FILLED);
                open = true;
            }
            sink->AddBezier(D2D1::BezierSegment(
                D2D1::Point2F((float)e.d[0], (float)e.d[1]),
                D2D1::Point2F((float)e.d[2], (float)e.d[3]),
                D2D1::Point2F((float)e.d[4], (float)e.d[5])));
            curX = e.d[4];
            curY = e.d[5];
            break;
        case JZPainterPath::Quad: {
            if (!open) {
                sink->BeginFigure(D2D1::Point2F((float)curX, (float)curY),
                                  D2D1_FIGURE_BEGIN_FILLED);
                open = true;
            }
            // 二次 -> 三次 (与 GDI+ 后端同一套换算)
            const float x0 = (float)curX, y0 = (float)curY;
            const float cxs = (float)e.d[0], cys = (float)e.d[1];
            const float x2 = (float)e.d[2], y2 = (float)e.d[3];
            sink->AddBezier(D2D1::BezierSegment(
                D2D1::Point2F(x0 + 2.0f / 3 * (cxs - x0), y0 + 2.0f / 3 * (cys - y0)),
                D2D1::Point2F(x2 + 2.0f / 3 * (cxs - x2), y2 + 2.0f / 3 * (cys - y2)),
                D2D1::Point2F(x2, y2)));
            curX = e.d[2];
            curY = e.d[3];
            break;
        }
        case JZPainterPath::Close:
            if (open) {
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                open = false;
            }
            break;
        }
    }
    if (open)
        sink->EndFigure(D2D1_FIGURE_END_OPEN);

    hr = sink->Close();
    if (FAILED(hr))
        return hr;
    *out = geo.Detach();
    return S_OK;
}

// ============================================================================
// DirectWrite 字体度量引擎 (JZFontMetrics 的后端实现)
//   GDI 后端原来承担这块; D2D 迁移后必须由本类提供, 否则控件排版退回估算兜底。
//   口径对齐 GDI+ 的 GdiFontEngine: textHeight = 行高, ascent/descent 按 em 换算,
//   internalLeading = 行高 - ascent - descent。
// ============================================================================
class D2DFontEngine : public JZFontEngine
{
public:
    // 自己持一份 SHARED 工厂: 引擎可能比某个后端实例活得久 (多窗口/离屏),
    // 不能借用后端的 dwrite 裸指针。
    D2DFontEngine()
    {
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(m_dwrite.GetAddressOf()));
    }

    bool ready() const { return m_dwrite != nullptr; }

    int textWidth(const std::string& text, const JZFont& font) override
    {
        const std::wstring w = toWide(text);
        if (w.empty())
            return 0;
        IDWriteTextFormat* fmt = formatFor(font);
        if (!fmt)
            return 0;
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(m_dwrite->CreateTextLayout(w.c_str(), (UINT32)w.size(), fmt,
                                              1.0e6f, 1.0e6f, &layout)) || !layout)
            return 0;
        DWRITE_TEXT_METRICS m = {};
        if (FAILED(layout->GetMetrics(&m)))
            return 0;
        return (int)(m.widthIncludingTrailingWhitespace + 0.5f);
    }

    int textHeight(const JZFont& font) override
    {
        const Metrics& m = metricsFor(font);
        if (m.em == 0)
            return font.size() > 0 ? font.size() : 12;
        const int px = (int)((float)(m.ascent + m.descent + m.lineGap) * font.size() / m.em + 0.5f);
        return px > 0 ? px : font.size();
    }

    int ascent(const JZFont& font) override
    {
        const Metrics& m = metricsFor(font);
        if (m.em == 0)
            return textHeight(font) * 4 / 5;
        return (int)((float)m.ascent * font.size() / m.em + 0.5f);
    }

    int descent(const JZFont& font) override
    {
        const Metrics& m = metricsFor(font);
        if (m.em == 0)
            return textHeight(font) - ascent(font);
        return (int)((float)m.descent * font.size() / m.em + 0.5f);
    }

    int internalLeading(const JZFont& font) override
    {
        const Metrics& m = metricsFor(font);
        if (m.em == 0)
            return 0;
        return (int)((float)m.lineGap * font.size() / m.em + 0.5f);
    }

private:
    struct Metrics {
        UINT16 ascent = 0;
        UINT16 descent = 0;
        UINT16 lineGap = 0;
        UINT16 em = 0;
    };
    struct FmtEntry {
        std::string key;
        ComPtr<IDWriteTextFormat> fmt;
    };
    struct MetricEntry {
        std::wstring key;
        Metrics m;
    };

    static const wchar_t* familyName(const JZFont& f, std::wstring& store)
    {
        store = toWide(f.family());
        return store.empty() ? L"Microsoft YaHei" : store.c_str();
    }

    IDWriteTextFormat* formatFor(const JZFont& f)
    {
        std::lock_guard<std::mutex> lock(m_cacheMutex);
        char key[256];
        _snprintf_s(key, sizeof(key), _TRUNCATE, "%s|%d|%d",
                    f.family().empty() ? "" : f.family().c_str(), f.size(), f.style());
        for (auto& e : m_formats)
            if (e.key == key)
                return e.fmt.Get();

        std::wstring store;
        const wchar_t* fam = familyName(f, store);
        const DWRITE_FONT_WEIGHT weight =
            f.bold() ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
        const DWRITE_FONT_STYLE style =
            f.italic() ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
        const float size = (float)(f.size() > 0 ? f.size() : 12);

        ComPtr<IDWriteTextFormat> fmt;
        if (FAILED(m_dwrite->CreateTextFormat(fam, nullptr, weight, style,
                                              DWRITE_FONT_STRETCH_NORMAL, size, L"", &fmt)))
            return nullptr;
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

        FmtEntry e;
        e.key = key;
        e.fmt = fmt;
        m_formats.push_back(e);
        return m_formats.back().fmt.Get();
    }

    const Metrics& metricsFor(const JZFont& f)
    {
        std::lock_guard<std::mutex> lock(m_cacheMutex);
        std::wstring store;
        const wchar_t* fam = familyName(f, store);
        const std::wstring key(fam);
        for (auto& e : m_metrics)
            if (e.key == key)
                return e.m;

        Metrics m;
        ComPtr<IDWriteFontCollection> coll;
        UINT32 index = 0;
        BOOL exists = FALSE;
        if (SUCCEEDED(m_dwrite->GetSystemFontCollection(&coll, FALSE)) && coll &&
            SUCCEEDED(coll->FindFamilyName(fam, &index, &exists)) && exists) {
            ComPtr<IDWriteFontFamily> famObj;
            if (SUCCEEDED(coll->GetFontFamily(index, &famObj)) && famObj) {
                ComPtr<IDWriteFont> fontObj;
                if (SUCCEEDED(famObj->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL,
                                                           DWRITE_FONT_STRETCH_NORMAL,
                                                           DWRITE_FONT_STYLE_NORMAL,
                                                           &fontObj)) && fontObj) {
                    ComPtr<IDWriteFontFace> face;
                    if (SUCCEEDED(fontObj->CreateFontFace(&face)) && face) {
                        DWRITE_FONT_METRICS fm = {};
                        face->GetMetrics(&fm);
                        m.ascent = fm.ascent;
                        m.descent = fm.descent;
                        m.lineGap = fm.lineGap;
                        m.em = fm.designUnitsPerEm;
                    }
                }
            }
        }

        MetricEntry e;
        e.key = key;
        e.m = m;
        m_metrics.push_back(e);
        return m_metrics.back().m;
    }

    ComPtr<IDWriteFactory> m_dwrite;
    // list: 返回的 format/metrics 指针/引用会被调用方继续用, vector 扩容会让它们悬垂。
    std::list<FmtEntry> m_formats;
    std::list<MetricEntry> m_metrics;
    std::mutex m_cacheMutex;        // formatFor/metricsFor 的缓存可能被多线程字体度量同时访问
};

D2DFontEngine* g_fontEngine = nullptr;
int g_fontEngineRefs = 0;
std::mutex g_fontEngineLock;   // 虚拟桌面的窗口线程也会 create/destroy 后端

bool ensureFontEngine()
{
    std::lock_guard<std::mutex> lock(g_fontEngineLock);
    if (!g_fontEngine) {
        D2DFontEngine* engine = new D2DFontEngine();
        if (!engine->ready()) {
            delete engine;
            return false;
        }
        g_fontEngine = engine;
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
        JZFontMetrics::setEngine(nullptr);
        delete g_fontEngine;
        g_fontEngine = nullptr;
    }
}

} // namespace

// ============================================================================
// Impl
// ============================================================================
struct JZD2DBackend::Impl
{
    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<ID2D1HwndRenderTarget> rt;      // 窗口目标 (GPU)
    // 离屏目标: WIC 位图 (CPU 侧 32bpp 预乘 BGRA) + 绑它的渲染目标。
    // WIC 目标没有 GDI 状态, 可以长驻复用 (DC 目标做不到, 见文件头第 5 点)。
    ComPtr<IWICImagingFactory> wicFactory;
    // 像素由**我们自己**持有 (CreateBitmapFromMemory 只包一层, 不拷贝):
    // 地址永久稳定 => targetPixels 的零拷贝指针可以跨帧复用 (虚拟桌面缓存的就是它)。
    // 若改成 WIC 自己分配 + 每帧 Lock/Unlock, 指针会在下一次渲染前失效。
    std::vector<uint8_t> wicBuffer;
    ComPtr<IWICBitmap> wicBitmap;
    ComPtr<ID2D1RenderTarget> wicRt;
    HRESULT comInit = E_FAIL;              // 本次 CoInitializeEx 的结果 (成对 CoUninitialize)
    bool offscreen = false;
    bool fontEngineHeld = false;           // 本实例是否持有一份字体引擎引用
    float offscreenScale = 1.0f;           // 离屏时替代 device->scale() 的缩放
    bool vsync = true;                     // 窗口目标等待垂直刷新; false = IMMEDIATELY

    HWND hwnd = nullptr;
    unsigned physW = 0;
    unsigned physH = 0;
    JZDisplayDevice* device = nullptr;
    bool ready = false;
    bool clipPushed = false;
    float dpi = 96.0f;            // 当前已应用到 rt 的 DPI (含 DPI 缩放)

    struct TextEntry {
        std::string key;
        ComPtr<IDWriteTextFormat> fmt;
    };
    // 描边样式 (虚线/端点/连接) 缓存: 同一支笔在整帧/整程序里只建一次。
    // ⚠ 虚线的长度在 D2D 里是**线宽倍数**, 与线宽无关, 所以 key 里不含线宽。
    struct StrokeEntry {
        std::string key;
        ComPtr<ID2D1StrokeStyle> ss;
    };
    std::vector<StrokeEntry> strokes;

    // 注册的外部绘制回调 (backend-neutral; 只作用于 ShaderTask)
    std::map<JZShaderId, JZDrawFunc> drawFuncs;

    // 当前回放目标：仅在 replay 期间有效，原生 RT 留在 Impl 内部。
    // 外部绘制回调（立即模式 JZPainter）靠它把嵌套绘制流回放到同一个目标上。
    ID2D1RenderTarget* sinkRt = nullptr;
    bool nestedReplay = false;

    // 省略号 trimming sign (排版省略用), 按 TextFormat 缓存一个。
    ComPtr<IDWriteInlineObject> ellipsisSign;
    IDWriteTextFormat* ellipsisFmt = nullptr;

    struct BitmapEntry {
        const JZPixmapData* key = nullptr;
        uint64_t revision = 0;                // 上传时的内容版本 (变了就重新上传)
        std::shared_ptr<JZPixmapData> hold;   // 防止像素缓冲被回收
        ComPtr<ID2D1Bitmap> bmp;
    };
    struct ImageEntry {
        std::weak_ptr<JZImageData> src;
        std::shared_ptr<JZPixmapData> pm;
    };
    std::vector<TextEntry> texts;
    std::vector<BitmapEntry> bitmaps;
    std::vector<ImageEntry> images;

    // VertexBatch 的 CPU 光栅缓冲/纹理缓存 (同一目标/尺寸复用，避免每帧分配+建纹理)
    std::vector<uint32_t> vertexBuffer;
    ComPtr<ID2D1Bitmap> vertexBitmap;
    ID2D1RenderTarget* vertexBitmapRt = nullptr;
    unsigned vertexW = 0;
    unsigned vertexH = 0;

    IDWriteTextFormat* textFormat(const JZFont& f)
    {
        char buf[256];
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%s|%d|%d",
                    f.family().empty() ? "" : f.family().c_str(), f.size(), f.style());
        const std::string key(buf);
        for (auto& e : texts)
            if (e.key == key)
                return e.fmt.Get();

        std::wstring family = toWide(f.family());
        const wchar_t* fam = family.empty() ? L"Microsoft YaHei" : family.c_str();

        DWRITE_FONT_WEIGHT weight = f.bold() ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
        DWRITE_FONT_STYLE style = f.italic() ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
        const float size = (float)(f.size() > 0 ? f.size() : 12);

        ComPtr<IDWriteTextFormat> fmt;
        if (FAILED(dwrite->CreateTextFormat(fam, nullptr, weight, style,
                                            DWRITE_FONT_STRETCH_NORMAL, size, L"", &fmt)))
            return nullptr;
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

        TextEntry e;
        e.key = key;
        e.fmt = fmt;
        texts.push_back(e);
        return texts.back().fmt.Get();
    }

    // 虚线/端点/连接样式。Solid 返回 nullptr (D2D 的默认描边即实线)。
    ID2D1StrokeStyle* strokeStyleFor(const JZPen& pen)
    {
        if (pen.style() == JZPen::Solid || !factory)
            return nullptr;

        char buf[512];
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%d|%d|%d|%.2f",
                    (int)pen.style(), (int)pen.capStyle(), (int)pen.joinStyle(), pen.miterLimit());
        std::string key(buf);
        for (double v : pen.dashPattern()) {
            char seg[32];
            _snprintf_s(seg, sizeof(seg), _TRUNCATE, ";%.2f", v > 0.0 ? v : 0.01);
            key += seg;
        }

        for (auto& e : strokes)
            if (e.key == key)
                return e.ss.Get();

        D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties();
        props.startCap = props.endCap = props.dashCap = toD2DCap(pen.capStyle());
        props.lineJoin = toD2DJoin(pen.joinStyle());
        props.miterLimit = (float)(pen.miterLimit() > 0.0 ? pen.miterLimit() : 10.0);
        props.dashStyle = toD2DDash(pen.style());

        // 自定义模式: D2D 要求长度为正, 且要求成对 (实/空); 奇数个时补一个实长让图案闭合。
        std::vector<float> dashes;
        if (props.dashStyle == D2D1_DASH_STYLE_CUSTOM) {
            dashes.reserve(pen.dashPattern().size() + 1);
            for (double v : pen.dashPattern())
                dashes.push_back((float)(v > 0.0 ? v : 0.01));
            if (dashes.size() < 2) {
                props.dashStyle = D2D1_DASH_STYLE_SOLID;
                dashes.clear();
            } else if (dashes.size() % 2) {
                // 奇数段按 [实,空] 配对: 末尾补极短"空", 得到 [a,b,c,空] 的周期;
                // 补 dashes.front() 会让 a 连画两次, 节奏错。
                dashes.push_back(0.01f);
            }
        }

        ComPtr<ID2D1StrokeStyle> ss;
        if (FAILED(factory->CreateStrokeStyle(props,
                                              dashes.empty() ? nullptr : dashes.data(),
                                              (UINT32)dashes.size(), &ss)))
            return nullptr;

        StrokeEntry e;
        e.key = key;
        e.ss = ss;
        strokes.push_back(e);
        if (strokes.size() > 64)
            strokes.erase(strokes.begin(), strokes.begin() + 16);
        return strokes.back().ss.Get();
    }

    // 省略号 trimming sign (排版 API 的行尾省略用), 跟着 TextFormat 走。
    IDWriteInlineObject* ellipsisFor(IDWriteTextFormat* fmt)
    {
        if (!fmt || !dwrite)
            return nullptr;
        if (ellipsisSign && ellipsisFmt == fmt)
            return ellipsisSign.Get();
        ComPtr<IDWriteInlineObject> sign;
        if (FAILED(dwrite->CreateEllipsisTrimmingSign(fmt, &sign)) || !sign)
            return nullptr;
        ellipsisSign = sign;
        ellipsisFmt = fmt;
        return ellipsisSign.Get();
    }

    ID2D1Bitmap* bitmapFor(const std::shared_ptr<JZPixmapData>& pm, ID2D1RenderTarget* target)
    {
        // 像素布局(BGRA 预乘)与版本号都从平台实现拿 —— JZPixmap.h 对外不提这些
        const uint8_t* pixels = pm ? JZPixmapAccess::pixels(pm.get()) : nullptr;
        if (!pixels || pm->width() <= 0 || pm->height() <= 0)
            return nullptr;
        const uint64_t revision = JZPixmapAccess::revision(pm.get());

        const UINT32 rowBytes = (UINT32)(pm->width() * 4);
        const D2D1_RECT_U full = D2D1::RectU(0, 0, (UINT32)pm->width(), (UINT32)pm->height());

        // 线性查找: 同时在用的位图通常只有几张 (图标/纹理), 比哈希表更省
        for (auto& e : bitmaps) {
            if (e.key == pm.get() && e.hold.get() == pm.get()) {
                if (e.revision == revision)
                    return e.bmp.Get();
                // 内容变了: 引用的是设备帧缓冲, 对象没换但内存被重画 (桌面每一帧都是)
                // -> 原地更新纹理, 不重建 (重建会让缓存随帧数膨胀)。
                if (e.bmp && SUCCEEDED(e.bmp->CopyFromMemory(&full, pixels, rowBytes))) {
                    e.revision = revision;
                    return e.bmp.Get();
                }
                break;      // 更新失败: 走下面的重建
            }
        }

        const D2D1_SIZE_U size = D2D1::SizeU((UINT32)pm->width(), (UINT32)pm->height());
        const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);      // 位图 DPI 只影响 DrawBitmap 的"默认尺寸", 我们总是给目标矩形

        ComPtr<ID2D1Bitmap> bmp;
        if (!target ||
            FAILED(target->CreateBitmap(size, pixels, rowBytes, &props, &bmp)))
            return nullptr;

        BitmapEntry e;
        e.key = pm.get();
        e.revision = revision;
        e.hold = pm;
        e.bmp = bmp;
        bitmaps.push_back(e);

        // 简单的容量上限: 位图缓存持有 CPU 侧 pixmap, 不设上限会随截图/图片流无限涨
        if (bitmaps.size() > 256) {
            bitmaps.erase(bitmaps.begin(), bitmaps.begin() + 64);
        }
        return bitmaps.back().bmp.Get();
    }

    std::shared_ptr<JZPixmapData> imagePixmap(const std::shared_ptr<JZImageData>& img)
    {
        for (auto& e : images) {
            if (std::shared_ptr<JZImageData> alive = e.src.lock())
                if (alive.get() == img.get())
                    return e.pm;
        }
        const JZPixmap pm = JZPixmap::fromImage(JZImage::fromData(img));
        if (pm.isNull())
            return nullptr;
        ImageEntry e;
        e.src = img;
        e.pm = pm.data();
        images.push_back(e);
        return e.pm;
    }

    void purgeImages()
    {
        if (images.empty())
            return;
        std::vector<ImageEntry> keep;
        keep.reserve(images.size());
        for (auto& e : images)
            if (!e.src.expired())
                keep.push_back(e);
        images.swap(keep);
    }

    // ---- 离屏像素访问 ----
    // 像素缓冲由本对象持有 (wicBuffer): 地址在 init 到 resize/destroy 之间恒定, 上层可长期缓存。
    // 内容由 syncPixels() 在每次 EndDraw 之后从 WIC 位图同步一次。
    uint8_t* pixels()
    {
        if (!offscreen || wicBuffer.empty())
            return nullptr;
        return wicBuffer.data();
    }

    // WIC 位图 -> wicBuffer。D2D 的 WIC 目标只写它自己的位图, 不碰调用方给的内存,
    // 这一拷绕不开 (一次整屏 memcpy: 900x700 ≈ 2.5MB)。
    void syncPixels()
    {
        if (!offscreen || !wicBitmap || wicBuffer.empty())
            return;
        WICRect rc = { 0, 0, (INT)physW, (INT)physH };
        ComPtr<IWICBitmapLock> lk;
        if (FAILED(wicBitmap->Lock(&rc, WICBitmapLockRead, &lk)))
            return;
        UINT cbSize = 0, stride = 0;
        BYTE* src = nullptr;
        if (FAILED(lk->GetDataPointer(&cbSize, &src)) || !src)
            return;
        if (FAILED(lk->GetStride(&stride)))
            return;
        const size_t rowBytes = (size_t)physW * 4;
        if (stride == rowBytes) {
            std::memcpy(wicBuffer.data(), src, rowBytes * physH);
        } else {
            for (unsigned y = 0; y < physH; ++y)
                std::memcpy(wicBuffer.data() + (size_t)y * rowBytes,
                            src + (size_t)y * stride, rowBytes);
        }
    }

    // 懒建/重建离屏目标 (init 建一次; 只有 EndDraw 报 RECREATE_TARGET 才需要重建)
    bool ensureOffscreenTarget()
    {
        if (wicRt)
            return true;
        if (!factory || !wicBitmap)
            return false;
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        const HRESULT hr = factory->CreateWicBitmapRenderTarget(wicBitmap.Get(), props,
                                                                wicRt.GetAddressOf());
        if (FAILED(hr)) {
            std::fprintf(stderr, "[d2d] CreateWicBitmapRenderTarget hr=0x%08lX\n", (unsigned long)hr);
            return false;
        }
        dpi = -1.0f;    // 新 target 默认 96 DPI, 标记让下一帧重新 SetDpi
        vertexBitmap.Reset();
        vertexBitmapRt = nullptr;
        return true;
    }

    void release()
    {
        // 字体引擎引用 (与 init 的成功路径严格对称)
        if (fontEngineHeld) {
            fontEngineHeld = false;
            dropFontEngine();
        }

        texts.clear();
        strokes.clear();
        ellipsisSign.Reset();
        ellipsisFmt = nullptr;
        bitmaps.clear();
        images.clear();
        vertexBuffer.clear();
        vertexBitmap.Reset();
        vertexBitmapRt = nullptr;
        vertexW = vertexH = 0;
        rt.Reset();
        wicRt.Reset();                 // 目标先松开位图
        wicBitmap.Reset();             // 位图只是包着 wicBuffer 的壳
        wicBuffer.clear();             // 像素最后释放
        wicFactory.Reset();
        if (comInit == S_OK) {         // 只有本实例真正初始化过 COM 才配对
            CoUninitialize();
        }
        comInit = E_FAIL;
        offscreen = false;
        dwrite.Reset();
        factory.Reset();
        ready = false;
        clipPushed = false;
        physW = physH = 0;
        hwnd = nullptr;
    }
};

// ============================================================================
// 生命周期
// ============================================================================
JZD2DBackend::JZD2DBackend()
    : m_d(new Impl)
{
}

JZD2DBackend::~JZD2DBackend()
{
    destroy();
}

bool JZD2DBackend::available()
{
    static int cached = -1;      // -1 未知, 0 不可用, 1 可用
    if (cached < 0) {
        ComPtr<ID2D1Factory> f;
        cached = SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                             __uuidof(ID2D1Factory), nullptr,
                                             reinterpret_cast<void**>(f.GetAddressOf()))) ? 1 : 0;
    }
    return cached == 1;
}

bool JZD2DBackend::addDrawFunc(JZShaderId id, JZDrawFunc func)
{
    if (!m_d || !func || id <= JZShaderTexture)
        return false;
    m_d->drawFuncs[id] = func;
    return true;
}

void JZD2DBackend::removeDrawFunc(JZShaderId id)
{
    if (m_d)
        m_d->drawFuncs.erase(id);
}

bool JZD2DBackend::acquireFontEngine()
{
    return ensureFontEngine();
}

void JZD2DBackend::releaseFontEngine()
{
    dropFontEngine();
}

bool JZD2DBackend::init(JZDisplayDevice* device, void* target,
                        unsigned physicalW, unsigned physicalH)
{
    if (physicalW == 0 || physicalH == 0)
        return false;

    Impl& d = *m_d;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory),
                                 nullptr, reinterpret_cast<void**>(d.factory.GetAddressOf()))))
        return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(d.dwrite.GetAddressOf()))))
        return false;

    d.device = device;
    d.physW = physicalW;
    d.physH = physicalH;

    // 字体度量引擎 (进程级, 引用计数); 失败分支统一走 d.release() 撤销。
    if (!ensureFontEngine()) {
        d.release();
        return false;
    }
    d.fontEngineHeld = true;

    // 离屏: WIC 位图 (32bppPBGRA, 预乘) + WIC 渲染目标。
    // 位图内存就是 targetPixels 要的 PARGB 布局, 零转换; 目标直接写这块内存,
    // 中间没有 HDC, 所以不存在 DC 目标那套"跨帧丢绘制"的问题。
    if (!target) {
        // WIC 工厂要走 COM。线程可能已被别处初始化(甚至按 MTA): RPC_E_CHANGED_MODE
        // 表示 COM 可用、只是模式不同, 这种情况不能也没必要配对 CoUninitialize。
        d.comInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (FAILED(d.comInit) && d.comInit != RPC_E_CHANGED_MODE) {
            d.comInit = E_FAIL;
            d.release();
            return false;
        }

        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(d.wicFactory.GetAddressOf())))) {
            d.release();
            return false;
        }
        // 位图内存由 WIC 分配 (CacheOnLoad), 我们只保留一份地址稳定的输出副本 wicBuffer。
        // 为什么不 CreateBitmapFromMemory 让它零拷贝: 实测 D2D 渲染目标会写进 WIC 内部的
        // 缓存副本, 传进去的缓冲始终是全 0 —— 省不掉同步, 就别留这个错觉。
        if (FAILED(d.wicFactory->CreateBitmap(physicalW, physicalH,
                                              GUID_WICPixelFormat32bppPBGRA,
                                              WICBitmapCacheOnLoad,
                                              d.wicBitmap.GetAddressOf()))) {
            d.release();
            return false;
        }
        d.wicBuffer.assign((size_t)physicalW * physicalH * 4, 0);
        if (!d.ensureOffscreenTarget()) {
            d.release();
            return false;
        }
        d.offscreen = true;
        d.ready = true;
        return true;
    }

    // 必须是**真实** Win32 窗口: 虚拟桌面的窗口后端给的是自己的窗口对象 (不是 HWND),
    // 拿它去建 HwndRenderTarget 只会在渲染期静默失败 —— 提前拒绝。
    if (!IsWindow((HWND)target)) {
        d.release();
        return false;
    }

    d.hwnd = (HWND)target;
    d.ready = true;
    return true;
}

void JZD2DBackend::destroy()
{
    if (m_d)
        m_d->release();
}

void JZD2DBackend::resizeSwapChain(unsigned physicalW, unsigned physicalH)
{
    Impl& d = *m_d;
    if (!d.ready || physicalW == 0 || physicalH == 0)
        return;

    // 离屏位图尺寸固定, 变了只能整体重建 (WIC 位图不可 resize)。
    // ⚠ 尺寸没变必须直接返回: 上层 (虚拟桌面 compose) 每帧都会调 resize,
    //   无条件 destroy/init 会反复重建 DIB 并打乱 D2D 目标状态, 绘制结果丢失。
    if (d.offscreen) {
        if (physicalW == d.physW && physicalH == d.physH)
            return;
        JZDisplayDevice* dev = d.device;
        destroy();
        init(dev, nullptr, physicalW, physicalH);
        return;
    }

    d.physW = physicalW;
    d.physH = physicalH;
    if (d.rt) {
        if (FAILED(d.rt->Resize(D2D1::SizeU(physicalW, physicalH)))) {
            d.rt.Reset();     // 设备丢了: 下一帧重建
            d.dpi = -1.0f;    // 新 target 是默认 96 DPI, 必须重新 SetDpi
        }
    }
}

void JZD2DBackend::setVSyncEnabled(bool enabled)
{
    if (!m_d || m_d->vsync == enabled)
        return;
    m_d->vsync = enabled;
    // PRESENT_OPTIONS 只在 CreateHwndRenderTarget 时生效; 松开旧目标, 下一帧按新选项重建。
    if (m_d->rt) {
        m_d->rt.Reset();
        m_d->dpi = -1.0f;
        m_d->texts.clear();
        m_d->vertexBitmap.Reset();
        m_d->vertexBitmapRt = nullptr;
    }
}

void JZD2DBackend::rebuildFonts()
{
    if (!m_d)
        return;
    m_d->texts.clear();       // 字号是 DIP, 跟着 DPI 走; 这里只是清掉旧缓存
    // 省略号按 TextFormat 指针缓存; 旧 fmt 已释放, 新分配可能复用地址 ⇒ 必须一起失效。
    m_d->ellipsisSign.Reset();
    m_d->ellipsisFmt = nullptr;
}

JZSize JZD2DBackend::targetSize() const
{
    if (!m_d)
        return JZSize();
    const float s = (m_d->device && m_d->device->scale() > 0.0f)
        ? m_d->device->scale() : 1.0f;
    return JZSize((int)std::lround(m_d->physW / s),
                  (int)std::lround(m_d->physH / s));
}

// 反预乘查表: tbl[a][premul] = premul * 255 / a (四舍五入)。
// 逐像素整数除法是 snapshot 的瓶颈(实测 265 万像素 3 次除法 ~11ms; 查表 ~3.5ms),
// 256x256 表仅 64KB, 进程级共享, 一次初始化。
static const uint8_t* unpremulTable()
{
    static uint8_t table[256 * 256];
    static bool ready = [](){
        for (int a = 0; a < 256; ++a) {
            for (int v = 0; v < 256; ++v)
                table[a * 256 + v] = (uint8_t)(a ? std::min(255, (v * 255 + a / 2) / a) : 0);
        }
        return true;
    }();
    (void)ready;
    return table;
}

// 预乘查表: tbl[a][straight] = straight * a / 255 (四舍五入)。image (RGBA 直 alpha) 写进
// WIC 位图 (BGRA 预乘) 时用。与 unpremulTable 一样是 256x256/64KB、进程级共享。
// 逐像素 float 乘加在 Debug 下实测 800x600 要 ~5.5ms (是"empty painter"剩下的主要成本),
// 查表 ~1.35ms, 且结果与 (uint8_t)(v * (a/255.0f) + 0.5f) 逐像素一致。
static const uint8_t* premulTable()
{
    static uint8_t table[256 * 256];
    static bool ready = [](){
        for (int a = 0; a < 256; ++a) {
            for (int v = 0; v < 256; ++v)
                table[a * 256 + v] = (uint8_t)((v * a + 127) / 255);
        }
        return true;
    }();
    (void)ready;
    return table;
}

bool JZD2DBackend::snapshot(JZImage& out)
{
    Impl& d = *m_d;
    out = JZImage();
    if (!d.ready)
        return false;

    // 离屏: 像素就在 WIC 位图的 CPU 内存里, 加读锁直接拷。
    // BGRA 预乘 -> RGBA 直 alpha (与 renderToImage 同一口径; 只换 R/B 会让半透明边发黑)。
    if (d.offscreen) {
        const uint8_t* src = d.pixels();
        if (!src)
            return false;
        const unsigned w = d.physW;
        const unsigned h = d.physH;
        const size_t sstride = (size_t)w * 4;
        std::vector<unsigned char> rgba((size_t)w * h * 4);
        uint32_t* dst32 = reinterpret_cast<uint32_t*>(rgba.data());
        const uint8_t* tbl = unpremulTable();
        for (unsigned y = 0; y < h; ++y) {
            const uint32_t* row = reinterpret_cast<const uint32_t*>(src + (size_t)y * sstride);
            uint32_t* dst = dst32 + (size_t)y * w;
            for (unsigned x = 0; x < w; ++x) {
                const uint32_t v = row[x];
                const unsigned b = v & 0xFFu, g = (v >> 8) & 0xFFu;
                const unsigned r = (v >> 16) & 0xFFu, a = (v >> 24) & 0xFFu;
                // D2D/WIC 是预乘 BGRA; 查表反预乘回直 alpha (只按 R/B 换会糊半透明边)。
                dst[x] = (uint32_t)tbl[a * 256 + r]
                       | ((uint32_t)tbl[a * 256 + g] << 8)
                       | ((uint32_t)tbl[a * 256 + b] << 16)
                       | (v & 0xFF000000u);
            }
        }
        out = JZImage::fromRGBA(rgba.data(), (int)w, (int)h);
        return !out.isNull();
    }

    if (!d.hwnd)
        return false;

    // GPU 目标的像素在 D3D 的交换链里, D2D 的 HwndRenderTarget 不提供 CPU 回读
    // (D2D1.1 的 CopyFromRenderTarget 需要 DeviceContext, HWND 目标拿不到)。
    // 退一步: 走 PrintWindow(PW_RENDERFULLCONTENT) 从 DWM 拿客户区合成结果 ——
    // 与 JZWidget::grab / JZScreen::grabWindow 是同一条路, 对 D2D/DX 窗口有效,
    // 被遮挡也能抓到。代价是一次合成往返 (ms 级), 所以只用于"取帧/快照", 不进渲染循环。
    out = JZScreen::grabWindow(d.hwnd);
    return !out.isNull();
}

const uint8_t* JZD2DBackend::targetMemory(int& w, int& h, int& stride) const
{
    // m_d 是 unique_ptr: const 方法里解引用仍拿到非 const 的 Impl。
    Impl& d = *m_d;
    const uint8_t* bits = d.pixels();
    if (!bits) {
        w = h = stride = 0;
        return nullptr;
    }
    w = (int)d.physW;
    h = (int)d.physH;
    stride = (int)d.physW * 4;
    return bits;
}

// 帧缓冲 -> 显示位图(零拷贝)。像素格式(BGRA 预乘)只在本文件与 JZPixmapWin32.cpp 里出现,
// 框架侧拿到的只是一个只读 JZPixmap。
bool JZD2DBackend::targetPixmap(JZPixmap& out) const
{
    out = JZPixmap();
    int w = 0, h = 0, stride = 0;
    const uint8_t* px = targetMemory(w, h, stride);
    if (!px || w <= 0 || h <= 0 || stride != w * 4)
        return false;                 // 无离屏帧缓冲: 调用方退回 snapshot + JZPixmap::fromImage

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

// 合成到已有 image (JZPainter(JZImage&) 的离屏路径)。用临时离屏后端, 不影响本实例窗口目标。
bool JZD2DBackend::renderToImage(JZImage& image, JZLayer* layer, float scale)
{
    if (image.isNull() || !layer)
        return false;
    const int w = image.width();
    const int h = image.height();
    if (w <= 0 || h <= 0)
        return false;

    // 本实例自己已经是同尺寸的离屏后端 (jzRenderLayerToImage 的线程级复用后端) ⇒ 直接用它。
    // 否则 (窗口后端 / 尺寸不符) 另开一个一次性离屏后端, 不动本实例的窗口目标。
    Impl& self = *m_d;
    if (self.offscreen && self.ready && (int)self.physW == w && (int)self.physH == h)
        return renderLayerIntoImage(image, layer, scale);

    JZD2DBackend tmp;
    if (!tmp.init(nullptr, nullptr, (unsigned)w, (unsigned)h) || !tmp.m_d)
        return false;

    return tmp.renderLayerIntoImage(image, layer, scale);
}

// 离屏合成的实现体: this 必须是**已经 init 成 image 同尺寸**的离屏后端。
// renderToImage (一次性后端) 与 jzRenderLayerToImage (线程级复用后端) 共用。
//
// ⚠ 这里**故意不做**"没有图元任务就跳过像素转换"的 early-out: 那样会让
// sprite_bench 的 `empty painter` 探针 (docs/todo.md T7 的固定开销度量) 变成 0,
// 但真实绘制路径里总有图元, 收益全是假的。固定开销就该如实量出来。
bool JZD2DBackend::renderLayerIntoImage(JZImage& image, JZLayer* layer, float scale)
{
    if (image.isNull() || !layer || !m_d)
        return false;
    const int w = image.width();
    const int h = image.height();
    if (w <= 0 || h <= 0)
        return false;

    const auto data = image.data();
    uint8_t* imgPixels = data ? data->pixels() : nullptr;
    if (!imgPixels)
        return false;

    Impl& d = *m_d;
    if (!d.offscreen || (int)d.physW != w || (int)d.physH != h)
        return false;                // 后端尺寸与 image 不符: 调用方必须先 init 成同尺寸
    if (!d.ensureOffscreenTarget())
        return false;

    // 把 image 现有内容写进 WIC 位图 (D2D 是在这张图上叠加, 不是叠加到我们的副本上),
    // 写完立刻解锁 —— 渲染期间 D2D 要独占它。image 是 RGBA8888 非预乘, 位图要 BGRA 预乘。
    {
        const uint8_t* ptbl = premulTable();
        WICRect rc = { 0, 0, w, h };
        ComPtr<IWICBitmapLock> lock;
        UINT cbSize = 0, wstride = 0;
        BYTE* bits = nullptr;
        if (FAILED(d.wicBitmap->Lock(&rc, WICBitmapLockWrite, &lock)) ||
            FAILED(lock->GetDataPointer(&cbSize, &bits)) ||
            FAILED(lock->GetStride(&wstride)))
            return false;

        for (int y = 0; y < h; ++y) {
            uint8_t* dst = bits + (size_t)y * wstride;
            const uint8_t* srcRow = imgPixels + (size_t)y * w * 4;
            for (int x = 0; x < w; ++x) {
                const uint8_t r = srcRow[x * 4 + 0];
                const uint8_t g = srcRow[x * 4 + 1];
                const uint8_t b = srcRow[x * 4 + 2];
                const uint8_t a = srcRow[x * 4 + 3];
                const uint8_t* t = ptbl + a * 256;   // 查表预乘 (与 float 版逐像素一致)
                dst[x * 4 + 0] = t[b];
                dst[x * 4 + 1] = t[g];
                dst[x * 4 + 2] = t[r];
                dst[x * 4 + 3] = a;
            }
        }
    }

    // 保留 image 既有内容 (离屏从不主动清屏), 逻辑单位按 scale 换算
    d.offscreenScale = (scale > 0.0f) ? scale : 1.0f;
    d.dpi = -1.0f;                   // 强制首帧 SetDpi
    render(layer);

    // 缓冲预乘 BGRA -> image 非预乘 RGBA
    const uint8_t* outBits = d.pixels();
    if (!outBits)
        return false;
    const size_t rstride = (size_t)w * 4;
    const uint8_t* tbl = unpremulTable();
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = outBits + (size_t)y * rstride;
        uint8_t* dstRow = imgPixels + (size_t)y * w * 4;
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
    return true;
}

// ============================================================================
// CPU 三角形光栅 (D2D1.0 没有逐顶点颜色插值; Triangles 走这里后合成)
// ============================================================================
namespace {

struct JZRasterVertex {
    float x = 0, y = 0;
    float r = 0, g = 0, b = 0, a = 0;
};

inline float jzEdge(float ax, float ay, float bx, float by, float px, float py)
{
    return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
}

// dst: 32bpp BGRA **预乘**; clipR/clipB 为开区间。
void jzRasterTriangle(std::vector<uint32_t>& dst, int w, int h,
                      int clipL, int clipT, int clipR, int clipB,
                      const JZRasterVertex& v0, const JZRasterVertex& v1,
                      const JZRasterVertex& v2)
{
    const float area = jzEdge(v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
    if (std::fabs(area) < 1e-6f)
        return;
    const float invArea = 1.0f / area;

    const float minX = std::min(v0.x, std::min(v1.x, v2.x));
    const float maxX = std::max(v0.x, std::max(v1.x, v2.x));
    const float minY = std::min(v0.y, std::min(v1.y, v2.y));
    const float maxY = std::max(v0.y, std::max(v1.y, v2.y));

    int x0 = std::max(clipL, (int)std::floor(minX));
    int x1 = std::min(clipR, (int)std::ceil(maxX));
    int y0 = std::max(clipT, (int)std::floor(minY));
    int y1 = std::min(clipB, (int)std::ceil(maxY));
    if (x0 >= x1 || y0 >= y1)
        return;

    for (int y = y0; y < y1; ++y) {
        const float py = (float)y + 0.5f;
        for (int x = x0; x < x1; ++x) {
            const float px = (float)x + 0.5f;
            const float w0 = jzEdge(v1.x, v1.y, v2.x, v2.y, px, py) * invArea;
            const float w1 = jzEdge(v2.x, v2.y, v0.x, v0.y, px, py) * invArea;
            const float w2 = jzEdge(v0.x, v0.y, v1.x, v1.y, px, py) * invArea;
            if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f)
                continue;

            const float a = w0 * v0.a + w1 * v1.a + w2 * v2.a;
            if (a <= 0.0f)
                continue;
            const float r = w0 * v0.r + w1 * v1.r + w2 * v2.r;
            const float g = w0 * v0.g + w1 * v1.g + w2 * v2.g;
            const float b = w0 * v0.b + w1 * v1.b + w2 * v2.b;

            uint32_t& d = dst[(size_t)y * w + x];
            const float da = (float)((d >> 24) & 0xFFu) / 255.0f;
            const float dr = (float)((d >> 16) & 0xFFu) / 255.0f;
            const float dg = (float)((d >> 8) & 0xFFu) / 255.0f;
            const float db = (float)(d & 0xFFu) / 255.0f;
            const float invA = 1.0f - a;
            const float outA = a + da * invA;
            const float outR = r * a + dr * invA;
            const float outG = g * a + dg * invA;
            const float outB = b * a + db * invA;

            const uint32_t R = (uint32_t)std::lround(std::min(1.0f, outR) * 255.0f);
            const uint32_t G = (uint32_t)std::lround(std::min(1.0f, outG) * 255.0f);
            const uint32_t B = (uint32_t)std::lround(std::min(1.0f, outB) * 255.0f);
            const uint32_t A = (uint32_t)std::lround(std::min(1.0f, outA) * 255.0f);
            d = B | (G << 8) | (R << 16) | (A << 24);
        }
    }
}

} // namespace

// ============================================================================
// 回放
// ============================================================================
void JZD2DBackend::render(JZLayer* layer)
{
    if (!layer)
        return;
    Impl& d = *m_d;
    if (!d.ready) {
        layer->clearTasks();
        return;
    }

    ID2D1RenderTarget* rt = nullptr;
    if (d.offscreen) {
        if (!d.ensureOffscreenTarget()) {
            layer->clearTasks();
            return;
        }
        rt = d.wicRt.Get();
    } else {
        // 窗口目标懒创建 (init 后第一次 render / resize 后 / 设备丢失后)
        if (!d.rt) {
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            const D2D1_PRESENT_OPTIONS present = d.vsync
                ? D2D1_PRESENT_OPTIONS_NONE
                : D2D1_PRESENT_OPTIONS_IMMEDIATELY;
            D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps = D2D1::HwndRenderTargetProperties(
                d.hwnd, D2D1::SizeU(d.physW, d.physH), present);
            if (FAILED(d.factory->CreateHwndRenderTarget(props, hwndProps, d.rt.GetAddressOf()))) {
                layer->clearTasks();
                return;           // 创建失败: 本帧不画 (下一帧再试)
            }
        }
        rt = d.rt.Get();
    }
    if (!rt) {
        layer->clearTasks();
        return;
    }

    d.purgeImages();

    // DPI = 96 * 控件缩放: 于是"逻辑像素 == DIP", 变换里不再需要 Scale(s)。
    // 好处: 文本按物理分辨率栅格化 (不糊), 圆角/笔宽也按真实 DPI 计算。
    const float s = d.offscreen ? d.offscreenScale
                                : (d.device ? (float)d.device->scale() : 1.0f);
    const float dpi = 96.0f * (s > 0.0f ? s : 1.0f);
    if (std::fabs(dpi - d.dpi) > 0.01f) {
        rt->SetDpi(dpi, dpi);
        d.dpi = dpi;
    }

    rt->BeginDraw();
    // 不主动清屏: 窗口目标每帧整窗重绘(覆盖全部像素), 离屏目标由调用方按脏区增量合成
    // (见 JZVirtualDevice::compose) —— 两者都不需要后端替它们擦掉上一帧。
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->SetTransform(D2D1::Matrix3x2F::Identity());

    replay(layer, rt);

    if (d.clipPushed) {
        rt->PopAxisAlignedClip();
        d.clipPushed = false;
    }

    const HRESULT hr = rt->EndDraw();
    if (FAILED(hr) && d.offscreen)
        std::fprintf(stderr, "[d2d] EndDraw(offscreen) hr=0x%08lX\n", (unsigned long)hr);
    if (hr == D2DERR_RECREATE_TARGET) {
        d.dpi = -1.0f;            // 重建出来的 target 回到 96 DPI, 强制下一帧重设
        d.vertexBitmap.Reset();   // 目标级资源随 target 一起失效
        d.vertexBitmapRt = nullptr;
        if (d.offscreen) {
            d.wicRt.Reset();      // 下一帧重建 (WIC 位图内容保留)
        } else {
            d.rt.Reset();         // 下一帧重建
            d.texts.clear();
        }
    }
    // 离屏: 把 WIC 位图同步到地址稳定的输出缓冲 (targetPixels / snapshot 读的就是它)。
    if (d.offscreen)
        d.syncPixels();

    layer->clearTasks();
}

void JZD2DBackend::replayLayerInCurrentStream(JZLayer* layer)
{
    Impl& d = *m_d;
    if (!layer || !d.sinkRt || d.nestedReplay)
        return;
    d.nestedReplay = true;
    D2D1_MATRIX_3X2_F savedTransform;
    d.sinkRt->GetTransform(&savedTransform);
    const bool savedClip = d.clipPushed;
    replay(layer, d.sinkRt);
    // 嵌套 painter 的 Push/Pop 会重设世界变换；外层变换必须保留。
    d.sinkRt->SetTransform(savedTransform);
    d.clipPushed = savedClip;
    d.nestedReplay = false;
}

void JZD2DBackend::replay(JZLayer* layer, ID2D1RenderTarget* rt)
{
    Impl& d = *m_d;
    ID2D1Factory* factory = d.factory.Get();
    if (!rt || !factory)
        return;

    std::vector<StreamState> stack;
    StreamState cur;
    // 本帧创建的刷子: 裸指针统一持有, replay 末尾统一 Release (整帧画完才放)。
    // 用基类指针存, 纯色/渐变/纹理刷都能塞进来, 释放时靠虚析构dispatch 到具体类型。
    std::vector<ID2D1Brush*> brushPool;

    auto solid = [&](const JZColor& c, uint8_t opacity) -> ID2D1Brush* {
        ID2D1SolidColorBrush* br = nullptr;
        if (FAILED(rt->CreateSolidColorBrush(toD2DColor(c, opacity), &br)) || !br)
            return nullptr;
        brushPool.push_back(br);
        return br;
    };

    // JZBrush (纯色 / 线性渐变 / 径向渐变 / 纹理) -> D2D 刷子。
    // opacity 是任务级不透明度, 与画刷自身 opacity 相乘 (与纯色路径的 alpha 口径一致)。
    auto makeBrush = [&](const JZBrush& b, uint8_t opacity) -> ID2D1Brush* {
        const uint8_t opa = (uint8_t)(((int)opacity * (int)b.opacity() + 127) / 255);

        if (b.style() == JZBrush::Texture) {
            const JZPixmap pm = b.texture();
            ID2D1Bitmap* bmp = d.bitmapFor(pm.data(), rt);
            if (!bmp)
                return solid(b.color(), opa);
            // 平铺用 WRAP (CLAMP 会把边缘像素拉成一条); 采样跟当前插值状态。
            const D2D1_BITMAP_BRUSH_PROPERTIES props = D2D1::BitmapBrushProperties(
                D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP,
                cur.smoothPixmap ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR
                                 : D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            ID2D1BitmapBrush* bb = nullptr;
            if (FAILED(rt->CreateBitmapBrush(bmp, props,
                                             D2D1::BrushProperties((float)opa / 255.0f), &bb)) || !bb)
                return solid(b.color(), opa);
            brushPool.push_back(bb);
            return bb;
        }

        if (b.style() == JZBrush::Solid)
            return solid(b.color(), opa);

        // 渐变: 停靠点必须先按位置升序 (D2D 不接受乱序), alpha 乘上两级不透明度
        std::vector<D2D1_GRADIENT_STOP> stops;
        stops.reserve(b.gradientStops().size());
        for (const auto& s : b.gradientStops()) {
            D2D1_GRADIENT_STOP gs;
            gs.position = (float)std::min(1.0, std::max(0.0, s.pos));
            gs.color = toD2DColor(s.color, opa);
            stops.push_back(gs);
        }
        std::stable_sort(stops.begin(), stops.end(),
                         [](const D2D1_GRADIENT_STOP& a, const D2D1_GRADIENT_STOP& c) {
                             return a.position < c.position;
                         });
        if (stops.size() < 2)
            return solid(b.color(), opa);

        ID2D1GradientStopCollection* coll = nullptr;
        if (FAILED(rt->CreateGradientStopCollection(stops.data(), (UINT32)stops.size(),
                                                    D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &coll)) ||
            !coll)
            return solid(b.color(), opa);

        ID2D1Brush* out = nullptr;
        if (b.style() == JZBrush::LinearGradient) {
            ID2D1LinearGradientBrush* lg = nullptr;
            const D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES p = D2D1::LinearGradientBrushProperties(
                D2D1::Point2F((float)b.gradientFrom().x(), (float)b.gradientFrom().y()),
                D2D1::Point2F((float)b.gradientTo().x(), (float)b.gradientTo().y()));
            if (SUCCEEDED(rt->CreateLinearGradientBrush(p, coll, &lg)) && lg)
                out = lg;
        } else {
            ID2D1RadialGradientBrush* rg = nullptr;
            const D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES p = D2D1::RadialGradientBrushProperties(
                D2D1::Point2F((float)b.gradientCenter().x(), (float)b.gradientCenter().y()),
                D2D1::Point2F(0.0f, 0.0f),
                (float)std::max(0.01, b.gradientRadiusX()),
                (float)std::max(0.01, b.gradientRadiusY()));
            if (SUCCEEDED(rt->CreateRadialGradientBrush(p, coll, &rg)) && rg)
                out = rg;
        }
        coll->Release();      // 刷子已持有一份引用
        if (!out)
            return solid(b.color(), opa);
        brushPool.push_back(out);
        return out;
    };

    // 把当前状态施加到 rt: 世界变换 + 显示坐标裁剪。
    // 裁剪与 GDI+ 语义一致是**显示坐标的轴对齐矩形** —— 所以先在 identity 下 Push,
    // 再设回世界变换 (D2D 在 Push 时就按当时的变换固化了裁剪区域)。
    auto apply = [&](const StreamState& st) {
        if (d.clipPushed) {
            rt->PopAxisAlignedClip();
            d.clipPushed = false;
        }
        const JZMatrix2D world = JZMatrix2D::translation(st.ox, st.oy).multiplied(st.transform);
        if (!st.clip.isEmpty()) {
            rt->SetTransform(D2D1::Matrix3x2F::Identity());
            const float x0 = (float)st.clip.x();
            const float y0 = (float)st.clip.y();
            const float x1 = (float)(st.clip.x() + st.clip.width());
            const float y1 = (float)(st.clip.y() + st.clip.height());
            rt->PushAxisAlignedClip(D2D1::RectF(x0, y0, x1, y1),
                                    D2D1_ANTIALIAS_MODE_ALIASED);
            d.clipPushed = true;
        }
        rt->SetTransform(toD2DMatrix(world));
    };

    // 顶点批: v1 只实现 Solid (逐顶点色)。D2D1.0 没有逐顶点着色器,
    // 这里 CPU 光栅到一张透明 BGRA 缓冲, 再按当前绘制流位置合成。
    auto drawVertexBatch = [&](const JZVertexBatchTask* t, const StreamState& st) {
        if (!t || t->shader != JZShaderSolid)
            return;
        if (t->vertexCount <= 0 || t->vertex.constData() == nullptr)
            return;
        if ((t->vertexCount % 3) != 0)
            return;
        const long long need = (long long)t->vertexCount * (long long)sizeof(JZVertex);
        if (need <= 0 || (long long)t->vertex.size() < need)
            return;

        const int w = (int)d.physW;
        const int h = (int)d.physH;
        if (w <= 0 || h <= 0)
            return;

        const float s = (d.dpi > 1.0f) ? d.dpi / 96.0f : 1.0f;
        const JZMatrix2D world = JZMatrix2D::translation(st.ox, st.oy).multiplied(st.transform);

        int clipL = 0, clipT = 0, clipR = w, clipB = h;
        if (!st.clip.isEmpty()) {
            clipL = (int)std::floor((float)st.clip.x() * s);
            clipT = (int)std::floor((float)st.clip.y() * s);
            clipR = (int)std::ceil((float)(st.clip.x() + st.clip.width()) * s);
            clipB = (int)std::ceil((float)(st.clip.y() + st.clip.height()) * s);
            clipL = std::max(0, std::min(w, clipL));
            clipT = std::max(0, std::min(h, clipT));
            clipR = std::max(0, std::min(w, clipR));
            clipB = std::max(0, std::min(h, clipB));
        }
        if (clipL >= clipR || clipT >= clipB)
            return;

        if (d.vertexBuffer.size() != (size_t)w * (size_t)h) {
            d.vertexBuffer.assign((size_t)w * (size_t)h, 0);
            d.vertexBitmap.Reset();
            d.vertexBitmapRt = nullptr;
            d.vertexW = d.vertexH = 0;
        } else {
            std::fill(d.vertexBuffer.begin(), d.vertexBuffer.end(), 0);
        }
        std::vector<uint32_t>& pixels = d.vertexBuffer;
        auto load = [&](int idx, JZRasterVertex& out) {
            JZVertex v;
            std::memcpy(&v, t->vertex.constData() + (size_t)idx * sizeof(JZVertex),
                        sizeof(JZVertex));
            double dx = 0, dy = 0;
            world.map((double)v.pos.x(), (double)v.pos.y(), dx, dy);
            out.x = (float)(dx * s);
            out.y = (float)(dy * s);
            const float taskA = (float)t->opacity / 255.0f;
            const float vertA = (float)v.opacity / 255.0f;
            out.a = ((float)v.color.alpha() / 255.0f) * vertA * taskA;
            out.r = (float)v.color.red() / 255.0f;
            out.g = (float)v.color.green() / 255.0f;
            out.b = (float)v.color.blue() / 255.0f;
        };

        for (int i = 0; i + 3 <= t->vertexCount; i += 3) {
            JZRasterVertex v[3];
            for (int k = 0; k < 3; ++k)
                load(i + k, v[k]);
            jzRasterTriangle(pixels, w, h, clipL, clipT, clipR, clipB, v[0], v[1], v[2]);
        }

        D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        const bool needNewBitmap = !d.vertexBitmap || d.vertexBitmapRt != rt ||
                                   d.vertexW != (unsigned)w || d.vertexH != (unsigned)h;
        if (needNewBitmap) {
            d.vertexBitmap.Reset();
            if (FAILED(rt->CreateBitmap(D2D1::SizeU((UINT32)w, (UINT32)h), pixels.data(),
                                        (UINT32)w * 4, &props, &d.vertexBitmap)) ||
                !d.vertexBitmap)
                return;
            d.vertexBitmapRt = rt;
            d.vertexW = (unsigned)w;
            d.vertexH = (unsigned)h;
        } else {
            const D2D1_RECT_U full = D2D1::RectU(0, 0, (UINT32)w, (UINT32)h);
            if (FAILED(d.vertexBitmap->CopyFromMemory(&full, pixels.data(), (UINT32)w * 4))) {
                d.vertexBitmap.Reset();
                d.vertexBitmapRt = nullptr;
                return;
            }
        }

        D2D1_MATRIX_3X2_F saved = D2D1::Matrix3x2F::Identity();
        rt->GetTransform(&saved);
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
        const float invS = (s > 0.0f) ? 1.0f / s : 1.0f;
        rt->DrawBitmap(d.vertexBitmap.Get(),
                       D2D1::RectF(0.0f, 0.0f, (float)w * invS, (float)h * invS),
                       1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        rt->SetTransform(saved);
    };

    apply(cur);

    d.sinkRt = rt;
    for (auto& task : layer->tasks())
    {
        switch (task->type) {
        case JZDrawTask::Push: {
            auto* t = static_cast<JZDrawPushTask*>(task.get());
            stack.push_back(cur);
            cur.pen = t->pen;
            cur.brush = t->brush;
            cur.font = t->font;
            cur.clip = t->clip;
            cur.transform = t->matrix;
            cur.ox = t->ox;
            cur.oy = t->oy;
            cur.smoothPixmap = t->smoothPixmap;
            apply(cur);
            break;
        }
        case JZDrawTask::Pop: {
            // 只回退真实存在的 Push; 多余的 Pop 必须忽略 —— 否则会重置当前状态
            // 并多调一次 PopAxisAlignedClip, 让 D2D 的裁剪栈失配, 整帧绘制被丢弃。
            if (!stack.empty()) {
                cur = stack.back();
                stack.pop_back();
                apply(cur);
            }
            break;
        }
        case JZDrawTask::Change: {
            auto* t = static_cast<JZDrawChangeTask*>(task.get());
            if (t->pen.isSome())    cur.pen = t->pen.value();
            if (t->brush.isSome())  cur.brush = t->brush.value();
            if (t->font.isSome())   cur.font = t->font.value();
            if (t->clip.isSome())   cur.clip = t->clip.value();
            if (t->matrix.isSome()) cur.transform = t->matrix.value();
            if (t->smoothPixmap.isSome()) cur.smoothPixmap = t->smoothPixmap.value();
            apply(cur);
            break;
        }
        case JZDrawTask::Line: {
            auto* t = static_cast<JZLineTask*>(task.get());
            ID2D1Brush* br = solid(cur.pen.color(), t->opacity);
            if (!br)
                break;
            const float w = (float)(cur.pen.width() > 0 ? cur.pen.width() : 1);
            rt->DrawLine(D2D1::Point2F((float)t->x1, (float)t->y1),
                         D2D1::Point2F((float)t->x2, (float)t->y2), br, w,
                         d.strokeStyleFor(cur.pen));
            break;
        }
        case JZDrawTask::Rect: {
            auto* t = static_cast<JZFillRectTask*>(task.get());
            // 显式给了画刷 (渐变/纹理) 就用它, 否则用 fillRect 传入的纯色
            ID2D1Brush* br = t->brush.isSome() ? makeBrush(t->brush.value(), t->opacity)
                                               : solid(t->color, t->opacity);
            if (!br)
                break;
            const D2D1_RECT_F rc = toD2DRect(t->area);
            if (t->radius > 0) {
                const float r = (float)std::min(t->radius,
                    (int)std::min(t->area.width(), t->area.height()) / 2);
                rt->FillRoundedRectangle(D2D1::RoundedRect(rc, r, r), br);
            } else {
                rt->FillRectangle(rc, br);
            }
            break;
        }
        case JZDrawTask::Border: {
            auto* t = static_cast<JZBorderTask*>(task.get());
            float pw = (float)(cur.pen.width() > 0 ? cur.pen.width() : 1);
            if (pw <= 0.0f)
                break;
            ID2D1Brush* br = solid(cur.pen.color(), t->opacity);
            if (!br)
                break;

            // 与 GDI+ 一致: 向内缩半笔宽 (GDI+ 的笔是沿路径居中, 内缩后外缘恰好贴合矩形)
            float half = pw * 0.5f;
            half = std::min(half, std::min((float)t->area.width(), (float)t->area.height()) * 0.5f);
            const D2D1_RECT_F rc = D2D1::RectF(
                (float)t->area.x() + half, (float)t->area.y() + half,
                (float)(t->area.x() + t->area.width()) - half,
                (float)(t->area.y() + t->area.height()) - half);
            ID2D1StrokeStyle* ss = d.strokeStyleFor(cur.pen);
            if (t->radius > 0) {
                const float r = std::max(0.0f, (float)t->radius - half);
                rt->DrawRoundedRectangle(D2D1::RoundedRect(rc, r, r), br, pw, ss);
            } else {
                rt->DrawRectangle(rc, br, pw, ss);
            }
            break;
        }
        case JZDrawTask::Arc: {
            auto* t = static_cast<JZArcTask*>(task.get());
            const float radius = (float)(t->arcRadius > 0 ? t->arcRadius : 1);
            float sweep = (float)(t->arcEndAngle - t->arcStartAngle) / 10.0f;
            if (sweep < 0.0f)
                sweep += 360.0f;
            if (sweep <= 0.0f)
                break;
            ID2D1Brush* br = solid(cur.pen.color(), t->opacity);
            if (!br)
                break;
            const float w = (float)(cur.pen.width() > 0 ? cur.pen.width() : 1);
            ID2D1StrokeStyle* ss = d.strokeStyleFor(cur.pen);

            if (sweep >= 359.5f) {
                rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F((float)t->arcCx, (float)t->arcCy),
                                              radius, radius), br, w, ss);
                break;
            }

            const double pi = 3.14159265358979323846;
            const double a0 = (double)t->arcStartAngle / 10.0 * pi / 180.0;
            const double a1 = a0 + (double)sweep * pi / 180.0;
            const D2D1_POINT_2F p0 = D2D1::Point2F(
                (float)(t->arcCx + radius * std::cos(a0)),
                (float)(t->arcCy + radius * std::sin(a0)));
            const D2D1_POINT_2F p1 = D2D1::Point2F(
                (float)(t->arcCx + radius * std::cos(a1)),
                (float)(t->arcCy + radius * std::sin(a1)));

            ComPtr<ID2D1PathGeometry> geo;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(factory->CreatePathGeometry(&geo)) || FAILED(geo->Open(&sink)))
                break;
            sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(
                p1, D2D1::SizeF(radius, radius), 0.0f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE,
                sweep > 180.0f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            if (SUCCEEDED(sink->Close()))
                rt->DrawGeometry(geo.Get(), br, w, ss);
            break;
        }
        case JZDrawTask::FillEllipse: {
            auto* t = static_cast<JZFillEllipseTask*>(task.get());
            if (t->area.width() <= 0 || t->area.height() <= 0)
                break;
            ID2D1Brush* br = solid(t->color, t->opacity);
            if (!br)
                break;
            // 原生 FillEllipse: 不建 ID2D1PathGeometry, 也没有 tessellation 的 CPU 开销
            rt->FillEllipse(D2D1::Ellipse(
                D2D1::Point2F((float)t->area.x() + (float)t->area.width() * 0.5f,
                              (float)t->area.y() + (float)t->area.height() * 0.5f),
                (float)t->area.width() * 0.5f,
                (float)t->area.height() * 0.5f), br);
            break;
        }
        case JZDrawTask::VertexBatch: {
            auto* t = static_cast<JZVertexBatchTask*>(task.get());
            drawVertexBatch(t, cur);
            break;
        }
        case JZDrawTask::Shader: {
            auto* t = static_cast<JZShaderTask*>(task.get());
            if (!t->input.isEmpty()) {
                auto it = d.drawFuncs.find(t->shader);
                if (it != d.drawFuncs.end() && it->second)
                    it->second(this, t->input.constData(), t->input.size());
            }
            break;
        }
        case JZDrawTask::Text: {
            auto* t = static_cast<JZTextTask*>(task.get());
            if (t->text.empty())
                break;
            IDWriteTextFormat* fmt = d.textFormat(cur.font);
            ID2D1Brush* br = solid(cur.pen.color(), t->opacity);
            if (!fmt || !br)
                break;
            const std::wstring w = toWide(t->text);
            if (w.empty())
                break;

            // 老接口 (flags == 0): area 只当左上角锚点, 单行不换行 —— 给足空间直接 DrawText
            if (t->flags == 0) {
                const D2D1_RECT_F rc = D2D1::RectF((float)t->area.x(), (float)t->area.y(),
                                                   (float)t->area.x() + 8192.0f,
                                                   (float)t->area.y() + 8192.0f);
                rt->DrawText(w.c_str(), (UINT32)w.size(), fmt, rc, br,
                             D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_NATURAL);
                break;
            }

            // 排版接口: 布局框 = area, 对齐/折行/省略交给 DirectWrite
            const float bw = (float)std::max(1, t->area.width());
            const float bh = (float)std::max(1, t->area.height());
            ComPtr<IDWriteTextLayout> layout;
            if (FAILED(d.dwrite->CreateTextLayout(w.c_str(), (UINT32)w.size(), fmt, bw, bh, &layout)) ||
                !layout)
                break;
            const int f = t->flags;
            layout->SetTextAlignment((f & JZTextFlag::AlignHCenter) ? DWRITE_TEXT_ALIGNMENT_CENTER
                                   : (f & JZTextFlag::AlignRight)   ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                                                    : DWRITE_TEXT_ALIGNMENT_LEADING);
            layout->SetParagraphAlignment(
                (f & JZTextFlag::AlignVCenter) ? DWRITE_PARAGRAPH_ALIGNMENT_CENTER
              : (f & JZTextFlag::AlignBottom)  ? DWRITE_PARAGRAPH_ALIGNMENT_FAR
                                               : DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            layout->SetWordWrapping((f & JZTextFlag::WordWrap) ? DWRITE_WORD_WRAPPING_WRAP
                                                               : DWRITE_WORD_WRAPPING_NO_WRAP);
            if (f & (JZTextFlag::ElideEnd | JZTextFlag::ElideStart | JZTextFlag::ElideMiddle)) {
                // 走到这里说明是"折行 + 省略" (单行省略 painter 侧已经算完):
                // DirectWrite 只能行尾省略, 所以开头/中间省略在折行时退化为行尾省略。
                DWRITE_TRIMMING trim = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                layout->SetTrimming(&trim, d.ellipsisFor(fmt));
            }
            rt->DrawTextLayout(D2D1::Point2F((float)t->area.x(), (float)t->area.y()),
                               layout.Get(), br);
            break;
        }
        case JZDrawTask::Image: {
            auto* t = static_cast<JZImageTask*>(task.get());
            if (!t->image)
                break;
            ID2D1Bitmap* bmp = d.bitmapFor(d.imagePixmap(t->image), rt);
            if (bmp)
                rt->DrawBitmap(bmp, toD2DRect(t->area), (float)t->opacity / 255.0f,
                               t->smooth ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR
                                         : D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            break;
        }
        case JZDrawTask::Pixmap: {
            auto* t = static_cast<JZPixmapTask*>(task.get());
            ID2D1Bitmap* bmp = d.bitmapFor(t->pixmap, rt);
            if (bmp) {
                D2D1_RECT_F src = toD2DRect(t->source);
                rt->DrawBitmap(bmp, toD2DRect(t->area), (float)t->opacity / 255.0f,
                               t->smooth ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR
                                         : D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                               t->source.isEmpty() ? nullptr : &src);
            }
            break;
        }
        case JZDrawTask::Path: {
            auto* t = static_cast<JZPathTask*>(task.get());
            if (t->path.isEmpty())
                break;

            // 先平移 (ox,oy)? 不 —— 路径与其它图元一样是**本地坐标**, 由世界变换统一施加
            ComPtr<ID2D1PathGeometry> geo;
            if (FAILED(buildGeometry(factory, t->path, t->evenOdd, geo.GetAddressOf())))
                break;

            if (t->fill) {
                // 显式填充色优先; 否则用当前画刷 (于是渐变/纹理也能填路径)
                ID2D1Brush* br = t->fillColor.isSome()
                               ? solid(t->fillColor.value(), t->opacity)
                               : makeBrush(cur.brush, t->opacity);
                if (br)
                    rt->FillGeometry(geo.Get(), br);
            }
            if (t->stroke) {
                ID2D1Brush* br = solid(cur.pen.color(), t->opacity);
                if (br) {
                    const float w = (float)(cur.pen.width() > 0 ? cur.pen.width() : 1);
                    rt->DrawGeometry(geo.Get(), br, w, d.strokeStyleFor(cur.pen));
                }
            }
            break;
        }
        case JZDrawTask::None:
        default:
            break;
        }
    }

    // 本帧的刷子统一释放 (画完才能放: D2D 的图元在 EndDraw 时才真正栅格化)
    for (ID2D1Brush* b : brushPool)
        b->Release();
    d.sinkRt = nullptr;
}

// ============================================================================
// 离屏合成入口 (JZPainter(JZImage&) 的析构路径)
//
// ⚠ 固定开销: 一次 `JZD2DBackend` 的 init 要建 D2D factory + DirectWrite factory +
//   WIC 工厂 + WIC 位图 + WIC 渲染目标 + 取一次字体引擎引用; 析构还要反向释放一轮,
//   实测约 **15 ms** (Debug, 800x600; 见 docs/todo.md T7 ①)。而一条 JZPainter(JZImage)
//   的实际绘制只有几十 µs ~ 几 ms ⇒ 每次调 JZPainter(image) 都新建后端, 代价全被这笔
//   固定开销吃掉 (sprite_bench 的 `empty painter` 探针就是量它)。
// 所以这里按线程缓存一份离屏后端: 尺寸不变就一直复用, 只有尺寸变了才重建。
//   * WIC 位图不可 resize, 换尺寸只能 destroy + init (与 resizeSwapChain 同款);
//   * 位图/纹理/字体缓存因此跨帧保留, 大图连画多次时纹理不必每帧重传;
//   * 每次 render 仍会把 image 现有内容重写进位图、渲染完再反写回 image, 所以
//     "源内容/scale/DPI" 都是逐次设置的, 不会串到下一次 (等价于一次性后端)。
// 重入: 若在同线程的合成过程中又构造了 JZPainter(JZImage&) (例如外部绘制回调里),
// 共享后端会互相踩状态 ⇒ 这路退化成一次性后端, 正确性优先。
// ============================================================================
namespace {

struct JZOffscreenReuse {
    JZD2DBackend backend;
    unsigned w = 0;
    unsigned h = 0;
    bool valid = false;
    bool busy = false;
};

// ⚠ 这里**故意用指针 + 不析构** (不是 thread_local 对象)。
// 原因: 带非平凡析构的 thread_local 会在 main 返回之后的 CRT 收尾阶段跑析构, 那个顺序里
// 释放 D2D/WIC/COM 对象 (还会 CoUninitialize) 会把进程的 stdio 收尾弄坏 —— 实测
// "test_widget_image.exe > out.txt" 从输出 3.5KB 变成 0 字节 (进程 rc=0, 只是最后一轮
// stdout flush 没发生)。指针版没有析构, 代价是每线程最后一台离屏后端留到进程结束,
// 由系统回收 (D2D 的工厂/目标本来就该活到进程尾声, 不该在 CRT 已半拆的时候拆)。
JZOffscreenReuse* offscreenReuse()
{
    thread_local JZOffscreenReuse* cache = new JZOffscreenReuse();
    return cache;
}

} // namespace

bool jzRenderLayerToImage(JZImage& image, JZLayer* layer, float scale)
{
    if (image.isNull() || !layer)
        return false;
    const unsigned w = (unsigned)image.width();
    const unsigned h = (unsigned)image.height();
    if (w == 0 || h == 0)
        return false;

    JZOffscreenReuse& cache = *offscreenReuse();
    if (cache.busy) {                    // 嵌套合成: 用一次性后端, 不碰共享状态
        JZD2DBackend tmp;
        return tmp.renderToImage(image, layer, scale);
    }

    // 尺寸变了 (或首次): 重建。init 失败 (D2D 不可用) 时缓存保持空, 下次再试。
    if (!cache.valid || cache.w != w || cache.h != h) {
        cache.backend.destroy();
        cache.valid = false;
        cache.w = cache.h = 0;
        if (!cache.backend.init(nullptr, nullptr, w, h))
            return false;
        cache.w = w;
        cache.h = h;
        cache.valid = true;
    }

    cache.busy = true;
    const bool ok = cache.backend.renderToImage(image, layer, scale);
    cache.busy = false;
    return ok;
}
