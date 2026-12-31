#include "JZSvg.h"

#include "JZBrush.h"
#include "JZColor.h"
#include "JZMatrix2D.h"
#include "JZPainter.h"
#include "JZPainterPath.h"
#include "JZPen.h"
#include "JZRect.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <vector>

namespace
{

const double kPi = 3.14159265358979323846;
const double kBezierK = 0.5522847498307936;

std::string lower(std::string s)
{
    for (size_t i = 0; i < s.size(); ++i)
        s[i] = (char)std::tolower((unsigned char)s[i]);
    return s;
}

std::string trim(const std::string& s)
{
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) ++b;
    while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
}

bool startsWith(const std::string& s, size_t pos, const char* p)
{
    const size_t n = std::strlen(p);
    return pos + n <= s.size() && std::memcmp(s.data() + pos, p, n) == 0;
}

std::string decodeEntities(const std::string& v)
{
    std::string out;
    out.reserve(v.size());
    for (size_t i = 0; i < v.size();) {
        if (v[i] != '&') { out.push_back(v[i++]); continue; }
        size_t semi = v.find(';', i + 1);
        if (semi == std::string::npos) { out.push_back(v[i++]); continue; }
        const std::string e = v.substr(i + 1, semi - i - 1);
        if (e == "amp") out.push_back('&');
        else if (e == "lt") out.push_back('<');
        else if (e == "gt") out.push_back('>');
        else if (e == "quot") out.push_back('"');
        else if (e == "apos") out.push_back('\'');
        else if (e.size() > 1 && e[0] == '#') {
            const bool hex = e.size() > 2 && (e[1] == 'x' || e[1] == 'X');
            const char* num = e.c_str() + (hex ? 2 : 1);
            char* end = nullptr;
            int32_t cp = std::strtol(num, &end, hex ? 16 : 10);
            if (end != num && cp > 0 && cp <= 0x10FFFF) {
                if (cp < 0x80) out.push_back((char)cp);
                else if (cp < 0x800) {
                    out.push_back((char)(0xC0 | (cp >> 6)));
                    out.push_back((char)(0x80 | (cp & 0x3F)));
                } else {
                    out.push_back((char)(0xE0 | (cp >> 12)));
                    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back((char)(0x80 | (cp & 0x3F)));
                }
            }
        } else {
            out.append(v, i, semi - i + 1);
        }
        i = semi + 1;
    }
    return out;
}

// ==================== 极简 XML 解析器 (只取元素树, 文本节点丢弃) ====================

struct XmlNode
{
    std::string name;
    std::map<std::string, std::string> attrs;
    std::vector<std::shared_ptr<XmlNode>> children;
};

std::string localName(const std::string& n)
{
    const size_t p = n.find(':');
    return p == std::string::npos ? n : n.substr(p + 1);
}

class XmlParser
{
public:
    explicit XmlParser(const std::string& text) : m_s(text) {}

    std::shared_ptr<XmlNode> parse(std::string* error)
    {
        skipMisc();
        std::shared_ptr<XmlNode> root = parseNode();
        if (m_malformed) {
            if (error) *error = "SVG XML 标签未闭合";
            return nullptr;
        }
        if (!root) setError(error, "SVG XML 为空或格式错误");
        return root;
    }

private:
    const std::string& m_s;
    size_t m_i = 0;
    bool m_malformed = false;

    void setError(std::string* error, const std::string& msg) const
    {
        if (error) *error = msg;
    }

    void skipSpace()
    {
        while (m_i < m_s.size() && std::isspace((unsigned char)m_s[m_i])) ++m_i;
    }

    void skipMisc()
    {
        for (;;) {
            skipSpace();
            if (startsWith(m_s, m_i, "<?")) {
                size_t e = m_s.find("?>", m_i + 2);
                m_i = e == std::string::npos ? m_s.size() : e + 2;
            } else if (startsWith(m_s, m_i, "<!--")) {
                size_t e = m_s.find("-->", m_i + 4);
                m_i = e == std::string::npos ? m_s.size() : e + 3;
            } else if (startsWith(m_s, m_i, "<!")) {
                // DOCTYPE 可能带内部子集, 这里只做简单跳过 (SVG 图标基本没有)。
                size_t e = m_s.find('>', m_i + 2);
                m_i = e == std::string::npos ? m_s.size() : e + 1;
            } else {
                break;
            }
        }
    }

    std::string readName()
    {
        const size_t b = m_i;
        while (m_i < m_s.size()) {
            const unsigned char c = (unsigned char)m_s[m_i];
            if (std::isspace(c) || c == '/' || c == '>' || c == '=') break;
            ++m_i;
        }
        return m_s.substr(b, m_i - b);
    }

    std::shared_ptr<XmlNode> parseNode()
    {
        skipMisc();
        if (m_i >= m_s.size() || m_s[m_i] != '<') return nullptr;
        ++m_i;
        if (m_i < m_s.size() && m_s[m_i] == '/') return nullptr;

        auto node = std::make_shared<XmlNode>();
        node->name = localName(readName());
        if (node->name.empty()) return nullptr;

        for (;;) {
            skipSpace();
            if (m_i >= m_s.size()) break;
            if (m_s[m_i] == '>') { ++m_i; break; }
            if (m_s[m_i] == '/' && m_i + 1 < m_s.size() && m_s[m_i + 1] == '>') {
                m_i += 2;
                return node;
            }
            const std::string key = localName(readName());
            if (key.empty()) { ++m_i; continue; }
            skipSpace();
            if (m_i >= m_s.size() || m_s[m_i] != '=') continue;
            ++m_i;
            skipSpace();
            std::string val;
            if (m_i < m_s.size() && (m_s[m_i] == '"' || m_s[m_i] == '\'')) {
                const char q = m_s[m_i++];
                const size_t b = m_i;
                while (m_i < m_s.size() && m_s[m_i] != q) ++m_i;
                val = decodeEntities(m_s.substr(b, m_i - b));
                if (m_i < m_s.size()) ++m_i;
            }
            node->attrs[key] = val;
        }

        for (;;) {
            skipMisc();
            if (m_i >= m_s.size()) {
                m_malformed = true;
                break;
            }
            if (startsWith(m_s, m_i, "</")) {
                m_i += 2;
                readName();
                while (m_i < m_s.size() && m_s[m_i] != '>') ++m_i;
                if (m_i < m_s.size()) ++m_i;
                break;
            }
            if (m_s[m_i] != '<') {
                // 文本内容: 跳到下个标签。
                size_t e = m_s.find('<', m_i);
                m_i = e == std::string::npos ? m_s.size() : e;
                continue;
            }
            auto child = parseNode();
            if (child) node->children.push_back(child);
            else if (m_i < m_s.size() && m_s[m_i] == '<') ++m_i; // 防死循环
        }
        return node;
    }
};

