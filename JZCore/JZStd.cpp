#ifdef _WIN32
#include <Windows.h>
#endif

#include <string>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cerrno>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <cstdio>
#include <cctype>
#include <thread>
#include <stdarg.h>
#include <limits.h>
#include "JZStd.h"
#include "JZDebug.h"
#include "JZUtf8Iterator.h"

using namespace std;

string str_asprintf(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);

    // 第一次调用 vsnprintf 来获取所需缓冲区大小
    va_list args_copy;
    va_copy(args_copy, args);
    int len = vsnprintf(nullptr, 0, fmt, args_copy);
    va_end(args_copy);

    if (len < 0) {
        va_end(args);
        return ""; // 格式化失败
    }

    // 分配足够的内存（+1 是为了 '\0' 结束符）
    string result(len + 1, '\0');

    // 第二次调用 vsnprintf 来实际格式化字符串
    vsnprintf(&result[0], result.size(), fmt, args);

    va_end(args);

    // 去掉多余的 '\0'
    result.pop_back();
    return result;
}

// 可变参数版本
string str_vasprintf(const char *fmt, va_list ap)
{
    va_list ap_copy;
    va_copy(ap_copy, ap);

    // 第一次调用：获取所需缓冲区大小
    int len = vsnprintf(nullptr, 0, fmt, ap_copy);
    va_end(ap_copy);

    if (len < 0) 
        return ""; // 格式化失败

    // 分配足够空间（+1 用于 '\0' 结束符）
    string str(len, '\0');

    // 第二次调用：实际格式化到字符串
    vsnprintf(&str[0], len + 1, fmt, ap);

    return str;
}

bool str_startsWith(const string &str, const string &prefix, bool caseSensitive) {
    if (prefix.length() > str.length()) return false;
    if (caseSensitive) {
        return str.compare(0, prefix.length(), prefix) == 0;
    }
    else {
        string s = str_toLower(str);
        string p = str_toLower(prefix);
        return s.compare(0, p.length(), p) == 0;
    }
}

bool str_endsWith(const string &str, const string &suffix, bool caseSensitive) {
    if (suffix.length() > str.length()) return false;
    if (caseSensitive) {
        return str.compare(str.length() - suffix.length(), suffix.length(), suffix) == 0;
    }
    else {
        string s = str_toLower(str);
        string su = str_toLower(suffix);
        return s.compare(s.length() - su.length(), su.length(), su) == 0;
    }
}

bool str_contains(const string &str, const string &substr, bool caseSensitive) {
    if (caseSensitive) {
        return str.find(substr) != string::npos;
    }
    else {
        string s = str_toLower(str);
        string sub = str_toLower(substr);
        return s.find(sub) != string::npos;
    }
}

bool str_matchWildcard(const string &str, const string &pattern, bool caseSensitive)
{
    // UTF-8 -> 码点序列: ? 匹配一个码点, 而不是一个字节。
    auto decode = [](const string &text) {
        vector<char32_t> cps;
        cps.reserve(text.size());
        size_t pos = 0;
        while (pos < text.size())
        {
            char32_t cp = 0;
            int len = 1;
            JZUtf8Iterator::decode(text.data(), text.size(), pos, cp, len);
            cps.push_back(cp);
            pos += static_cast<size_t>(len);
        }
        return cps;
    };

    vector<char32_t> s = decode(str);
    vector<char32_t> p = decode(pattern);

    // 只折叠 ASCII, 非 ASCII 大小写原样比较 (与 str_toLower 同一口径)。
    auto lower = [caseSensitive](char32_t c) -> char32_t
    {
        if (caseSensitive || c >= 0x80)
            return c;
        return static_cast<char32_t>(::tolower(static_cast<unsigned char>(c)));
    };

    // 贪心 + 回溯: starPi 记住 '*' 之后的模式位置, starSi 记住当前回溯起点。
    size_t si = 0, pi = 0;
    size_t starSi = string::npos, starPi = string::npos;
    while (si < s.size())
    {
        char32_t pc = pi < p.size() ? lower(p[pi]) : 0;
        if (pc == '*')
        {
            starPi = ++pi;
            starSi = si;
        }
        else if (pi < p.size() && (pc == '?' || pc == lower(s[si])))
        {
            ++pi;
            ++si;
        }
        else if (starPi != string::npos)
        {
            pi = starPi;
            si = ++starSi;
        }
        else
        {
            return false;
        }
    }

    while (pi < p.size() && lower(p[pi]) == '*')
        ++pi;
    return pi == p.size();
}

