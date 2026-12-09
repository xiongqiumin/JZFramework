#include "JZCanvas2DFontEngine.h"

#if defined(__EMSCRIPTEN__)

#include "JZFont.h"
#include "JZFontMetrics.h"

#include <emscripten/emscripten.h>
#include <emscripten/threading.h>   // emscripten_is_main_browser_thread

#include <map>
#include <mutex>
#include <string>

namespace jzbrowserfont {

namespace {

// ⚠ 必须与 browser/JZCanvas2DBackend.cpp 的 fontCss 完全一致: 测量与绘制用同一串字体,
//   才能保证 "测量宽度 == 显示宽度"(否则换行/居中/光标全都偏)。
std::string fontCssOf(const JZFont& f)
{
    std::string s;
    if (f.bold())   s += "bold ";
    if (f.italic()) s += "italic ";
    s += std::to_string(f.size()) + "px ";
    s += f.family().empty() ? "sans-serif" : f.family();
    return s;
}

struct LineBox
{
    int ascent = 0;
    int descent = 0;
    int height = 0;
};

// 在主线程问 Canvas; out = [width, height]
// ⚠ 被测线程可能已经是主线程(例如主线程自己也量了): 那种情况用 EM_ASM 就地执行,
//   不能再用 MAIN_THREAD_EM_ASM —— 会自我代理成无限递归。
void measureTextOnMain(const char* css, const char* text, int* out)
{
    if (emscripten_is_main_browser_thread()) {
        EM_ASM({
            var r = JZCanvas2D.measureText(UTF8ToString($0), UTF8ToString($1));
            HEAP32[$2 >> 2] = r[0];
            HEAP32[($2 + 4) >> 2] = r[1];
        }, css, text, out);
    } else {
        MAIN_THREAD_EM_ASM({
            var r = JZCanvas2D.measureText(UTF8ToString($0), UTF8ToString($1));
            HEAP32[$2 >> 2] = r[0];
            HEAP32[($2 + 4) >> 2] = r[1];
        }, css, text, out);
    }
}

// 在主线程问行盒; out = [ascent, descent, height]
void measureLineOnMain(const char* css, int* out)
{
    if (emscripten_is_main_browser_thread()) {
        EM_ASM({
            var r = JZCanvas2D.measureLine(UTF8ToString($0));
            HEAP32[$1 >> 2] = r[0];
            HEAP32[($1 + 4) >> 2] = r[1];
            HEAP32[($1 + 8) >> 2] = r[2];
        }, css, out);
    } else {
        MAIN_THREAD_EM_ASM({
            var r = JZCanvas2D.measureLine(UTF8ToString($0));
            HEAP32[$1 >> 2] = r[0];
            HEAP32[($1 + 4) >> 2] = r[1];
            HEAP32[($1 + 8) >> 2] = r[2];
        }, css, out);
    }
}

// 与 JZD2DBackend 的 D2DFontEngine 同口径: textHeight = 行高, ascent/descent 按字形 cell。
// internalLeading 用基类默认值 0(浏览器拿不到"字形之上的空白", 差 1~2px 可接受)。
class Canvas2DFontEngine : public JZFontEngine
{
public:
    int textWidth(const std::string& text, const JZFont& font) override
    {
        if (text.empty())
            return 0;

        const std::string css = fontCssOf(font);
        const std::string key = css + '\x1f' + text;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_widths.find(key);
            if (it != m_widths.end())
                return it->second;
        }

        // 未命中: 同步问主线程(worker 此刻阻塞, 指针有效)
        int out[2] = { 0, 0 };
        measureTextOnMain(css.c_str(), text.c_str(), out);

        std::lock_guard<std::mutex> lock(m_mutex);
        // 文本种类多的应用(聊天)别让表无限涨: 满了整表清掉(重建成本远低于泄漏)
        if (m_widths.size() > 16384)
            m_widths.clear();
        m_widths[key] = out[0];
        return out[0];
    }

    int textHeight(const JZFont& font) override { return line(font).height; }
    int ascent(const JZFont& font) override { return line(font).ascent; }
    int descent(const JZFont& font) override { return line(font).descent; }

private:
    LineBox line(const JZFont& font)
    {
        const std::string css = fontCssOf(font);
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_lines.find(css);
            if (it != m_lines.end())
                return it->second;
        }

        int out[3] = { 0, 0, 0 };
        measureLineOnMain(css.c_str(), out);

        LineBox lb;
        lb.ascent  = out[0];
        lb.descent = out[1];
        lb.height  = out[2] > 0 ? out[2] : (lb.ascent + lb.descent);
        if (lb.height <= 0) {
            // 极端兜底: 浏览器一个字都没量出来时按 1.2em 给行高, 至少排版不塌
            lb.height  = font.size() * 6 / 5;
            lb.ascent  = lb.height * 4 / 5;
            lb.descent = lb.height - lb.ascent;
        }

        std::lock_guard<std::mutex> lock(m_mutex);
        m_lines[css] = lb;
        return lb;
    }

    std::mutex m_mutex;
    std::map<std::string, int> m_widths;      // (fontCss + 文本) -> 宽度
    std::map<std::string, LineBox> m_lines;   // fontCss -> 行盒
};

std::mutex g_mutex;
Canvas2DFontEngine* g_engine = nullptr;
int g_refs = 0;

} // namespace

bool acquire()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_engine) {
        g_engine = new Canvas2DFontEngine();
        JZFontMetrics::setEngine(g_engine);
    }
    ++g_refs;
    return true;
}

void release()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_refs > 0)
        --g_refs;
    if (g_refs == 0 && g_engine) {
        JZFontMetrics::setEngine(nullptr);
        delete g_engine;
        g_engine = nullptr;
    }
}

} // namespace jzbrowserfont

#else  // !__EMSCRIPTEN__

// 非 wasm 构建里的空实现(本文件只在 EMSCRIPTEN 分支参与编译, 见 JZWidget.cmake)
namespace jzbrowserfont {

bool acquire() { return false; }
void release() {}

} // namespace jzbrowserfont

#endif // __EMSCRIPTEN__