// ==================== 属性 / CSS 自定义属性 / 数值 / 颜色 ====================

using VarMap = std::map<std::string, std::string>;

std::map<std::string, std::string> parseDeclarations(const std::string& text)
{
    std::map<std::string, std::string> out;
    size_t p = 0;
    while (p < text.size()) {
        const size_t semi = text.find(';', p);
        const size_t e = semi == std::string::npos ? text.size() : semi;
        const std::string decl = trim(text.substr(p, e - p));
        const size_t colon = decl.find(':');
        if (colon != std::string::npos)
            out[trim(decl.substr(0, colon))] = trim(decl.substr(colon + 1));
        p = e + 1;
    }
    return out;
}

// CSS var() 替换: var(--name) / var(--name, fallback); 支持嵌套与自定义属性互相引用。
// 变量表里没有的 var() 原样保留, 让外层的颜色/变量钩子继续处理。
std::string substituteVars(const std::string& in, const VarMap* vars, int depth = 0)
{
    if (!vars || vars->empty() || in.find("var(") == std::string::npos || depth > 8)
        return in;
    std::string out;
    size_t pos = 0;
    for (;;) {
        const size_t p = in.find("var(", pos);
        if (p == std::string::npos) {
            out.append(in, pos, in.size() - pos);
            break;
        }
        out.append(in, pos, p - pos);
        size_t j = p + 4;
        int par = 1;
        size_t comma = std::string::npos;
        for (; j < in.size() && par > 0; ++j) {
            if (in[j] == '(') ++par;
            else if (in[j] == ')') {
                --par;
                if (par == 0) break;
            } else if (in[j] == ',' && par == 1 && comma == std::string::npos) {
                comma = j;
            }
        }
        if (par != 0) {
            out.append(in, p, in.size() - p);
            break;
        }
        std::string name = trim(in.substr(p + 4, (comma == std::string::npos ? j : comma) - (p + 4)));
        if (name.compare(0, 2, "--") == 0)
            name = name.substr(2);
        auto it = vars->find(name);
        if (it == vars->end())
            it = vars->find(lower(name));
        if (it != vars->end()) {
            out += substituteVars(it->second, vars, depth + 1);
        } else if (comma != std::string::npos) {
            out += substituteVars(trim(in.substr(comma + 1, j - comma - 1)), vars, depth + 1);
        } else {
            out.append(in, p, j - p + 1);
        }
        pos = j + 1;
    }
    return out;
}

// 元素上的 --x 声明向下继承; 同一样式里后声明的 var() 也能引用前面/后面的自定义属性。
void collectVars(const XmlNode& node, VarMap& vars)
{
    auto it = node.attrs.find("style");
    if (it == node.attrs.end()) return;
    const std::map<std::string, std::string> decls = parseDeclarations(it->second);
    VarMap raw = vars;
    for (const auto& d : decls)
        if (d.first.compare(0, 2, "--") == 0)
            raw[d.first.substr(2)] = d.second;
    for (const auto& d : decls)
        if (d.first.compare(0, 2, "--") == 0)
            vars[d.first.substr(2)] = substituteVars(d.second, &raw);
}

bool propOf(const XmlNode& node, const std::string& key, std::string& out,
            const VarMap* vars = nullptr)
{
    std::map<std::string, std::string> st;
    auto it = node.attrs.find("style");
    if (it != node.attrs.end())
        st = parseDeclarations(it->second);
    auto sIt = st.find(key);
    if (sIt != st.end()) { out = substituteVars(sIt->second, vars); return true; }
    it = node.attrs.find(key);
    if (it != node.attrs.end()) { out = substituteVars(it->second, vars); return true; }
    return false;
}

std::string prop(const XmlNode& node, const std::string& key,
                 const std::string& def = "", const VarMap* vars = nullptr)
{
    std::string v;
    return propOf(node, key, v, vars) ? v : def;
}

bool parseNumber(const std::string& text, double& out)
{
    const std::string s = trim(text);
    if (s.empty()) return false;
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str()) return false;
    out = v;
    return true;
}

// 解析长度: 返回数值与是否为百分比; 单位 (px/pt/...) 只做粗略换算。
bool parseLength(const std::string& text, double& value, bool& percent)
{
    std::string s = trim(text);
    percent = false;
    if (s.empty()) return false;
    if (s[s.size() - 1] == '%') { percent = true; s.erase(s.size() - 1); }
    if (!parseNumber(s, value)) return false;
    const size_t e = s.find_last_not_of("0123456789+-.eE");
    if (e != std::string::npos && !percent) {
        const std::string unit = lower(trim(s.substr(e + 1)));
        if (unit == "pt") value *= 4.0 / 3.0;
        else if (unit == "in") value *= 96.0;
        else if (unit == "cm") value *= 96.0 / 2.54;
        else if (unit == "mm") value *= 96.0 / 25.4;
    }
    return true;
}

std::vector<double> parseNumberList(const std::string& text)
{
    std::vector<double> out;
    size_t i = 0;
    while (i < text.size()) {
        if (std::isspace((unsigned char)text[i]) || text[i] == ',') { ++i; continue; }
        char* end = nullptr;
        const double v = std::strtod(text.c_str() + i, &end);
        if (end == text.c_str() + i) { ++i; continue; }
        out.push_back(v);
        i = (size_t)(end - text.c_str());
    }
    return out;
}

double clamp01(double v)
{
    return v < 0 ? 0 : (v > 1 ? 1 : v);
}

JZColor withAlpha(const JZColor& c, double op)
{
    const int a = (int)(c.alpha() * clamp01(op) + 0.5);
    return JZColor(c.red(), c.green(), c.blue(), (uint8_t)(a < 0 ? 0 : (a > 255 ? 255 : a)));
}

std::string colorToHex(const JZColor& c)
{
    char buf[16];
    if (c.alpha() == 255)
        std::snprintf(buf, sizeof(buf), "#%02x%02x%02x", c.red(), c.green(), c.blue());
    else
        std::snprintf(buf, sizeof(buf), "#%02x%02x%02x%02x",
                      c.red(), c.green(), c.blue(), c.alpha());
    return buf;
}