void str_chop(string &str, int n) {
    if (n <= 0) 
        return;
    
    size_t len = str.length();
    if ((size_t)n >= len)
        str.clear();
    else
        str = str.substr(0, len - n);
}

string str_mid(const string &str, size_t pos, int len) {
    if (pos >= str.length()) return "";
    if (len < 0) return str.substr(pos);
    return str.substr(pos, len);
}

// 取左侧n个字符
string str_left(const string &s, size_t n)
{
    if (n >= s.size())
        return s;
    return s.substr(0, n);
}

// 取右侧n个字符
string str_right(const string &s, size_t n)
{
    if (n >= s.size())
        return s;
    return s.substr(s.size() - n, n);
}

void str_replace(string &str, const string &oldstr, const string &newstr) {    
    size_t pos = 0;
    while ((pos = str.find(oldstr, pos)) != string::npos) {
        str.replace(pos, oldstr.length(), newstr);
        pos += newstr.length();
    }
}

void str_remove(string &str, const string &substr) {    
    return str_replace(str, substr, "");
}

void str_prepend(string &src, const string &prefix)
{
    src.insert(src.begin(), prefix.begin(), prefix.end());
}

void str_append(string& str, const string& other)
{
    str += other;
}

// 只折叠 ASCII, 非 ASCII 字节原样保留。
// 逐字节处理: UTF-8 多字节序列里每个字节都 >= 0x80, 不会被误改; 也不会因为
// 整串不是合法 UTF-8 就把结果变成空串 (旧实现整串转码时会这么干)。
static string str_foldAscii(const string &str, bool toUpper)
{
    string out;
    out.reserve(str.size());
    for (size_t i = 0; i < str.size(); ++i)
    {
        const unsigned char ch = static_cast<unsigned char>(str[i]);
        if (ch < 0x80)
            out.push_back(static_cast<char>(toUpper ? ::toupper(ch) : ::tolower(ch)));
        else
            out.push_back(str[i]);
    }
    return out;
}

string str_toLower(const string &str) {
    return str_foldAscii(str, false);
}

string str_toUpper(const string &str) {
    return str_foldAscii(str, true);
}

string str_trimmed(const string &str) {
    if (str.empty()) return "";
    size_t start = 0;
    size_t end = str.length();
    while (start < end && isspace((unsigned char)str[start])) start++;
    while (end > start && isspace((unsigned char)str[end - 1])) end--;
    return str.substr(start, end - start);
}

string str_utf8_truncate(const string &str, size_t maxBytes) {
    if (str.size() <= maxBytes) return str;
    size_t n = maxBytes;
    // 0x80~0xBF 是 UTF-8 续字节: 停在这种字节上说明正落在某个多字节字符中间, 往前退到首字节
    while (n > 0 && (((unsigned char)str[n]) & 0xC0) == 0x80) n--;
    return str.substr(0, n);
}

string str_simplified(const string &str) {
    std::string res;
    bool in_space = true;

    for (char ch : str)
    {
        unsigned char c = static_cast<unsigned char>(ch);
        if (isspace(c))
        {
            if (!in_space)
            {
                res += ' ';
                in_space = true;
            }
        }
        else
        {
            res += ch;
            in_space = false;
        }
    }
    // 去掉末尾可能多余的一个空格
    if (!res.empty() && res.back() == ' ')
        res.pop_back();
    return res;
}

