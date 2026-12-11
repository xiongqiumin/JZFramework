#include "JZDocSnapshot.h"

#include "JZDocumentInternal.h"
#include "JZHtmlText.h"

#include "JZCore/JZFile.h"
#include "JZCore/JZFileInfo.h"
#include "JZCore/JZStd.h"

#include <vector>

// ============================================================================
// 纯文本 / Markdown 读取
//
// 目的: 让 .txt / .md 和 docx / xlsx / pdf 走**同一套** JZDocSnapshot —— 上层
//       (read_document 的 outline / section)不用为纯文本再写一条分支。
//
// 结构约定:
//   txt : 空行分段, 每个自然段一个 Text 块(level=0);整篇一个 section("document")。
//   md  : `#`..`######` -> 标题块(level=n, style="h<n>");
//         围栏代码块 -> 一个 Text 块(style="code", 保留内部换行);
//         markdown 表格 -> Table 块(rows 结构化, text=markdown);
//         其余连续行 -> 一个 Text 块(保持软换行)。
//
// 编码: 先按 UTF-8 读; 不是合法 UTF-8 就按系统本地代码页转(str_ensure_utf8),
//       中文 Windows 下的 GBK 文本能正确显示。BOM / CRLF 统一剥掉。
// ============================================================================

namespace
{

bool readWholeText(const std::string &path, std::string &out, std::string &error)
{
    JZFile file;
    if (!file.open(path, "rb"))
    {
        error = "无法打开文件: " + path;
        return false;
    }
    JZByteArray raw = file.readAll();
    file.close();

    out.assign(raw.constData(), (size_t)raw.size());
    if (out.size() >= 3 && (unsigned char)out[0] == 0xEF && (unsigned char)out[1] == 0xBB &&
        (unsigned char)out[2] == 0xBF)
        out.erase(0, 3);   // UTF-8 BOM
    out = str_ensure_utf8(out);

    // 统一换行: CRLF / CR -> LF(与 read_file 展示同一口径)
    std::string norm;
    norm.reserve(out.size());
    for (size_t i = 0; i < out.size(); ++i)
    {
        const char c = out[i];
        if (c == '\r')
        {
            if (i + 1 < out.size() && out[i + 1] == '\n')
                continue;
            norm += '\n';
        }
        else
            norm += c;
    }
    out.swap(norm);
    return true;
}

std::vector<std::string> splitLines(const std::string &text)
{
    std::vector<std::string> lines;
    std::string cur;
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == '\n')
        {
            lines.push_back(cur);
            cur.clear();
        }
        else
            cur += text[i];
    }
    if (!cur.empty())
        lines.push_back(cur);
    return lines;
}

void addText(JZDocSection &sec, const std::string &text, int level, const std::string &style)
{
    JZDocBlock block;
    block.type = JZDocBlockType::Text;
    block.text = text;
    block.level = level;
    block.style = style;
    sec.blocks.push_back(block);
}

bool isBlank(const std::string &line)
{
    for (size_t i = 0; i < line.size(); ++i)
    {
        const char c = line[i];
        if (c != ' ' && c != '\t')
            return false;
    }
    return true;
}

std::string trimmedLeft(const std::string &s)
{
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
        ++i;
    return s.substr(i);
}

// `#`..`######` + 空格 => 1..6; 否则 0
int headingLevel(const std::string &line)
{
    int n = 0;
    while (n < line.size() && line[n] == '#')
        ++n;
    if (n <= 0 || n > 6 || n >= (int)line.size() || line[n] != ' ')
        return 0;
    return n;
}

bool fenceStart(const std::string &line, std::string &lang)
{
    const std::string t = trimmedLeft(line);
    size_t n = 0;
    while (n < t.size() && (t[n] == '`' || t[n] == '~'))
        ++n;
    if (n < 3)
        return false;
    const char c = t[0];
    for (size_t i = 1; i < n; ++i)
        if (t[i] != c)
            return false;
    lang = JZDocInternal::trimmed(t.substr(n));
    return true;
}

bool isFenceEnd(const std::string &line)
{
    const std::string t = trimmedLeft(line);
    if (t.size() < 3)
        return false;
    const char c = t[0];
    if (c != '`' && c != '~')
        return false;
    for (size_t i = 0; i < t.size(); ++i)
        if (t[i] != c)
            return false;
    return true;
}