bool parseHexDigit(char c, int& v)
{
    if (c >= '0' && c <= '9') { v = c - '0'; return true; }
    if (c >= 'a' && c <= 'f') { v = c - 'a' + 10; return true; }
    if (c >= 'A' && c <= 'F') { v = c - 'A' + 10; return true; }
    return false;
}

bool parseColor(const std::string& text, JZColor& out,
                const JZColor* current = nullptr,
                const std::map<std::string, JZColor>* overrides = nullptr)
{
    const std::string s = trim(text);
    if (s.empty()) return false;
    const std::string l = lower(s);

    if (l == "currentcolor" && current) {
        out = *current;
        return true;
    }
    if (l.size() > 5 && l.compare(0, 4, "var(") == 0 && l[l.size() - 1] == ')') {
        std::string key = trim(s.substr(4, s.size() - 5));
        if (key.size() >= 2 && key[0] == '-' && key[1] == '-') key = key.substr(2);
        if (overrides) {
            auto it = overrides->find(lower(key));
            if (it != overrides->end()) { out = it->second; return true; }
        }
        return false;
    }
    if (s.size() > 1 && s[0] == '$' && overrides) {
        auto it = overrides->find(lower(s.substr(1)));
        if (it != overrides->end()) { out = it->second; return true; }
        return false;
    }

    if (l == "none" || l == "transparent") {
        out = JZColor(0, 0, 0, 0);
        return true;
    }
    static const std::map<std::string, JZColor> kNames = {
        {"black", JZColor(0, 0, 0)}, {"white", JZColor(255, 255, 255)},
        {"red", JZColor(255, 0, 0)}, {"green", JZColor(0, 128, 0)},
        {"lime", JZColor(0, 255, 0)}, {"blue", JZColor(0, 0, 255)},
        {"yellow", JZColor(255, 255, 0)}, {"cyan", JZColor(0, 255, 255)},
        {"magenta", JZColor(255, 0, 255)}, {"gray", JZColor(128, 128, 128)},
        {"grey", JZColor(128, 128, 128)}, {"orange", JZColor(255, 165, 0)},
        {"purple", JZColor(128, 0, 128)}, {"silver", JZColor(192, 192, 192)},
        {"maroon", JZColor(128, 0, 0)}, {"navy", JZColor(0, 0, 128)}
    };
    auto it = kNames.find(l);
    if (it != kNames.end()) { out = it->second; return true; }

    if (s[0] == '#') {
        const std::string h = s.substr(1);
        int vals[8] = {0};
        if (h.size() == 3 || h.size() == 4 || h.size() == 6 || h.size() == 8) {
            for (size_t i = 0; i < h.size(); ++i)
                if (!parseHexDigit(h[i], vals[i])) return false;
            if (h.size() == 3 || h.size() == 4) {
                out = JZColor((uint8_t)(vals[0] * 17), (uint8_t)(vals[1] * 17),
                              (uint8_t)(vals[2] * 17),
                              (uint8_t)(h.size() == 4 ? vals[3] * 17 : 255));
            } else {
                out = JZColor((uint8_t)(vals[0] * 16 + vals[1]), (uint8_t)(vals[2] * 16 + vals[3]),
                              (uint8_t)(vals[4] * 16 + vals[5]),
                              (uint8_t)(h.size() == 8 ? vals[6] * 16 + vals[7] : 255));
            }
            return true;
        }
        return false;
    }

    if (l.compare(0, 4, "rgb(") == 0 || l.compare(0, 5, "rgba(") == 0) {
        const size_t p = s.find('(');
        const size_t e = s.find(')', p);
        if (p == std::string::npos || e == std::string::npos) return false;
        const std::string inner = s.substr(p + 1, e - p - 1);
        const std::vector<double> v = parseNumberList(inner);
        if (v.size() < 3) return false;
        int c[3] = {0, 0, 0};
        const bool pct = inner.find('%') != std::string::npos;
        for (int i = 0; i < 3; ++i) {
            const double scaled = pct ? v[i] * 2.55 : v[i];
            c[i] = (int)(scaled + 0.5);
        }
        const double av = v.size() >= 4 ? (pct ? v[3] : clamp01(v[3])) : 1;
        const int a = pct ? (int)(av * 2.55 + 0.5) : (int)(av * 255 + 0.5);
        out = JZColor((uint8_t)std::max(0, std::min(255, c[0])),
                      (uint8_t)std::max(0, std::min(255, c[1])),
                      (uint8_t)std::max(0, std::min(255, c[2])),
                      (uint8_t)std::max(0, std::min(255, a)));
        return true;
    }
    return false;
}

enum PaintKind { PaintNone, PaintColor, PaintGradient };

PaintKind parsePaint(const std::string& text, JZColor& color, std::string& gradId,
                     const JZColor* current = nullptr,
                     const std::map<std::string, JZColor>* overrides = nullptr)
{
    const std::string s = trim(text);
    if (s.empty() || lower(s) == "none") return PaintNone;
    if (lower(s).compare(0, 4, "url(") == 0) {
        const size_t p = s.find('#');
        const size_t e = s.find(')', p == std::string::npos ? 0 : p);
        if (p != std::string::npos && e != std::string::npos)
            gradId = s.substr(p + 1, e - p - 1);
        return gradId.empty() ? PaintNone : PaintGradient;
    }
    if (parseColor(s, color, current, overrides)) return PaintColor;
    return PaintNone;
}

// ==================== path d 解析 ====================

class PathData
{
public:
    explicit PathData(const std::string& d) : m_s(d) {}