vector<string> str_split(const string &str, const string &sep, JZ::SplitBehavior behavior)
{
    vector<string> result;
    if (sep.empty()) {
        // 如果分隔符为空，返回整个字符串作为一个元素
        result.push_back(str);
        return result;
    }

    size_t pos = 0;
    while (true) {
        size_t next = str.find(sep, pos);
        string token = str.substr(pos, next - pos);

        if (behavior == JZ::KeepEmptyParts || !token.empty()) {
            result.push_back(token);
        }

        if (next == string::npos) {
            break;
        }

        pos = next + sep.size();
    }

    return result;
}

string str_join(const vector<string> &v, const string &sep)
{
    if (v.empty()) return "";

    string result;

    // 预留空间，减少内存分配
    size_t total_len = 0;
    for (const auto &s : v) {
        total_len += s.size();
    }
    total_len += sep.size() * (v.size() - 1);
    result.reserve(total_len);

    // 拼接第一个字符串
    result += v[0];

    // 拼接剩余的字符串和分隔符
    for (size_t i = 1; i < v.size(); ++i) {
        result += sep;
        result += v[i];
    }

    return result;
}

int str_indexOf(const string &str, const string &substr, int pos, bool caseSensitive ) 
{
    if (pos < 0) pos = 0;
    size_t p = static_cast<size_t>(pos);

    if (p > str.size()) return -1;
    if (substr.empty()) return static_cast<int>(p);

    if (caseSensitive) {
        // 大小写敏感：直接查找
        size_t found = str.find(substr, p);
        return (found == string::npos) ? -1 : static_cast<int>(found);
    }
    else {
        // 忽略大小写：先转换为小写再查找
        string lower_str = str_toLower(str);
        string lower_sub = str_toLower(substr);

        size_t found = lower_str.find(lower_sub, p);
        return (found == string::npos) ? -1 : static_cast<int>(found);
    }
}

int str_lastIndexOf(const string &str, const string &substr, int pos, bool caseSensitive) 
{
    if (substr.empty()) {
        if (pos < 0 || static_cast<size_t>(pos) >= str.size())
            return static_cast<int>(str.size());
        return pos;
    }

    size_t p = (pos < 0) ? str.size() : static_cast<size_t>(pos + 1);
    if (p > str.size()) p = str.size();

    if (caseSensitive) {
        // 大小写敏感：直接反向查找
        size_t found = str.rfind(substr, p - 1);
        return (found == string::npos) ? -1 : static_cast<int>(found);
    }
    else {
        // 忽略大小写：先转换为小写再反向查找
        string lower_str = str_toLower(str);
        string lower_sub = str_toLower(substr);

        size_t found = lower_str.rfind(lower_sub, p - 1);
        return (found == string::npos) ? -1 : static_cast<int>(found);
    }
}

// 整数解析的公共准备: 校验进制, 去掉首尾空白(两边一致 —— 老实现只忍首部空白).
// 返回 false 表示这一串肯定解析不出东西。
static bool str_prepareNumber(const string& str, int base, string* out)
{
    if (base != 0 && (base < 2 || base > 36))
        return false;

    *out = str_trimmed(str);
    return !out->empty();
}

// 整串是否都被消费掉(不允许 "12abc" 这种尾巴)
static bool str_numberDone(const string& s, const char* end_ptr)
{
    return end_ptr != s.c_str() && *end_ptr == '\0';
}

int str_toInt(const string& str, bool* ok, int base)
{
    if (ok != nullptr)
        *ok = false;

    string s;
    if (!str_prepareNumber(str, base, &s))
        return 0;

    // 统一用 strtoll: Windows 的 long 只有 32 位, 用 strtol 会在 64 位平台上行为不一致
    errno = 0;
    char* end_ptr = nullptr;
    long long value = strtoll(s.c_str(), &end_ptr, base);
    if (errno != 0 || !str_numberDone(s, end_ptr))
        return 0;
    if (value < INT_MIN || value > INT_MAX)
        return 0;

    if (ok != nullptr)
        *ok = true;
    return static_cast<int>(value);
}

