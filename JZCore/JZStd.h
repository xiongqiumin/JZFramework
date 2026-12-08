#ifndef STD_HELPER_H_
#define STD_HELPER_H_


#include <algorithm>
#include <string>
#include <vector>
#include <map>
#include <assert.h>
#include "JZGlobal.h"

//std::string
// ⚠ 这一批是**自由函数**: 动态库模式下必须逐个带 JZFRAMEWORK_API(dllexport/dllimport),
//   否则任何 exe 直接调它们就 LNK2019(类可以借类级导出, 自由函数没有这层保护)。
//   全是 JZCore 里实现、被各模块/宿主共用的字符串工具, 导出面就是这一屏。
JZFRAMEWORK_API std::string str_asprintf(const char *fmt, ...);
JZFRAMEWORK_API std::string str_vasprintf(const char *fmt, va_list ap);

JZFRAMEWORK_API bool str_startsWith(const std::string &str, const std::string &prefix, bool caseSensitive = true);
JZFRAMEWORK_API bool str_endsWith(const std::string &str, const std::string &suffix, bool caseSensitive = true);
JZFRAMEWORK_API bool str_contains(const std::string &str, const std::string &substr, bool caseSensitive = true);
JZFRAMEWORK_API bool str_matchWildcard(const std::string &str, const std::string &pattern, bool caseSensitive = false);

JZFRAMEWORK_API void str_chop(std::string &str, int n);
JZFRAMEWORK_API std::string str_mid(const std::string &str, size_t pos, int len = -1);
JZFRAMEWORK_API std::string str_left(const std::string& s, size_t n);
JZFRAMEWORK_API std::string str_right(const std::string& s, size_t n);
JZFRAMEWORK_API void str_replace(std::string &str, const std::string &oldstr, const std::string &newstr);
JZFRAMEWORK_API void str_remove(std::string &str, const std::string &substr);
JZFRAMEWORK_API void str_prepend(std::string& src, const std::string& prefix);
JZFRAMEWORK_API void str_append(std::string& str, const std::string& other);
JZFRAMEWORK_API std::string str_toLower(const std::string &str);
JZFRAMEWORK_API std::string str_toUpper(const std::string &str);
JZFRAMEWORK_API std::string str_trimmed(const std::string &str);
// 按字节上限截断, 但只切在 UTF-8 字符边界上: 直接把 string resize(maxBytes)
// 可能切出半个汉字(留下非法字节, 传给 json/模型/终端都是乱码), 这里会退回到上一个完整字符。
// maxBytes 是**字节**数不是字数: 中文 1 字 3 字节, 想限 "2000 字" 就传 6000。
JZFRAMEWORK_API std::string str_utf8_truncate(const std::string &str, size_t maxBytes);
JZFRAMEWORK_API std::string str_simplified(const std::string &str);
JZFRAMEWORK_API int str_indexOf(const std::string &str, const std::string &substr, int pos = 0, bool caseSensitive = true);
JZFRAMEWORK_API int str_lastIndexOf(const std::string &str, const std::string &substr, int pos = -1, bool caseSensitive = true);
JZFRAMEWORK_API std::vector<std::string> str_split(const std::string &str, const std::string &sep, JZ::SplitBehavior behavior = JZ::KeepEmptyParts);
JZFRAMEWORK_API std::string str_join(const std::vector<std::string> &str_list, const std::string &sep);

// ==================== 数值字符串解析 ====================
// 统一约定(五个函数一致):
//   · 先去掉首尾空白再解析(" 12 " 与 "12" 等价)
//   · 必须整串都是数字("12abc" / "12 " 后面的东西 / 中间夹字符 -> 失败)
//   · 溢出/超出目标类型范围 -> 失败(ok=false, 返回 0); 无符号类型不接受负号
//   · 空串/全空白/认不出 -> 失败; ok 仅在成功时置 true (失败返回 0 无法区分 "0", 要看 ok)
//   · 不识别 "inf"/"nan" (str_toDouble 会当成失败)
JZFRAMEWORK_API int str_toInt(const std::string& str, bool* ok = nullptr,int base = 10);
JZFRAMEWORK_API unsigned int str_toUInt(const std::string& str, bool* ok = nullptr, int base = 10);
JZFRAMEWORK_API int64_t str_toInt64(const std::string& str, bool* ok = nullptr, int base = 10);
JZFRAMEWORK_API uint64_t str_toUInt64(const std::string& str, bool* ok = nullptr, int base = 10);
JZFRAMEWORK_API double str_toDouble(const std::string& str, bool* ok = nullptr);