    JZPainterPath parse()
    {
        JZPainterPath path;
        double cx = 0, cy = 0, sx = 0, sy = 0;
        char cmd = 0;
        for (;;) {
            skip();
            if (m_i >= m_s.size()) break;
            const unsigned char c = (unsigned char)m_s[m_i];
            if (std::isalpha(c) && c != 'e' && c != 'E') {
                cmd = m_s[m_i++];
            } else if (cmd == 0) {
                break;
            }
            const char upper = (char)std::toupper((unsigned char)cmd);
            const bool rel = (cmd >= 'a' && cmd <= 'z');
            switch (upper) {
            case 'M': {
                const double x = number() + (rel ? cx : 0);
                const double y = number() + (rel ? cy : 0);
                path.moveTo(x, y);
                cx = sx = x; cy = sy = y;
                cmd = rel ? 'l' : 'L';
                break;
            }
            case 'L': {
                const double x = number() + (rel ? cx : 0);
                const double y = number() + (rel ? cy : 0);
                path.lineTo(x, y);
                cx = x; cy = y;
                break;
            }
            case 'H': {
                const double x = number() + (rel ? cx : 0);
                path.lineTo(x, cy);
                cx = x;
                break;
            }
            case 'V': {
                const double y = number() + (rel ? cy : 0);
                path.lineTo(cx, y);
                cy = y;
                break;
            }
            case 'C': {
                double v[6];
                for (int i = 0; i < 6; ++i) v[i] = number();
                if (rel) for (int i = 0; i < 6; i += 2) { v[i] += cx; v[i + 1] += cy; }
                path.cubicTo(v[0], v[1], v[2], v[3], v[4], v[5]);
                sx = v[2]; sy = v[3]; cx = v[4]; cy = v[5];
                break;
            }
            case 'S': {
                const double rx = 2 * cx - sx, ry = 2 * cy - sy;
                double v[4];
                for (int i = 0; i < 4; ++i) v[i] = number();
                if (rel) for (int i = 0; i < 4; i += 2) { v[i] += cx; v[i + 1] += cy; }
                path.cubicTo(rx, ry, v[0], v[1], v[2], v[3]);
                sx = v[0]; sy = v[1]; cx = v[2]; cy = v[3];
                break;
            }
            case 'Q': {
                double v[4];
                for (int i = 0; i < 4; ++i) v[i] = number();
                if (rel) for (int i = 0; i < 4; i += 2) { v[i] += cx; v[i + 1] += cy; }
                path.quadTo(v[0], v[1], v[2], v[3]);
                sx = v[0]; sy = v[1]; cx = v[2]; cy = v[3];
                break;
            }
            case 'T': {
                const double rx = 2 * cx - sx, ry = 2 * cy - sy;
                double x = number(), y = number();
                if (rel) { x += cx; y += cy; }
                path.quadTo(rx, ry, x, y);
                sx = rx; sy = ry; cx = x; cy = y;
                break;
            }
            case 'A': {
                const double rx0 = number(), ry0 = number(), rot = number();
                const bool large = flag() != 0;
                const bool sweep = flag() != 0;
                double x = number(), y = number();
                if (rel) { x += cx; y += cy; }
                appendArc(path, cx, cy, rx0, ry0, rot, large, sweep, x, y);
                cx = x; cy = y;
                break;
            }
            case 'Z': {
                path.closeSubpath();
                cx = sx; cy = sy;
                cmd = 0;
                break;
            }
            default:
                return path;
            }
        }
        return path;
    }

private:
    const std::string& m_s;
    size_t m_i = 0;

    void skip()
    {
        while (m_i < m_s.size() && (std::isspace((unsigned char)m_s[m_i]) || m_s[m_i] == ',')) ++m_i;
    }

    double number()
    {
        skip();
        char* end = nullptr;
        const double v = std::strtod(m_s.c_str() + m_i, &end);
        if (end == m_s.c_str() + m_i) return 0;
        m_i = (size_t)(end - m_s.c_str());
        return v;
    }

    int flag()
    {
        skip();
        if (m_i >= m_s.size()) return 0;
        const int v = m_s[m_i] == '1' ? 1 : 0;
        ++m_i;
        return v;
    }

    static double vectorAngle(double ux, double uy, double vx, double vy)
    {
        double dot = ux * vx + uy * vy;
        const double len = std::sqrt(ux * ux + uy * uy) * std::sqrt(vx * vx + vy * vy);
        if (len < 1e-12) return 0;
        dot /= len;
        if (dot > 1) dot = 1;
        if (dot < -1) dot = -1;
        const double a = std::acos(dot);
        return (ux * vy - uy * vx) < 0 ? -a : a;
    }

    // SVG 端点参数化椭圆弧 -> 若干三次贝塞尔 (W3C 实现说明的同一套公式)。
    static void appendArc(JZPainterPath& p, double x1, double y1,
                          double rx, double ry, double phiDeg,
                          bool large, bool sweep, double x2, double y2)
    {
        if (std::fabs(rx) < 1e-9 || std::fabs(ry) < 1e-9 || (x1 == x2 && y1 == y2)) {
            p.lineTo(x2, y2);
            return;
        }
        const double phi = phiDeg * kPi / 180.0;
        const double cp = std::cos(phi), sp = std::sin(phi);
        const double dx = (x1 - x2) * 0.5, dy = (y1 - y2) * 0.5;
        const double x1p = cp * dx + sp * dy;
        const double y1p = -sp * dx + cp * dy;
        rx = std::fabs(rx); ry = std::fabs(ry);
        const double lambda = x1p * x1p / (rx * rx) + y1p * y1p / (ry * ry);
        if (lambda > 1) {
            const double s = std::sqrt(lambda);
            rx *= s; ry *= s;
        }
        const double sign = (large == sweep) ? -1.0 : 1.0;
        const double num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p;
        const double den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
        const double coef = sign * std::sqrt(std::max(0.0, num / std::max(den, 1e-12)));
        const double cxp = coef * rx * y1p / ry;
        const double cyp = -coef * ry * x1p / rx;
        const double ccx = cp * cxp - sp * cyp + (x1 + x2) * 0.5;
        const double ccy = sp * cxp + cp * cyp + (y1 + y2) * 0.5;

        const double ux = (x1p - cxp) / rx, uy = (y1p - cyp) / ry;
        const double vx = (-x1p - cxp) / rx, vy = (-y1p - cyp) / ry;
        double theta = vectorAngle(1, 0, ux, uy);
        double delta = vectorAngle(ux, uy, vx, vy);
        if (!sweep && delta > 0) delta -= 2 * kPi;
        if (sweep && delta < 0) delta += 2 * kPi;

        const int n = std::max(1, (int)std::ceil(std::fabs(delta) / (kPi * 0.5)));
        const double step = delta / n;
        for (int i = 0; i < n; ++i) {
            const double a = theta + step * i;
            const double b = a + step;
            const double ca = std::cos(a), sa = std::sin(a);
            const double cb = std::cos(b), sb = std::sin(b);
            const double px = ccx + rx * ca * cp - ry * sa * sp;
            const double py = ccy + rx * ca * sp + ry * sa * cp;
            const double qx = ccx + rx * cb * cp - ry * sb * sp;
            const double qy = ccy + rx * cb * sp + ry * sb * cp;
            const double dpx = -rx * sa * cp - ry * ca * sp;
            const double dpy = -rx * sa * sp + ry * ca * cp;
            const double dqx = -rx * sb * cp - ry * cb * sp;
            const double dqy = -rx * sb * sp + ry * cb * cp;
            const double alpha = 4.0 / 3.0 * std::tan(step * 0.25);
            p.cubicTo(px + alpha * dpx, py + alpha * dpy,
                      qx - alpha * dqx, qy - alpha * dqy, qx, qy);
        }
    }
};