unsigned int str_toUInt(const string& str, bool* ok, int base)
{
    if (ok != nullptr)
        *ok = false;

    string s;
    if (!str_prepareNumber(str, base, &s))
        return 0;

    // strtoull 会把 "-1" 回绕成 ULLONG_MAX 且不报错, 必须自己挡住负号
    if (s[0] == '-')
        return 0;

    errno = 0;
    char* end_ptr = nullptr;
    unsigned long long value = strtoull(s.c_str(), &end_ptr, base);
    if (errno != 0 || !str_numberDone(s, end_ptr))
        return 0;
    if (value > UINT_MAX)
        return 0;

    if (ok != nullptr)
        *ok = true;
    return static_cast<unsigned int>(value);
}

int64_t str_toInt64(const string& str, bool* ok, int base)
{
    if (ok != nullptr)
        *ok = false;

    string s;
    if (!str_prepareNumber(str, base, &s))
        return 0;

    errno = 0;
    char* end_ptr = nullptr;
    long long value = strtoll(s.c_str(), &end_ptr, base);
    if (errno != 0 || !str_numberDone(s, end_ptr))
        return 0;   // 越界由 ERANGE 兜住

    if (ok != nullptr)
        *ok = true;
    return static_cast<int64_t>(value);
}

uint64_t str_toUInt64(const string& str, bool* ok, int base)
{
    if (ok != nullptr)
        *ok = false;

    string s;
    if (!str_prepareNumber(str, base, &s))
        return 0;

    // 同 str_toUInt: 负号会被回绕, 直接判失败
    if (s[0] == '-')
        return 0;

    errno = 0;
    char* end_ptr = nullptr;
    unsigned long long value = strtoull(s.c_str(), &end_ptr, base);
    if (errno != 0 || !str_numberDone(s, end_ptr))
        return 0;

    if (ok != nullptr)
        *ok = true;
    return static_cast<uint64_t>(value);
}

double str_toDouble(const string& str, bool* ok)
{
    if (ok != nullptr)
        *ok = false;

    string s = str_trimmed(str);
    if (s.empty())
        return 0.0;

    errno = 0;
    char* end_ptr = nullptr;
    double value = strtod(s.c_str(), &end_ptr);

    // 三个失败条件一次判完:
    //   errno      -> 上溢("1e999")/下溢
    //   没吃完     -> 空串 / "123abc"
    //   !isfinite  -> strtod 对 "inf"/"nan" 不设 errno, 会当成成功, 这类值一律不要
    if (errno != 0 || !str_numberDone(s, end_ptr) || !std::isfinite(value))
        return 0.0;

    if (ok != nullptr)
        *ok = true;
    return value;
}

