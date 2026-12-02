#include "JZCsv.h"

#include "JZCore/JZFile.h"

#include <sstream>

namespace {

std::string csvTrim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}

} // namespace

std::vector<std::vector<std::string>> jzParseCsv(const std::string& text)
{
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> row;
    std::string field;
    bool quoted = false;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const std::string t = csvTrim(line);
        if (t.empty() || t[0] == '#')
            continue;                         // 空行 / 注释行

        row.clear();
        field.clear();
        quoted = false;
        for (size_t i = 0; i < line.size(); ++i) {
            const char c = line[i];
            if (quoted) {
                if (c == '"') {
                    if (i + 1 < line.size() && line[i + 1] == '"') {
                        field += '"'; ++i;    // "" -> 一个引号
                    } else {
                        quoted = false;
                    }
                } else {
                    field += c;
                }
            } else if (c == '"') {
                quoted = true;
            } else if (c == ',') {
                row.push_back(csvTrim(field));
                field.clear();
            } else {
                field += c;
            }
        }
        row.push_back(csvTrim(field));

        bool allEmpty = true;
        for (const auto& f : row)
            if (!f.empty()) { allEmpty = false; break; }
        if (!allEmpty)
            rows.push_back(row);
    }
    return rows;
}

JZResult<std::vector<std::vector<std::string>>> jzReadCsv(const std::string& path)
{
    JZFile file;
    if (!file.open(path, "rb"))
        return JZResult<std::vector<std::vector<std::string>>>::Error("read csv failed: " + path);
    const JZByteArray data = file.readAll();
    std::string bytes(data.constData(), (size_t)data.size());
    return JZResult<std::vector<std::vector<std::string>>>::Ok(jzParseCsv(bytes));
}
