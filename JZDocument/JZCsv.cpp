#include "JZCsv.h"

#include "JZCore/JZFile.h"

#include <utility>

namespace {

using JZCsvTable = std::vector<std::vector<std::string>>;

bool csvIsEol(char c)
{
    return c == '\r' || c == '\n';
}

std::string csvError(const std::string& what, size_t line, size_t column)
{
    return "csv parse error: " + what + " at line " + std::to_string(line) + ", column "
           + std::to_string(column);
}

// 消费一个记录结束符(CRLF / CR / LF), 并推进行号。
void csvEatEol(const std::string& text, size_t& i, size_t& line, size_t& lineStart)
{
    if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n')
        i += 2;
    else
        ++i;
    ++line;
    lineStart = i;
}

} // namespace

// 严格的 RFC 4180 解析: 整篇一次性扫, 状态机不按行切(RFC 允许字段跨行)。
JZResult<std::vector<std::vector<std::string>>> jzParseCsv(const std::string& text)
{
    JZCsvTable rows;
    std::vector<std::string> row;
    std::string field;

    const size_t n = text.size();
    size_t i = 0;

    // UTF-8 BOM: 不属于 CSV 内容, 留着会粘在第一个字段上
    if (n >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB
        && (unsigned char)text[2] == 0xBF)
        i = 3;

    size_t line = 1;         // 物理行号(跨行字段也照数)
    size_t lineStart = i;    // 当前物理行首下标, 用来算列号

    while (i < n)
    {
        // 空物理行: RFC 未规定空行, 保留它会变成"只有一个空字段的记录", 必然
        // 撞上列数不一致的检查, 所以跳过。
        if (csvIsEol(text[i]))
        {
            csvEatEol(text, i, line, lineStart);
            continue;
        }

        row.clear();
        const size_t recordLine = line;
        const size_t recordColumn = i - lineStart + 1;

        for (;;)
        {
            field.clear();

            if (i < n && text[i] == '"')
            {
                // ---- 引号字段: 引号必须紧贴字段首字符 ----
                const size_t openLine = line;
                const size_t openColumn = i - lineStart + 1;
                ++i;
                bool closed = false;
                while (i < n)
                {
                    const char c = text[i];
                    if (c == '"')
                    {
                        if (i + 1 < n && text[i + 1] == '"')
                        {
                            field += '"';       // "" -> 一个引号
                            i += 2;
                            continue;
                        }
                        ++i;
                        closed = true;
                        break;
                    }
                    if (csvIsEol(c))
                    {
                        // RFC 4180 §2.6: 引号内允许换行(字段跨行), 内容原样保留
                        field += c;
                        ++i;
                        if (c == '\r' && i < n && text[i] == '\n')
                        {
                            field += '\n';
                            ++i;
                        }
                        ++line;
                        lineStart = i;
                        continue;
                    }
                    field += c;
                    ++i;
                }
                if (!closed)
                    return JZResult<JZCsvTable>::Error(
                        csvError("unterminated quoted field", openLine, openColumn));

                // RFC 4180 §2.5: 闭合引号后只能是分隔符 / 记录结束 / 文本结束
                if (i < n && text[i] != ',' && !csvIsEol(text[i]))
                    return JZResult<JZCsvTable>::Error(
                        csvError("unexpected character after closing quote", line, i - lineStart + 1));
            }
            else
            {
                // ---- 未引号字段: 读到分隔符/换行/结束, 中途出现 '"' 非法 ----
                while (i < n && text[i] != ',' && !csvIsEol(text[i]))
                {
                    if (text[i] == '"')
                        return JZResult<JZCsvTable>::Error(
                            csvError("quote inside unquoted field", line, i - lineStart + 1));
                    field += text[i];
                    ++i;
                }
            }

            row.push_back(field);

            if (i >= n)
                break;      // 文本结束 = 记录结束(最后一条记录可以没有结尾换行)
            if (text[i] == ',')
            {
                ++i;        // 分隔符, 继续读下一个字段(i==n 时下一轮会补一个空字段)
                continue;
            }

            csvEatEol(text, i, line, lineStart);
            break;
        }

        // RFC 4180 §2.4: 每条记录的字段数必须一致
        if (!rows.empty() && row.size() != rows.front().size())
            return JZResult<JZCsvTable>::Error(
                csvError("wrong number of fields: expected " + std::to_string(rows.front().size())
                             + ", got " + std::to_string(row.size()),
                         recordLine, recordColumn));

        rows.push_back(std::move(row));
    }

    return JZResult<JZCsvTable>::Ok(std::move(rows));
}

JZResult<std::vector<std::vector<std::string>>> jzReadCsv(const std::string& path)
{
    JZFile file;
    if (!file.open(path, "rb"))
        return JZResult<std::vector<std::vector<std::string>>>::Error("read csv failed: " + path);
    const JZByteArray data = file.readAll();
    std::string bytes(data.constData(), (size_t)data.size());
    return jzParseCsv(bytes);
}