JZFRAMEWORK_API std::string str_local_to_utf8(const std::string& local);
JZFRAMEWORK_API std::string str_utf8_to_local(const std::string& local);
// UTF-8 -> 控制台能正确显示的字节(与 JZLog 打印日志用的是同一条规则):
//   · stdout 是真控制台 ⇒ 转成控制台的**输出代码页**(GetConsoleOutputCP; 中文 Windows 通常是 936/GBK)
//   · stdout 被重定向/接管道(`>`、python 抓日志、mintty/Git-Bash) ⇒ 原样 UTF-8(接收方按 UTF-8 解)
//   · 没有控制台(GUI 程序没 AttachConsole) ⇒ 原样
// ⚠ 自己往控制台 printf 中文时**必须**用它包一层: 源码字面量是 UTF-8(见 CMake 的
//   /source-charset:utf-8), 直接 printf 到 GBK 控制台就是"缃戠粶"这种乱码。
//   注意与 str_utf8_to_local 不是一回事(那个固定转 CP_ACP, 是给 JZFile/JZDir 的 ANSI 文件 API 用的)。
JZFRAMEWORK_API std::string str_utf8_to_console(const std::string& utf8);
// 这段字节是不是合法 UTF-8(空串算合法)
JZFRAMEWORK_API bool str_is_utf8(const std::string& str);
// 保证是 UTF-8: 已经是合法 UTF-8 就原样返回, 否则按本地编码转。
// 用在**命令行参数**上: 传统 GBK 控制台给的是本地编码字节(要转), 而 PowerShell 7 /
// UTF-8 控制台直接把 UTF-8 字节塞进 argv(再按本地编码转会变成乱码 —— 中文参数尤其明显)。
JZFRAMEWORK_API std::string str_ensure_utf8(const std::string& str);
JZFRAMEWORK_API std::wstring str_to_wstr(const std::string& str);
JZFRAMEWORK_API std::string wstr_to_str(const std::wstring& str);

// C 风格转义: \n \t \" \\ \a \b \f \v, 其余不可打印字节写成 \xNN
JZFRAMEWORK_API std::string str_escape(const std::string& src);
// 反解 str_escape 的输出, 额外认 \ddd(八进制) / \xN.. / \uXXXX / \UXXXXXXXX。
// ⚠ 任何语法错误(孤立反斜杠 / 八进制或 \x 越界 / \u \U 位数不够 / 不认识的转义)
//   都会 jzWarning 并**返回空串**, 不做"保留原文继续跑"的部分还原 —— 空串即整串非法。
JZFRAMEWORK_API std::string str_unescape(const std::string& src);

//vector
template<typename T>
int vec_indexOf(const std::vector<T>& vec, const T& value)
{
    auto it = std::find(vec.begin(), vec.end(), value);
    if (it == vec.end())
        return -1;

    return (int)(it - vec.begin());
}

template<typename T>
void vec_popFront(std::vector<T>& vec)
{
    vec.erase(vec.begin() + 0);
}

template<typename T>
void vec_removeAt(std::vector<T>& vec, int index)
{    
    vec.erase(vec.begin() + index);
}

template<typename T>
void vec_removeOne(std::vector<T>& vec, const T& value)
{
    auto it = std::find(vec.begin(), vec.end(), value);
    if (it != vec.end())
        vec.erase(it);
}

template<typename T>
void vec_removeAll(std::vector<T>& vec, const T& value)
{
    auto last = std::remove(vec.begin(), vec.end(), value);
    vec.erase(last, vec.end());
}

template<typename T>
void vec_append(std::vector<T>& dst, const std::vector<T>& src)
{
    dst.insert(dst.end(), src.begin(), src.end());
}

template<typename T>
std::vector<T> vec_mid(const std::vector<T>& vec, int start, int count = -1)
{
    if(count == 0)
        return std::vector<T>();

    int n = static_cast<int>(vec.size());
    JZ_ASSERT(start >= 0 && start < n && (count >= 0 || count == -1));

    // 计算结束位置
    int end;
    if (count < 0)
        end = n;
    else
        end = start + count;

    if (end > n) 
        end = n;

    return std::vector<T>(vec.begin() + start, vec.begin() + end);
}

template<typename T>
bool vec_contains(const std::vector<T>& vec, const T& value)
{
    return vec_indexOf(vec,value) != -1;
}

//map
template<typename K, typename V>
void map_insert(std::map<K, V>& map, const K& key, const V& value)
{
    auto it = map.find(key);
    JZ_ASSERT(it == map.end());
    map[key] = value;
}

template<typename K, typename V>
void map_remove(std::map<K, V>& map, const K& key)
{
    auto it = map.find(key);
    if(it != map.end())
        map.erase(it);
}

template<typename K, typename V>
bool map_contains(const std::map<K, V>& map, const K& key)
{
    return map.find(key) != map.end();
}

template<typename K, typename V>
V map_value(const std::map<K, V>& map, const K& key, const V& defaultValue = V())
{
    auto it = map.find(key);
    if (it != map.end())
        return it->second;
    else
        return defaultValue;
}

template<typename K, typename V>
std::vector<V> map_values(const std::map<K, V>& map)
{
    std::vector<V> list;
    for (const auto& pair : map)
    {
        list.push_back(pair.second);
    }
    return list;
}

// 获取值对应的第一个键（不存在返回默认键）
template<typename K, typename V>
K map_key(const std::map<K, V>& map, const V& value, const K& defaultKey = K())
{
    for (const auto& pair : map)
    {
        if (pair.second == value)
            return pair.first;
    }
    return defaultKey;
}

template <typename K, typename V>
std::vector<K> map_keys(const std::map<K, V>& map)
{
    std::vector<K> list;
    for (const auto& pair : map)
    {
        list.push_back(pair.first);
    }
    return list;
}

template <typename T>
inline void jzDeleteAll(std::vector<T> &c)
{
    auto begin = c.begin();
    auto end = c.end();
    while (begin != end) {
        delete *begin;
        ++begin;
    }
}

template <typename K, typename V>
inline void jzDeleteAll(std::map<K, V> &c)
{
    auto begin = c.begin();
    auto end = c.end();
    while (begin != end) {
        delete begin->second;
        ++begin;
    }
}

#endif // !