// ==================== transform ====================

JZMatrix2D parseTransform(const std::string& text)
{
    JZMatrix2D out;
    size_t i = 0;
    while (i < text.size()) {
        if (std::isspace((unsigned char)text[i]) || text[i] == ',') { ++i; continue; }
        const size_t p = text.find('(', i);
        if (p == std::string::npos) break;
        std::string fn = lower(trim(text.substr(i, p - i)));
        const size_t e = text.find(')', p + 1);
        if (e == std::string::npos) break;
        const std::vector<double> v = parseNumberList(text.substr(p + 1, e - p - 1));
        JZMatrix2D t;
        if (fn == "matrix" && v.size() >= 6) {
            t.setMatrix(v[0], v[1], v[2], v[3], v[4], v[5]);
        } else if (fn == "translate" && v.size() >= 1) {
            t = JZMatrix2D::translation(v[0], v.size() >= 2 ? v[1] : 0);
        } else if (fn == "scale" && v.size() >= 1) {
            t = JZMatrix2D::scaling(v[0], v.size() >= 2 ? v[1] : v[0]);
        } else if (fn == "rotate" && v.size() >= 1) {
            const double cx = v.size() >= 3 ? v[1] : 0;
            const double cy = v.size() >= 3 ? v[2] : 0;
            t.multiply(JZMatrix2D::translation(cx, cy));
            t.multiply(JZMatrix2D::rotation(v[0]));
            t.multiply(JZMatrix2D::translation(-cx, -cy));
        } else if (fn == "skewx" && v.size() >= 1) {
            t.setMatrix(1, 0, std::tan(v[0] * kPi / 180.0), 1, 0, 0);
        } else if (fn == "skewy" && v.size() >= 1) {
            t.setMatrix(1, std::tan(v[0] * kPi / 180.0), 0, 1, 0, 0);
        }
        out.multiply(t);
        i = e + 1;
    }
    return out;
}

// ==================== 基础图形 -> path ====================

void addRoundRect(JZPainterPath& p, double x, double y, double w, double h, double rx, double ry)
{
    rx = std::min(std::fabs(rx), w * 0.5);
    ry = std::min(std::fabs(ry), h * 0.5);
    if (rx <= 0 || ry <= 0) { p.addRect(x, y, w, h); return; }
    const double kx = rx * kBezierK, ky = ry * kBezierK;
    p.moveTo(x + rx, y);
    p.lineTo(x + w - rx, y);
    p.cubicTo(x + w - rx + kx, y, x + w, y + ry - ky, x + w, y + ry);
    p.lineTo(x + w, y + h - ry);
    p.cubicTo(x + w, y + h - ry + ky, x + w - rx + kx, y + h, x + w - rx, y + h);
    p.lineTo(x + rx, y + h);
    p.cubicTo(x + rx - kx, y + h, x, y + h - ry + ky, x, y + h - ry);
    p.lineTo(x, y + ry);
    p.cubicTo(x, y + ry - ky, x + rx - kx, y, x + rx, y);
    p.closeSubpath();
}

bool pathBounds(const JZPainterPath& p, double& x0, double& y0, double& x1, double& y1)
{
    x0 = y0 = 1e100;
    x1 = y1 = -1e100;
    for (const auto& e : p.elements()) {
        const int n = (e.type == JZPainterPath::Move || e.type == JZPainterPath::Line) ? 2 : 6;
        for (int i = 0; i < n; i += 2) {
            const double x = e.d[i], y = e.d[i + 1];
            x0 = std::min(x0, x); y0 = std::min(y0, y);
            x1 = std::max(x1, x); y1 = std::max(y1, y);
        }
    }
    return x1 >= x0 && y1 >= y0;
}

bool buildShape(const XmlNode& node, JZPainterPath& path, const VarMap* vars = nullptr)
{
    const std::string tag = node.name;
    const auto len = [&node, vars](const char* key, double def) {
        double v = 0;
        return parseNumber(prop(node, key, "", vars), v) ? v : def;
    };
    if (tag == "path") {
        path = PathData(prop(node, "d", "", vars)).parse();
        return !path.isEmpty();
    }
    if (tag == "rect") {
        const double x = len("x", 0), y = len("y", 0);
        const double w = len("width", 0), h = len("height", 0);
        if (w <= 0 || h <= 0) return false;
        const double rx = len("rx", len("ry", 0)), ry = len("ry", rx);
        addRoundRect(path, x, y, w, h, rx, ry);
        return true;
    }
    if (tag == "circle" || tag == "ellipse") {
        const double cx = len("cx", 0), cy = len("cy", 0);
        const double r = len("r", 0);
        const double rx = tag == "circle" ? r : len("rx", 0);
        const double ry = tag == "circle" ? r : len("ry", 0);
        if (rx <= 0 || ry <= 0) return false;
        path.addEllipse(cx - rx, cy - ry, rx * 2, ry * 2);
        return true;
    }
    if (tag == "line") {
        path.moveTo(len("x1", 0), len("y1", 0));
        path.lineTo(len("x2", 0), len("y2", 0));
        return true;
    }
    if (tag == "polyline" || tag == "polygon") {
        const std::vector<double> v = parseNumberList(prop(node, "points", "", vars));
        if (v.size() < 4) return false;
        path.moveTo(v[0], v[1]);
        for (size_t i = 2; i + 1 < v.size(); i += 2) path.lineTo(v[i], v[i + 1]);
        if (tag == "polygon") path.closeSubpath();
        return true;
    }
    return false;
}

// ==================== 渲染 ====================

struct GradientStop
{
    double pos = 0;
    JZColor color;
};

class Renderer
{
public:
    Renderer(const std::map<std::string, const XmlNode*>& ids, const XmlNode& root,
             const JZColor* current, const std::map<std::string, JZColor>* overrides,
             const VarMap& rootVars)
        : m_ids(ids), m_root(root), m_currentColor(current), m_colorOverrides(overrides),
          m_rootVars(rootVars)
    {
    }

    void render(JZPainter* painter, const JZMatrix2D& view, const JZRect& target)
    {
        m_painter = painter;
        State st;
        st.vars = m_rootVars;
        JZMatrix2D identity;
        (void)view; (void)target;
        for (const auto& child : m_root.children)
            renderNode(*child, identity, st, 0);
        m_painter = nullptr;
    }