string str_escape(const string& src)
{
    string dst;
    dst.reserve(src.size() * 2);  // 预留空间，避免频繁重分配

    for (unsigned char ch : src)
    {
        switch (ch)
        {
        case '\\':  dst += "\\\\"; break;
        case '"':   dst += "\\\""; break;
        case '\'':  dst += "\\'";  break;
        case '\a':  dst += "\\a";  break;
        case '\b':  dst += "\\b";  break;
        case '\f':  dst += "\\f";  break;
        case '\n':  dst += "\\n";  break;
        case '\r':  dst += "\\r";  break;
        case '\t':  dst += "\\t";  break;
        case '\v':  dst += "\\v";  break;
        default:
            // ASCII不可打印控制字符(0~31、127)用十六进制转义
            if (ch < 0x20 || ch == 0x7F)
            {
                char buf[5];
                snprintf(buf, sizeof(buf), "\\x%02X", static_cast<uint8_t>(ch));
                dst += buf;
            }
            else
            {
                dst.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    return dst;
}

namespace {

// 十六进制字符转数值，非法返回 -1
int hex2val(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

// Unicode码点转UTF-8字节写入dst (非法码点替换为 U+FFFD; 编码统一走 JZUtf8Iterator)
void codepoint_to_utf8(string& dst, char32_t cp)
{
    if (cp > 0x10FFFF)
        cp = 0xFFFD;
    JZUtf8Iterator::encode(cp, dst);
}

// 读取固定N位十六进制，成功返回数值并更新 idx，失败返回 -1 且不修改 idx
int read_fixed_hex(const string& src, size_t& idx, size_t len)
{
    size_t tmp = idx;
    unsigned int val = 0;
    for (size_t k = 0; k < len; ++k)
    {
        if (tmp >= src.size())
            return -1;
        int v = hex2val(src[tmp]);
        if (v == -1)
            return -1;
        val = (val << 4) | v;
        ++tmp;
    }
    // 全部成功，更新外部索引
    idx = tmp;
    return static_cast<int>(val);
}

} // anonymous namespace

// 任何语法错误(孤立反斜杠 / 越界 / 不完整 / 不认识的转义)一律 jzWarning + 返回空串,
// 不做"保留原文继续跑"的兜底 —— 调用方拿到空串即视为整串非法。
string str_unescape(const string& src)
{
    string dst;
    dst.reserve(src.size());
    const size_t len = src.size();
    size_t i = 0;

    while (i < len)
    {
        char ch = src[i++];
        if (ch != '\\')
        {
            dst.push_back(ch);
            continue;
        }

        // 末尾孤立反斜杠
        if (i >= len)
        {
            jzWarning("unescape warning: trailing backslash at index %zu", i - 1);
            return string();
        }

        const size_t esc_pos = i - 1;
        char esc_c = src[i];

        // 1. 八进制转义 \ddd 最多3位 0~7
        if (esc_c >= '0' && esc_c <= '7')
        {
            unsigned int val = esc_c - '0';
            ++i;
            int cnt = 1;
            while (i < len && cnt < 3)
            {
                char c = src[i];
                if (c >= '0' && c <= '7')
                {
                    val = val * 8 + (c - '0');
                    ++i;
                    cnt++;
                }
                else
                    break;
            }
            if (val > 0xFF)
            {
                jzWarning("unescape warning: octal escape \\%o overflow (val=%u) at index %zu", val, val, esc_pos);
                return string();
            }
            dst.push_back(static_cast<char>(static_cast<uint8_t>(val)));
            continue;
        }

        // 2. 十六进制 \x 任意位十六进制，单字节
        if (esc_c == 'x')
        {
            ++i;
            unsigned int val = 0;
            bool has_digit = false;
            while (i < len)
            {
                int v = hex2val(src[i]);
                if (v == -1)
                    break;
                val = (val << 4) | static_cast<unsigned int>(v);
                has_digit = true;
                ++i;
            }
            if (!has_digit)
            {
                jzWarning("unescape warning: incomplete hex escape \\x at index %zu", esc_pos);
                return string();
            }
            if (val > 0xFF)
            {
                jzWarning("unescape warning: hex escape overflow 0x%X at index %zu", val, esc_pos);
                return string();
            }
            dst.push_back(static_cast<char>(static_cast<uint8_t>(val)));
            continue;
        }

        // 3. C++11 Unicode转义 \uXXXX(4位16进制) \UXXXXXXXX(8位16进制) → UTF-8
        if (esc_c == 'u')
        {
            ++i;
            int cp = read_fixed_hex(src, i, 4);
            if (cp == -1)
            {
                jzWarning("unescape warning: incomplete \\uXXXX escape at index %zu", esc_pos);
                return string();
            }
            codepoint_to_utf8(dst, static_cast<char32_t>(cp));
            continue;
        }
        if (esc_c == 'U')
        {
            ++i;
            int cp = read_fixed_hex(src, i, 8);
            if (cp == -1)
            {
                jzWarning("unescape warning: incomplete \\UXXXXXXXX escape at index %zu", esc_pos);
                return string();
            }
            codepoint_to_utf8(dst, static_cast<char32_t>(static_cast<uint32_t>(cp)));
            continue;
        }

        // 4. C++标准单字符转义序列
        ++i;
        switch (esc_c)
        {
        case '\\': dst.push_back('\\'); break;
        case '\'': dst.push_back('\''); break;
        case '"':  dst.push_back('"');  break;
        case 'a':  dst.push_back('\a'); break;
        case 'b':  dst.push_back('\b'); break;
        case 'f':  dst.push_back('\f'); break;
        case 'n':  dst.push_back('\n'); break;
        case 'r':  dst.push_back('\r'); break;
        case 't':  dst.push_back('\t'); break;
        case 'v':  dst.push_back('\v'); break;
        default:
            jzWarning("unescape warning: invalid escape sequence \\%c at index %zu", esc_c, esc_pos);
            return string();
        }
    }

    return dst;
}

// UTF-8 合法性校验 —— 全工程**唯一**实现, 解码统一走 JZUtf8Iterator::decode
// (以前 Windows 侧用 MultiByteToWideChar 校验、非 Windows 侧直接 return true,
//  两边口径不同; 现在同一个判定, 且不依赖任何平台 API)。
// 除"字节序列是否合法"外, 再剔掉: 过长编码(overlong)、UTF-16 代理项、超出 U+10FFFF。
static bool jz_utf8_validate(const std::string &s)
{
    size_t i = 0;
    while (i < s.size())
    {
        char32_t cp = 0;
        int len = 0;
        if (!JZUtf8Iterator::decode(s.data(), s.size(), i, cp, len))
            return false;   // 非法首字节 / 续字节 / 截断
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF) ||
            (len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000))
            return false;   // 过长编码 / 代理项 / 越界
        i += static_cast<size_t>(len);
    }
    return true;
}

#ifdef _WIN32

string str_local_to_utf8(const string &str)
{
    if (str.empty()) return "";

    // 1. 本地编码 -> UTF-16
    int wcs_len = MultiByteToWideChar(CP_ACP, 0, str.c_str(), -1, nullptr, 0);
    if (wcs_len <= 1) return ""; // 只有结尾的 \0

    wstring wstr(wcs_len - 1, L'\0');
    MultiByteToWideChar(CP_ACP, 0, str.c_str(), -1, &wstr[0], wcs_len);

    // 2. UTF-16 -> UTF-8
    int utf8_len = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (utf8_len <= 1) return "";

    string utf8_str(utf8_len - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1, &utf8_str[0], utf8_len, nullptr, nullptr);

    return utf8_str;
}

string str_utf8_to_local(const string& utf8_str) {
    if (utf8_str.empty())
        return "";

    int wcs_len = MultiByteToWideChar(CP_UTF8, 0, utf8_str.c_str(), -1, nullptr, 0);
    if (wcs_len <= 1)
        return "";

    wstring wstr(wcs_len - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8_str.c_str(), -1, &wstr[0], wcs_len);
    int local_len = WideCharToMultiByte(CP_ACP, 0, wstr.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (local_len <= 1)
        return "";

    string local_str(local_len - 1, '\0');
    WideCharToMultiByte(CP_ACP, 0, wstr.c_str(), -1, &local_str[0], local_len, nullptr, nullptr);
    return local_str;
}

bool str_is_utf8(const string& str)
{
    return jz_utf8_validate(str);
}

// UTF-8 -> 指定代码页(cp 用控制台自己的 CP, 而不是 CP_ACP —— 后者是系统 ANSI 代码页,
// 跟"stdout 到底连到控制台还是管道"无关, chcp 也改不动它)
static string utf8ToCodepage(const string& utf8, UINT cp)
{
    if (utf8.empty())
        return utf8;

    int wcsLen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (wcsLen <= 1)
        return utf8;

    wstring wstr(wcsLen - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &wstr[0], wcsLen);

    int len = WideCharToMultiByte(cp, 0, wstr.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1)
        return utf8;

    string out(len - 1, '\0');
    WideCharToMultiByte(cp, 0, wstr.c_str(), -1, &out[0], len, nullptr, nullptr);
    return out;
}

string str_utf8_to_console(const string& utf8)
{
    struct ConsoleState
    {
        bool isConsole;
        UINT cp;
    };

    // 状态**只探测一次**(第一次调用时): 句柄/控制台 CP 在一次进程生命周期内基本不变, 而
    // 这函数在日志高频路径上。⚠ 运行中途 chcp 换编码不会跟着变(要跟就得去掉 static)。
    static const ConsoleState st = []() -> ConsoleState
    {
        ConsoleState s;
        s.isConsole = false;
        s.cp = CP_UTF8;

        HANDLE h = ::GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD mode = 0;
        if (h != nullptr && h != INVALID_HANDLE_VALUE && ::GetConsoleMode(h, &mode))
        {
            s.isConsole = true;
            s.cp = ::GetConsoleOutputCP();
        }
        return s;
    }();

    if (!st.isConsole || st.cp == CP_UTF8 || st.cp == 0)
        return utf8;
    return utf8ToCodepage(utf8, st.cp);
}

string str_ensure_utf8(const string& str)
{
    if (str.empty() || str_is_utf8(str))
        return str;
    return str_local_to_utf8(str);
}

wstring str_to_wstr(const string& str)
{
    if (str.empty()) 
        return L"";
    
    int len = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, nullptr, 0);
    
    wstring wstr(len - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, &wstr[0], len);
    
    return wstr;
}

string wstr_to_str(const wstring &wstr)
{
    if (wstr.empty())
        return "";

    // 获取需要的字节长度，转 UTF-8
    int byteLen = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1, nullptr, 0, nullptr, nullptr);

    string str(byteLen - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1, &str[0], byteLen, nullptr, nullptr);

    return str;
}

#else
// 非 Windows 平台手写 UTF-8 <-> wstring 编解码，不依赖任何第三方库。
// wchar_t 宽度随平台/编译器而定：
//   - Linux / macOS（GCC、Clang）：wchar_t 为 32 位（UTF-32）
//   - ESP32（esp-idf / GCC xtensa）、Windows：wchar_t 为 16 位（UTF-16）
// 因此这里同时实现 UTF-32 与 UTF-16 两条路径，并在编译期按 sizeof(wchar_t) 分发。

// ---- 公共：UTF-8 解码为码点（uint32_t） ----
// 解码统一走 JZUtf8Iterator::decode, 这里保留对过长形式/越界的剔除
static bool jz_utf8_decode(const string& utf8, size_t& i, uint32_t& cp)
{
    char32_t c;
    int len;
    if (!JZUtf8Iterator::decode(utf8.data(), utf8.size(), i, c, len))
        return false;

    cp = static_cast<uint32_t>(c);

    // 剔除去重编码（过长的 UTF-8 形式）及越界
    if (cp > 0x10FFFF ||
        (len == 2 && cp < 0x80) ||
        (len == 3 && cp < 0x800) ||
        (len == 4 && cp < 0x10000)) {
        return false;
    }

    i += static_cast<size_t>(len);
    return true;
}

// ---- 公共：码点（uint32_t）编码为 UTF-8 ----
static void jz_utf8_encode(string& out, uint32_t cp)
{
    JZUtf8Iterator::encode(cp, out);
}

#if defined(__SIZEOF_WCHAR_T__) && (__SIZEOF_WCHAR_T__ == 4) || (defined(SIZEOF_WCHAR_T) && SIZEOF_WCHAR_T == 4) || (defined(_WCHAR_T_SIZE) && _WCHAR_T_SIZE == 4)

// ===== wchar_t 为 32 位（UTF-32）：Linux / macOS =====

static wstring jz_utf8_to_wide(const string& utf8)
{
    wstring out;
    out.reserve(utf8.size());

    size_t i = 0;
    uint32_t cp = 0;
    while (i < utf8.size()) {
        if (jz_utf8_decode(utf8, i, cp)) {
            out.push_back(static_cast<wchar_t>(cp));
        } else {
            // 跳过非法字节，输出替换字符
            ++i;
            out.push_back(static_cast<wchar_t>(0xFFFD));
        }
    }
    return out;
}

static string jz_wide_to_utf8(const wstring& wstr)
{
    string out;
    out.reserve(wstr.size());
    for (wchar_t wc : wstr) {
        uint32_t cp = static_cast<uint32_t>(wc);
        // UTF-32 下代理项区间非法
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            jz_utf8_encode(out, 0xFFFD);
            continue;
        }
        jz_utf8_encode(out, cp);
    }
    return out;
}

