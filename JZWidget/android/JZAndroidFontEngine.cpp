#include "JZAndroidFontEngine.h"

#if defined(__ANDROID__)

#include "JZAndroidJni.h"
#include "JZDebug.h"
#include "JZFont.h"
#include "JZFontMetrics.h"

#include <map>
#include <mutex>
#include <string>

namespace jzandroidfont {

namespace {

struct LineBox
{
    int ascent = 0;
    int descent = 0;
    int height = 0;
};

// JVM 还没起来(JNI_OnLoad 之前 / attach 失败)时的兜底: 与 JZFontMetrics 的
// estimateWidth 同规则, 至少让布局有个量级正确的值, 只打一次警告。
int estimateWidth(const std::string& text, int pixelSize)
{
    static bool warned = false;
    if (!warned) {
        warned = true;
        jzWarning() << "AndroidFontEngine: JNI 不可用, 字体测量暂时退回估算";
    }
    int w = 0;
    for (unsigned char c : text)
        w += (c >= 0x80) ? pixelSize : (pixelSize * 11) / 20;
    return w;
}

// 与 Android 绘制端同口径: Java 的 drawText 只从 "<size>px ..." 里取 size, 不使用
// family/bold/italic, 所以测量也只按字号算 —— 保证 "测量宽度 == 显示宽度"。
class AndroidFontEngine : public JZFontEngine
{
public:
    int textWidth(const std::string& text, const JZFont& font) override
    {
        if (text.empty())
            return 0;

        const std::string key = std::to_string(font.size()) + '\x1f' + text;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_widths.find(key);
            if (it != m_widths.end())
                return it->second;
        }

        JNIEnv* e = JZAndroidJni::env();   // 首次会 attach 本线程, 之后常驻
        const int w = e ? JZAndroidJni::jzAndroidCanvasMeasureText(e, font.size(), text.c_str())
                        : estimateWidth(text, font.size());

        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_widths.size() > 16384)   // 聊天这类文本种类多: 满了整表清掉
            m_widths.clear();
        m_widths[key] = w;
        return w;
    }

    int textHeight(const JZFont& font) override { return line(font).height; }
    int ascent(const JZFont& font) override { return line(font).ascent; }
    int descent(const JZFont& font) override { return line(font).descent; }

private:
    LineBox line(const JZFont& font)
    {
        const std::string key = std::to_string(font.size());
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_lines.find(key);
            if (it != m_lines.end())
                return it->second;
        }

        LineBox lb;
        JNIEnv* e = JZAndroidJni::env();
        if (e) {
            int out[3] = { 0, 0, 0 };
            JZAndroidJni::jzAndroidCanvasMeasureLine(e, font.size(), out);
            lb.ascent  = out[0];
            lb.descent = out[1];
            lb.height  = out[2];
        }
        if (lb.height <= 0) {
            // 兜底: 与 estimate 口径一致的 1.2em 行高, 别让布局塌成 0
            lb.height  = font.size() * 6 / 5;
            lb.ascent  = lb.height * 4 / 5;
            lb.descent = lb.height - lb.ascent;
        }

        std::lock_guard<std::mutex> lock(m_mutex);
        m_lines[key] = lb;
        return lb;
    }

    std::mutex m_mutex;
    std::map<std::string, int> m_widths;      // (字号 + 文本) -> 宽度
    std::map<std::string, LineBox> m_lines;   // 字号 -> 行盒
};

std::mutex g_mutex;
AndroidFontEngine* g_engine = nullptr;
int g_refs = 0;

} // namespace

bool acquire()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_engine) {
        g_engine = new AndroidFontEngine();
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

} // namespace jzandroidfont

#else  // !__ANDROID__

// 非 Android 构建的空实现(本文件只在 ANDROID 分支参与编译, 见 JZWidget.cmake)
namespace jzandroidfont {

bool acquire() { return false; }
void release() {}

} // namespace jzandroidfont

#endif // __ANDROID__