    void setView(const JZMatrix2D& view) { m_view = view; }

private:
    struct State {
        double opacity = 1;
        std::string fill = "black";
        std::string stroke = "none";
        double strokeWidth = 1;
        std::string fillRule = "nonzero";
        VarMap vars;
    };

    const std::map<std::string, const XmlNode*>& m_ids;
    const XmlNode& m_root;
    const JZColor* m_currentColor = nullptr;
    const std::map<std::string, JZColor>* m_colorOverrides = nullptr;
    VarMap m_rootVars;
    JZPainter* m_painter = nullptr;
    JZMatrix2D m_view;

    const XmlNode* findGradient(const std::string& id, const VarMap& vars,
                                int depth = 0) const
    {
        if (depth > 8) return nullptr;
        auto it = m_ids.find(id);
        if (it == m_ids.end()) return nullptr;
        const XmlNode* g = it->second;
        if (g->children.empty()) {
            const std::string href = prop(*g, "href", "", &vars);
            if (!href.empty() && href[0] == '#')
                return findGradient(href.substr(1), vars, depth + 1);
        }
        return g;
    }

    std::vector<GradientStop> stopsOf(const XmlNode* g, const VarMap& vars,
                                      int depth = 0) const
    {
        std::vector<GradientStop> out;
        if (!g || depth > 8) return out;
        const std::string href = prop(*g, "href", "", &vars);
        if (!href.empty() && href[0] == '#')
            out = stopsOf(findGradient(href.substr(1), vars, depth + 1), vars, depth + 1);
        for (const auto& c : g->children) {
            if (c->name != "stop") continue;
            double pos = 0;
            if (!parseNumber(prop(*c, "offset", "", &vars), pos)) pos = 0;
            JZColor col(0, 0, 0);
            if (!parseColor(prop(*c, "stop-color", "black", &vars), col,
                            m_currentColor, m_colorOverrides))
                col = JZColor(0, 0, 0);
            double op = 1;
            parseNumber(prop(*c, "stop-opacity", "", &vars), op);
            GradientStop stop;      // VS2015 不支持 push_back({...}) 聚合初始化
            stop.pos = clamp01(pos);
            stop.color = withAlpha(col, op);
            out.push_back(stop);
        }
        std::stable_sort(out.begin(), out.end(),
                         [](const GradientStop& a, const GradientStop& b) { return a.pos < b.pos; });
        return out;
    }

    double objectCoord(const std::string& text, double b0, double span,
                       bool objectBox, double viewport) const
    {
        double v = 0;
        bool pct = false;
        if (!parseLength(text, v, pct)) return b0;
        if (objectBox) return b0 + (pct ? v : v) * span;
        return pct ? v * viewport : v;
    }

    JZBrush brushFor(const std::string& paint, const JZPainterPath& path, double op,
                     const VarMap& vars)
    {
        JZColor col;
        std::string id;
        const PaintKind kind = parsePaint(paint, col, id, m_currentColor, m_colorOverrides);
        if (kind == PaintNone) return JZBrush(JZColor(0, 0, 0, 0));
        if (kind == PaintColor) return JZBrush(withAlpha(col, op));

        const XmlNode* g = findGradient(id, vars);
        if (!g) return JZBrush(JZColor(0, 0, 0, 0));
        std::vector<GradientStop> stops = stopsOf(g, vars);
        for (GradientStop& s : stops) s.color = withAlpha(s.color, op);
        if (stops.size() < 2) return JZBrush(JZColor(0, 0, 0, 0));

        const bool objectBox = lower(prop(*g, "gradientUnits", "objectBoundingBox", &vars)) != "userspaceonuse";
        double bx0 = 0, by0 = 0, bx1 = 1, by1 = 1;
        pathBounds(path, bx0, by0, bx1, by1);
        const double bw = bx1 - bx0, bh = by1 - by0;
        const double viewport = 1;
        const JZMatrix2D gt = parseTransform(prop(*g, "gradientTransform", "", &vars));
        std::vector<JZGradientStop> ds;
        for (const auto& s : stops) ds.push_back(JZGradientStop(s.pos, s.color));

        if (g->name == "radialGradient") {
            double cx = objectCoord(prop(*g, "cx", "50%", &vars), bx0, bw, objectBox, viewport);
            double cy = objectCoord(prop(*g, "cy", "50%", &vars), by0, bh, objectBox, viewport);
            double rx = objectCoord(prop(*g, "r", "50%", &vars), 0, objectBox ? bw : 1, objectBox, viewport);
            double ry = objectCoord(prop(*g, "r", "50%", &vars), 0, objectBox ? bh : 1, objectBox, viewport);
            if (!objectBox) { rx = std::fabs(rx); ry = std::fabs(ry); }
            double ox = 0, oy = 0;
            gt.map(cx, cy, ox, oy);
            JZBrush b;
            b.setRadialGradient(JZPoint((int)std::floor(ox + 0.5), (int)std::floor(oy + 0.5)),
                                std::fabs(rx), std::fabs(ry), ds);
            return b;
        }

        double x1 = objectCoord(prop(*g, "x1", "0%", &vars), bx0, bw, objectBox, viewport);
        double y1 = objectCoord(prop(*g, "y1", "0%", &vars), by0, bh, objectBox, viewport);
        double x2 = objectCoord(prop(*g, "x2", "100%", &vars), bx0, bw, objectBox, viewport);
        double y2 = objectCoord(prop(*g, "y2", "0%", &vars), by0, bh, objectBox, viewport);
        double ox1 = 0, oy1 = 0, ox2 = 0, oy2 = 0;
        gt.map(x1, y1, ox1, oy1);
        gt.map(x2, y2, ox2, oy2);
        JZBrush b;
        b.setLinearGradient(JZPoint((int)std::floor(ox1 + 0.5), (int)std::floor(oy1 + 0.5)),
                            JZPoint((int)std::floor(ox2 + 0.5), (int)std::floor(oy2 + 0.5)), ds);
        return b;
    }