#else

// ===== wchar_t 为 16 位（UTF-16）：ESP32 / Windows（非 Windows 分支） =====

static wstring jz_utf8_to_wide(const string& utf8)
{
    wstring out;
    out.reserve(utf8.size());

    size_t i = 0;
    uint32_t cp = 0;
    while (i < utf8.size()) {
        if (!jz_utf8_decode(utf8, i, cp)) {
            ++i;
            out.push_back(static_cast<wchar_t>(0xFFFD));
            continue;
        }
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<wchar_t>(cp));
        } else {
            // 辅助平面：编码为代理项对（surrogate pair）
            cp -= 0x10000;
            out.push_back(static_cast<wchar_t>(0xD800 | (cp >> 10)));
            out.push_back(static_cast<wchar_t>(0xDC00 | (cp & 0x3FF)));
        }
    }
    return out;
}

static string jz_wide_to_utf8(const wstring& wstr)
{
    string out;
    out.reserve(wstr.size());

    size_t i = 0;
    const size_t n = wstr.size();
    while (i < n) {
        uint32_t c = static_cast<uint16_t>(wstr[i]);
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n) {
            uint32_t lo = static_cast<uint16_t>(wstr[i + 1]);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                uint32_t cp = 0x10000 + (((c - 0xD800) << 10) | (lo - 0xDC00));
                jz_utf8_encode(out, cp);
                i += 2;
                continue;
            }
        }
        if (c >= 0xD800 && c <= 0xDFFF) {
            // 孤立代理项，按替换字符处理
            jz_utf8_encode(out, 0xFFFD);
            ++i;
            continue;
        }
        jz_utf8_encode(out, c);
        ++i;
    }
    return out;
}

#endif

wstring str_to_wstr(const string& utf8)
{
    if (utf8.empty())
        return L"";
    return jz_utf8_to_wide(utf8);
}

string wstr_to_str(const wstring& wstr)
{
    if (wstr.empty())
        return "";
    return jz_wide_to_utf8(wstr);
}

// 非 Windows 环境下，本地编码即 UTF-8，二者等价（直接透传）。
// 框架在 Linux 下以 UTF-8 处理文件名/文本，故无需转换。
string str_local_to_utf8(const string &str)
{
    return str;
}

string str_utf8_to_local(const string& utf8_str)
{
    return utf8_str;
}

bool str_is_utf8(const string& str)
{
    return jz_utf8_validate(str);
}

string str_utf8_to_console(const string& utf8)
{
    // 非 Windows 下没有"控制台输出代码页"这回事: 终端本身就是 UTF-8,
    // 原样透传即可(与 str_local_to_utf8 / str_utf8_to_local 同一口径)。
    return utf8;
}

string str_ensure_utf8(const string& str)
{
    return str;
}

#endif