bool splitTableRow(const std::string &line, std::vector<std::string> &cells)
{
    const std::string t = JZDocInternal::trimmed(line);
    if (t.empty() || t[0] != '|')
        return false;
    std::string cur;
    bool escape = false;
    for (size_t i = 0; i < t.size(); ++i)
    {
        const char c = t[i];
        if (escape)
        {
            cur += c;
            escape = false;
            continue;
        }
        if (c == '\\')
        {
            escape = true;
            continue;
        }
        if (c == '|')
        {
            cells.push_back(JZDocInternal::trimmed(cur));
            cur.clear();
            continue;
        }
        cur += c;
    }
    // 末尾的 "|" 之后会多出一个空单元: 去掉(单元格里的转义 \| 已在上面还原)
    if (!cur.empty())
        cells.push_back(JZDocInternal::trimmed(cur));
    if (!cells.empty() && cells.front().empty() && !t.empty() && t[0] == '|')
        cells.erase(cells.begin());
    while (!cells.empty() && cells.back().empty())
        cells.pop_back();
    return cells.size() >= 2;
}

bool isTableSeparator(const std::vector<std::string> &cells)
{
    if (cells.empty())
        return false;
    for (size_t i = 0; i < cells.size(); ++i)
    {
        std::string c = cells[i];
        if (!c.empty() && c[0] == ':')
            c.erase(0, 1);
        if (!c.empty() && c[c.size() - 1] == ':')
            c.erase(c.size() - 1);
        if (c.empty())
            return false;
        for (size_t k = 0; k < c.size(); ++k)
            if (c[k] != '-')
                return false;
    }
    return true;
}

void addTable(JZDocSection &sec, const std::vector<std::vector<std::string>> &rows)
{
    JZDocBlock block;
    block.type = JZDocBlockType::Table;
    block.style = "table";
    block.table.rows = rows;
    block.text = block.table.toMarkdown();
    sec.blocks.push_back(block);
}

// ---------------- markdown ----------------

void parseMarkdown(const std::string &text, JZDocSection &sec, std::string &title, bool &titleTaken)
{
    const std::vector<std::string> lines = splitLines(text);
    std::vector<std::string> para;

    auto flushPara = [&]()
    {
        while (!para.empty() && isBlank(para.back()))
            para.pop_back();
        if (para.empty())
            return;
        std::string joined;
        for (size_t i = 0; i < para.size(); ++i)
        {
            if (i)
                joined += "\n";
            joined += para[i];
        }
        addText(sec, joined, 0, std::string());
        para.clear();
    };

    for (size_t i = 0; i < lines.size(); ++i)
    {
        const std::string &line = lines[i];

        // 围栏代码: 整块原样保留(含内部换行), 不参与段落聚合
        std::string lang;
        if (fenceStart(line, lang))
        {
            flushPara();
            std::string body;
            size_t k = i + 1;
            for (; k < lines.size(); ++k)
            {
                if (isFenceEnd(lines[k]))
                    break;
                if (!body.empty())
                    body += "\n";
                body += lines[k];
            }
            addText(sec, body, 0, lang.empty() ? std::string("code") : ("code:" + lang));
            i = (k < lines.size()) ? k : lines.size();   // 跳过结束围栏
            continue;
        }

        // 表格: "| a | b |" 且下一行是分隔行
        if (JZDocInternal::trimmed(line).size() > 1 && JZDocInternal::trimmed(line)[0] == '|')
        {
            std::vector<std::vector<std::string>> rows;
            std::vector<std::string> header;
            std::vector<std::string> sep;
            if (splitTableRow(line, header) && i + 1 < lines.size() && splitTableRow(lines[i + 1], sep) &&
                isTableSeparator(sep))
            {
                flushPara();
                rows.push_back(header);
                size_t k = i + 2;
                for (; k < lines.size(); ++k)
                {
                    std::vector<std::string> cells;
                    if (!splitTableRow(lines[k], cells))
                        break;
                    // 数据行列数补齐/截断到表头宽度
                    cells.resize(header.size());
                    rows.push_back(cells);
                }
                addTable(sec, rows);
                i = k - 1;
                continue;
            }
        }

        const int level = headingLevel(line);
        if (level > 0)
        {
            flushPara();
            const std::string raw = JZDocInternal::trimmed(line.substr(level));
            // 去掉行尾的 "###"(ATX 闭合写法)
            std::string name = raw;
            while (!name.empty() && name.back() == '#')
                name.pop_back();
            name = JZDocInternal::trimmed(name);
            addText(sec, name, level, "h" + std::to_string(level));
            if (!titleTaken && level == 1 && !name.empty())
            {
                title = name;
                titleTaken = true;
            }
            continue;
        }

        if (isBlank(line))
        {
            flushPara();
            continue;
        }
        para.push_back(line);
    }
    flushPara();
}