    void renderShape(const XmlNode& node, const JZPainterPath& path,
                     const State& st, const JZMatrix2D& matrix)
    {
        if (path.isEmpty()) return;
        const double fillOp = st.opacity * propDouble(node, "fill-opacity", 1, st.vars);
        const double strokeOp = st.opacity * propDouble(node, "stroke-opacity", 1, st.vars);
        const bool odd = lower(st.fillRule) == "evenodd";

        m_painter->save();
        JZMatrix2D combined = m_view;
        combined.multiply(matrix);
        m_painter->setTransform(combined);

        JZColor strokeColor;
        std::string strokeGrad;
        const PaintKind sk = parsePaint(st.stroke, strokeColor, strokeGrad,
                                        m_currentColor, m_colorOverrides);
        if (sk != PaintNone) {
            JZPen pen;
            if (sk == PaintColor) pen.setColor(withAlpha(strokeColor, strokeOp));
            else pen.setColor(withAlpha(brushFor(st.stroke, path, strokeOp, st.vars).color(), strokeOp));
            double rawWidth = st.strokeWidth;
            parseNumber(prop(node, "stroke-width", "", &st.vars), rawWidth);
            pen.setWidth(std::max(1, (int)std::floor(rawWidth + 0.5)));
            const std::vector<double> dash = parseNumberList(prop(node, "stroke-dasharray", "", &st.vars));
            if (!dash.empty() && rawWidth > 0) {
                std::vector<double> pat;
                for (double d : dash) pat.push_back(std::max(0.01, d / rawWidth));
                pen.setDashPattern(pat);
            }
            const std::string cap = lower(prop(node, "stroke-linecap", "", &st.vars));
            if (cap == "round") pen.setCapStyle(JZPen::RoundCap);
            else if (cap == "square") pen.setCapStyle(JZPen::SquareCap);
            const std::string join = lower(prop(node, "stroke-linejoin", "", &st.vars));
            if (join == "round") pen.setJoinStyle(JZPen::RoundJoin);
            else if (join == "bevel") pen.setJoinStyle(JZPen::BevelJoin);
            double ml = 10;
            if (parseNumber(prop(node, "stroke-miterlimit", "", &st.vars), ml)) pen.setMiterLimit(ml);
            m_painter->setPen(pen);
        }

        JZColor fillColor;
        std::string fillGrad;
        const PaintKind fk = parsePaint(st.fill, fillColor, fillGrad,
                                        m_currentColor, m_colorOverrides);
        if (fk != PaintNone) {
            m_painter->setBrush(brushFor(st.fill, path, fillOp, st.vars));
            m_painter->fillPath(path, odd);
        }
        if (sk != PaintNone)
            m_painter->drawPath(path);
        m_painter->restore();
    }

    double propDouble(const XmlNode& node, const std::string& key, double def,
                      const VarMap& vars) const
    {
        double v = 0;
        return parseNumber(prop(node, key, "", &vars), v) ? v : def;
    }

    void renderNode(const XmlNode& node, const JZMatrix2D& parent,
                    const State& inherited, int depth)
    {
        if (depth > 32) return;
        const std::string& tag = node.name;
        if (tag == "defs" || tag == "linearGradient" || tag == "radialGradient" || tag == "stop")
            return;

        State st = inherited;
        collectVars(node, st.vars);
        double localOp = 1;
        if (parseNumber(prop(node, "opacity", "", &st.vars), localOp)) st.opacity *= clamp01(localOp);
        std::string v;
        if (propOf(node, "fill", v, &st.vars)) st.fill = v;
        if (propOf(node, "stroke", v, &st.vars)) st.stroke = v;
        if (propOf(node, "fill-rule", v, &st.vars)) st.fillRule = v;
        parseNumber(prop(node, "stroke-width", "", &st.vars), st.strokeWidth);

        JZMatrix2D matrix = parent;
        const std::string tr = prop(node, "transform", "", &st.vars);
        if (!tr.empty()) matrix.multiply(parseTransform(tr));

        if (tag == "use") {
            const std::string href = prop(node, "href", "", &st.vars);
            if (!href.empty() && href[0] == '#') {
                auto it = m_ids.find(href.substr(1));
                if (it != m_ids.end()) {
                    JZMatrix2D m = matrix;
                    m.translate(propDouble(node, "x", 0, st.vars),
                                propDouble(node, "y", 0, st.vars));
                    renderNode(*it->second, m, st, depth + 1);
                }
            }
            return;
        }

        if (tag == "svg" || tag == "g" || tag == "a" || tag == "switch") {
            for (const auto& c : node.children) renderNode(*c, matrix, st, depth + 1);
            return;
        }

        JZPainterPath path;
        if (buildShape(node, path, &st.vars)) renderShape(node, path, st, matrix);
    }
};

std::shared_ptr<XmlNode> findRoot(const std::shared_ptr<XmlNode>& node)
{
    if (!node) return nullptr;
    if (node->name == "svg") return node;
    for (const auto& c : node->children) {
        auto r = findRoot(c);
        if (r) return r;
    }
    return nullptr;
}

void collectIds(const std::shared_ptr<XmlNode>& node, std::map<std::string, const XmlNode*>& ids)
{
    if (!node) return;
    const std::string id = node->attrs.find("id") != node->attrs.end() ? node->attrs["id"] : "";
    if (!id.empty() && ids.find(id) == ids.end()) ids[id] = node.get();
    for (const auto& c : node->children) collectIds(c, ids);
}

bool parseViewBox(const XmlNode& root, double& x, double& y, double& w, double& h,
                  const VarMap* vars = nullptr)
{
    const std::vector<double> v = parseNumberList(prop(root, "viewBox", "", vars));
    if (v.size() < 4 || v[2] <= 0 || v[3] <= 0) return false;
    x = v[0]; y = v[1]; w = v[2]; h = v[3];
    return true;
}

bool rootNaturalSize(const XmlNode& root, int& w, int& h)
{
    VarMap vars;
    collectVars(root, vars);
    double vx = 0, vy = 0, vw = 0, vh = 0;
    const bool hasVb = parseViewBox(root, vx, vy, vw, vh, &vars);
    double rw = 0, rh = 0;
    bool wp = false, hp = false;
    const bool hasW = parseLength(prop(root, "width", "", &vars), rw, wp);
    const bool hasH = parseLength(prop(root, "height", "", &vars), rh, hp);
    if (hasW && !wp && rw > 0) w = (int)std::floor(rw + 0.5);
    else if (hasVb) w = (int)std::floor(vw + 0.5);
    else if (hasW && wp) w = (int)std::floor(rw * (hasVb ? vw : 300) + 0.5);
    else w = 300;
    if (hasH && !hp && rh > 0) h = (int)std::floor(rh + 0.5);
    else if (hasVb) h = (int)std::floor(vh + 0.5);
    else if (hasH && hp) h = (int)std::floor(rh * (hasVb ? vh : 150) + 0.5);
    else h = 150;
    w = std::max(1, std::min(8192, w));
    h = std::max(1, std::min(8192, h));
    return true;
}

} // namespace

