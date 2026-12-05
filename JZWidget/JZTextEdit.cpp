#include "JZTextEdit.h"
#include "JZTextImageMap.h"
#include "JZUtf8Iterator.h"

JZ_OBJECT_IMPL(JZTextEdit, JZAbstractTextEdit)

JZTextEdit::JZTextEdit(JZWidget* parent)
    : JZAbstractTextEdit(parent, false)
{
}

JZSize JZTextEdit::sizeHint() const
{
    return JZSize(200, 70);
}

void JZTextEdit::setLineWrap(bool wrap)
{
    setLineWrapMode(wrap);
}

bool JZTextEdit::lineWrap() const
{
    return isLineWrapMode();
}

// ---- 图文混排: 全部转发基类实现 ----

void JZTextEdit::appendImage(const JZImage& image, const std::string& key,
                             int width, int height)
{
    JZAbstractTextEdit::appendImage(image, key, width, height);
}

void JZTextEdit::insertImage(const JZImage& image, const std::string& key,
                             int width, int height)
{
    JZAbstractTextEdit::insertImage(image, key, width, height);
}

// 纯文本: 图片码点 -> "[图片]" (供下发 AI / 写日志)。
// 逐码点遍历 (UTF-8): 私有域码点替换成占位, 其余按原字节拷回。
std::string JZTextEdit::toPlainText() const
{
    const std::string src = text();

    std::string out;
    out.reserve(src.size());

    std::size_t pos = 0;
    while (pos < src.size()) {
        char32_t cp = 0;
        int len = 1;
        if (!JZUtf8Iterator::decode(src.data(), src.size(), pos, cp, len)) {
            cp = 0xFFFD;
            len = 1;
        }

        if (JZTextImageMap::isImageCode(cp))
            out += "[图片]";
        else
            out.append(src, pos, static_cast<std::size_t>(len));

        pos += static_cast<std::size_t>(len);
    }
    return out;
}

std::string JZTextEdit::toMarkedText() const
{
    return text();
}