// ---------------- 纯文本 ----------------

void parsePlainText(const std::string &text, JZDocSection &sec)
{
    const std::vector<std::string> lines = splitLines(text);
    std::vector<std::string> para;
    for (size_t i = 0; i <= lines.size(); ++i)
    {
        const bool end = (i == lines.size());
        if (!end && !isBlank(lines[i]))
        {
            para.push_back(lines[i]);
            continue;
        }
        if (para.empty())
            continue;
        std::string joined;
        for (size_t k = 0; k < para.size(); ++k)
        {
            if (k)
                joined += "\n";
            joined += para[k];
        }
        addText(sec, joined, 0, std::string());
        para.clear();
    }
}

JZResult<JZDocSnapshot> readTextDocument(const std::string &path, bool markdown)
{
    std::string text;
    std::string error;
    if (!readWholeText(path, text, error))
        return JZResult<JZDocSnapshot>::Error(error);

    JZDocSnapshot doc;
    doc.format = markdown ? "md" : "txt";

    JZDocSection sec;
    sec.name = "document";

    bool titleTaken = false;
    if (markdown)
        parseMarkdown(text, sec, doc.title, titleTaken);
    else
        parsePlainText(text, sec);

    if (!titleTaken)
        doc.title = JZFileInfo(path).baseName();

    doc.sections.push_back(sec);
    return JZResult<JZDocSnapshot>::Ok(doc);
}

}  // namespace

JZResult<JZDocSnapshot> jzReadTextFile(const std::string &path)
{
    return readTextDocument(path, false);
}

JZResult<JZDocSnapshot> jzReadMarkdown(const std::string &path)
{
    return readTextDocument(path, true);
}

JZResult<JZDocSnapshot> jzReadHtmlFile(const std::string &path)
{
    std::string raw;
    std::string error;
    if (!readWholeText(path, raw, error))
        return JZResult<JZDocSnapshot>::Error(error);

    // HTML 是"网页"不是"文档": 用 JZHtmlText 洗正文(丢 script/style/导航/广告),
    // 同时按 h1..h6 切出标题层级 —— 现代页面(文档站、博客、slide)基本都会用它们;
    // 没有标题的页面退化成纯文本分段(大纲按每 N 段分组, 由 jzdoc 层处理)。
    std::vector<JZHtmlText::Block> blocks = JZHtmlText::toBlocks(raw);

    JZDocSnapshot doc;
    doc.format = "html";

    JZDocSection sec;
    sec.name = "document";
    std::string title;
    for (size_t i = 0; i < blocks.size(); ++i)
    {
        JZDocBlock block;
        block.text = blocks[i].text;
        block.level = blocks[i].level;
        if (blocks[i].level > 0)
        {
            block.style = "h" + std::to_string(blocks[i].level);
            if (title.empty() && blocks[i].level == 1)
                title = blocks[i].text;
        }
        sec.blocks.push_back(block);
    }

    if (sec.blocks.empty())
    {
        // 洗不出 DOM(极端脏页面): 退回纯文本, 至少能读
        std::string text = JZHtmlText::toText(raw);
        if (text.empty())
            text = raw;
        parsePlainText(text, sec);
    }

    doc.sections.push_back(sec);
    doc.title = !title.empty() ? title : JZFileInfo(path).baseName();
    return JZResult<JZDocSnapshot>::Ok(doc);
}