// ==================== JZSvg 实现 ====================

struct JZSvg::Impl
{
    std::shared_ptr<XmlNode> root;
    std::map<std::string, const XmlNode*> ids;
    int natW = 0;
    int natH = 0;
};

bool JZSvg::isSvgData(const void* data, int len)
{
    if (!data || len <= 0) return false;
    std::string s((const char*)data, (size_t)len);
    const size_t b = s.find_first_not_of(" \t\r\n\xEF\xBB\xBF");
    if (b == std::string::npos) return false;
    return startsWith(lower(s), b, "<svg") || startsWith(lower(s), b, "<?xml");
}

bool JZSvg::naturalSize(const void* data, int len, int& w, int& h)
{
    JZSvg svg;
    if (!svg.loadData(data, len)) return false;
    return svg.size(w, h);
}

bool JZSvg::loadData(const void* data, int len, std::string* error)
{
    clear();
    if (!data || len <= 0) {
        if (error) *error = "SVG 数据为空";
        return false;
    }
    std::string text((const char*)data, (size_t)len);
    XmlParser parser(text);
    auto doc = parser.parse(error);
    auto root = findRoot(doc);
    if (!root) {
        if (error) *error = "未找到 <svg> 根节点";
        return false;
    }
    m_impl = std::make_shared<Impl>();
    m_impl->root = root;
    collectIds(doc, m_impl->ids);
    rootNaturalSize(*root, m_impl->natW, m_impl->natH);
    return true;
}

bool JZSvg::loadFile(const std::string& path, std::string* error)
{
    std::ifstream f(path.c_str(), std::ios::binary);
    if (!f) {
        if (error) *error = "无法打开 SVG: " + path;
        return false;
    }
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return loadData(text.data(), (int)text.size(), error);
}

bool JZSvg::isValid() const
{
    return m_impl && m_impl->root;
}

void JZSvg::clear()
{
    m_impl.reset();
}

void JZSvg::setVariable(const std::string& name, const std::string& value)
{
    std::string key = trim(name);
    if (key.compare(0, 2, "--") == 0)
        key = key.substr(2);
    if (!key.empty())
        m_variables[key] = value;
}

void JZSvg::setVariables(const std::string& declarations)
{
    const std::map<std::string, std::string> decls = parseDeclarations(declarations);
    for (const auto& d : decls)
        if (d.first.compare(0, 2, "--") == 0)
            setVariable(d.first, d.second);
}

void JZSvg::clearVariables()
{
    m_variables.clear();
    m_colorVarNames.clear();
}

void JZSvg::setColor(const JZColor& color)
{
    m_currentColor = color;
    m_hasCurrentColor = true;
    m_variables["current-color"] = colorToHex(color);
    m_colorVarNames.insert("current-color");
}

void JZSvg::setColorOverride(const std::string& name, const JZColor& color)
{
    std::string key = trim(name);
    if (key.compare(0, 2, "--") == 0)
        key = key.substr(2);
    if (key.empty()) return;
    m_colorOverrides[key] = color;
    m_variables[key] = colorToHex(color);
    m_colorVarNames.insert(key);
}

void JZSvg::clearColorOverrides()
{
    for (const std::string& key : m_colorVarNames)
        m_variables.erase(key);
    m_colorVarNames.clear();
    m_colorOverrides.clear();
    m_hasCurrentColor = false;
}

bool JZSvg::size(int& w, int& h) const
{
    if (!isValid()) { w = h = 0; return false; }
    w = m_impl->natW;
    h = m_impl->natH;
    return true;
}

JZImage JZSvg::toImage(int w, int h) const
{
    if (!isValid()) return JZImage();
    if (w <= 0) w = m_impl->natW;
    if (h <= 0) h = m_impl->natH;
    if (w <= 0 || h <= 0) return JZImage();

    JZImage img = JZImage::create(w, h, JZColor(0, 0, 0, 0));
    if (img.isNull()) return JZImage();
    {
        JZPainter painter(img);
        render(&painter, JZRect(0, 0, w, h));
    }
    return img;
}

JZPixmap JZSvg::toPixmap(int w, int h) const
{
    JZImage img = toImage(w, h);
    if (img.isNull()) return JZPixmap();
    return JZPixmap::fromImage(img);
}

void JZSvg::render(JZPainter* painter, const JZRect& target) const
{
    if (!painter || !isValid() || target.width() <= 0 || target.height() <= 0)
        return;

    const XmlNode& root = *m_impl->root;
    VarMap rootVars = m_variables;
    for (const auto& kv : m_colorOverrides)
        rootVars[kv.first] = colorToHex(kv.second);
    if (m_hasCurrentColor)
        rootVars["current-color"] = colorToHex(m_currentColor);
    collectVars(root, rootVars);   // 元素自身的 style 覆盖外部注入

    double vx = 0, vy = 0, vw = 0, vh = 0;
    if (!parseViewBox(root, vx, vy, vw, vh, &rootVars)) {
        vw = m_impl->natW;
        vh = m_impl->natH;
    }
    const double sx = (double)target.width() / vw;
    const double sy = (double)target.height() / vh;
    const std::string par = lower(prop(root, "preserveAspectRatio", "xMidYMid meet", &rootVars));
    const bool slice = par.find("slice") != std::string::npos;
    const double s = slice ? std::max(sx, sy) : std::min(sx, sy);
    double tx = 0, ty = 0;
    if (par.find("none") == std::string::npos) {
        const double alignedW = vw * s, alignedH = vh * s;
        double fx = 0.5, fy = 0.5;
        if (par.compare(0, 4, "xMin") == 0) fx = 0;
        else if (par.compare(0, 4, "xMax") == 0) fx = 1;
        if (par.find("YMin") != std::string::npos) fy = 0;
        else if (par.find("YMax") != std::string::npos) fy = 1;
        tx = (target.width() - alignedW) * fx;
        ty = (target.height() - alignedH) * fy;
    }

    JZMatrix2D view;
    view.translate(target.x() + tx, target.y() + ty);
    view.scale(s, s);
    view.translate(-vx, -vy);

    Renderer renderer(m_impl->ids, root,
                      m_hasCurrentColor ? &m_currentColor : nullptr, &m_colorOverrides,
                      rootVars);
    renderer.setView(view);
    renderer.render(painter, view, target);
}
