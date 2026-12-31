#include "JZTest.h"
#include "JZCommandLineParser.h"
#include "JZStd.h"
#include "JZRegExp.h"
#ifdef JZ_HAVE_REGEXP_U8
#include "JZRegExpU8.h"   // build/regex_bench/JZRegExpU8/ (实验产物, 可选)
#endif
#include "JZByteArray.h"
#include "JZByteArrayView.h"
#include "JZElapsedTimer.h"
#include "JZApplication.h"
#include "JZTimer.h"
#include "JZObject.h"
#include "JZThread.h"
#include "test_thread.h"
#include "test_sender_repro.h"
#include "test_mutexpointer.h"
#include "test_rwlock.h"

void test_JZProcess(JZTest* test);
void test_JZDateTime(JZTest* test);
#include <cstdio>
#include <cstring>
#include "JZDebug.h"
#include "JZOptional.h"
#include "JZResult.h"
#include "math.h"
#include "JZDataStream.h"
#include <vector>

bool jzstd_str_basic()
{
    JZ_TEST_TRUE(str_startsWith("hello world", "hello"));
    JZ_TEST_TRUE(str_endsWith("hello world", "world"));
    JZ_TEST_TRUE(str_contains("hello world", "lo"));
    JZ_TEST_FALSE(str_startsWith("hello", "world"));
    return true;
}

bool jzstd_str_case_insensitive()
{
    JZ_TEST_TRUE(str_startsWith("Hello World", "hello", false));
    JZ_TEST_TRUE(str_endsWith("Hello World", "WORLD", false));
    JZ_TEST_TRUE(str_contains("Hello World", "wo", false));
    return true;
}

bool jzstd_str_match_wildcard()
{
    JZ_TEST_TRUE(str_matchWildcard("jsapi_core_fs", "jsapi_*"));
    JZ_TEST_TRUE(str_matchWildcard("abc", "a?c"));
    JZ_TEST_TRUE(str_matchWildcard("net_http", "net_http"));
    JZ_TEST_TRUE(str_matchWildcard("", "*"));
    JZ_TEST_FALSE(str_matchWildcard("abc", "a.c"));   // '.' 不是通配符
    JZ_TEST_FALSE(str_matchWildcard("jsapi_core", "jsapi_"));
    JZ_TEST_TRUE(str_matchWildcard("AbC", "a*c", false));
    JZ_TEST_FALSE(str_matchWildcard("AbC", "a*c", true));
    JZ_TEST_TRUE(str_matchWildcard("中文测试", "中文?试"));  // ? 按码点匹配
    return true;
}

bool jzstd_str_convert()
{
    JZ_TEST_EQ(str_toLower("HELLO"), "hello");
    JZ_TEST_EQ(str_toUpper("hello"), "HELLO");
    JZ_TEST_EQ(str_trimmed("  hello  "), "hello");
    return true;
}

bool jzstd_str_split_join()
{
    auto parts = str_split("a,b,c", ",");
    JZ_TEST_EQ(parts.size(), 3u);
    JZ_TEST_EQ(parts[0], "a");
    JZ_TEST_EQ(parts[1], "b");
    JZ_TEST_EQ(parts[2], "c");

    JZ_TEST_EQ(str_join(parts, "-"), "a-b-c");
    return true;
}

bool jzstd_str_index()
{
    JZ_TEST_EQ(str_indexOf("hello world", "world"), 6);
    JZ_TEST_EQ(str_indexOf("hello world", "xyz"), -1);
    JZ_TEST_EQ(str_lastIndexOf("ababa", "aba"), 2);
    return true;
}

bool jzstd_str_convert_numeric()
{
    bool ok = false;
    JZ_TEST_EQ(str_toInt("123", &ok), 123);
    JZ_TEST_TRUE(ok);
    JZ_TEST_EQ(str_toDouble("3.14", &ok), 3.14);
    JZ_TEST_TRUE(ok);
    return true;
}

bool jzstd_vec_basic()
{
    std::vector<int> vec = {1, 2, 3, 4, 5};
    JZ_TEST_EQ(vec_indexOf(vec, 3), 2);
    JZ_TEST_EQ(vec_indexOf(vec, 10), -1);
    JZ_TEST_TRUE(vec_contains(vec, 4));
    JZ_TEST_FALSE(vec_contains(vec, 6));
    return true;
}

bool jzstd_vec_modify()
{
    std::vector<int> vec = {1, 2, 3};
    vec_removeAt(vec, 1);
    JZ_TEST_EQ(vec.size(), 2u);
    JZ_TEST_EQ(vec[0], 1);
    JZ_TEST_EQ(vec[1], 3);
    return true;
}

bool jzstd_map_basic()
{
    std::map<std::string, int> m;
    m["key1"] = 1;
    m["key2"] = 2;
    JZ_TEST_TRUE(map_contains(m, std::string("key1")));
    JZ_TEST_FALSE(map_contains(m, std::string("key3")));
    JZ_TEST_EQ(map_value(m, std::string("key2"), 0), 2);
    JZ_TEST_EQ(map_value(m, std::string("key3"), 0), 0);
    return true;
}

bool jzstd_str_chop()
{
    std::string s = "hello";
    str_chop(s, 2);
    JZ_TEST_EQ(s, "hel");
    return true;
}

bool jzstd_str_mid_left_right()
{
    std::string s = "abcdef";
    JZ_TEST_EQ(str_mid(s, 2, 3), "cde");
    JZ_TEST_EQ(str_mid(s, 2), "cdef");
    JZ_TEST_EQ(str_left(s, 3), "abc");
    JZ_TEST_EQ(str_right(s, 3), "def");
    return true;
}

bool jzstd_str_replace_remove()
{
    std::string s = "hello world";
    str_replace(s, "world", "universe");
    JZ_TEST_EQ(s, "hello universe");

    std::string s2 = "abcabc";
    str_remove(s2, "abc");
    JZ_TEST_EQ(s2, "");
    return true;
}

bool jzstd_str_prepend_append()
{
    std::string s = "world";
    str_prepend(s, "hello ");
    JZ_TEST_EQ(s, "hello world");

    str_append(s, "!");
    JZ_TEST_EQ(s, "hello world!");
    return true;
}

bool jzstd_str_simplified()
{
    std::string s = "  hello   world  ";
    JZ_TEST_EQ(str_simplified(s), "hello world");
    return true;
}

bool jzstd_str_asprintf()
{
    std::string s = str_asprintf("%s %d", "hello", 123);
    JZ_TEST_EQ(s, "hello 123");
    return true;
}

bool jzstd_str_index_case_insensitive()
{
    JZ_TEST_EQ(str_indexOf("Hello World", "world", 0, false), 6);
    JZ_TEST_EQ(str_lastIndexOf("AbcABC", "abc", -1, false), 3);
    return true;
}

bool jzstd_str_convert_numeric_base()
{
    bool ok = false;
    JZ_TEST_EQ(str_toInt("1010", &ok, 2), 10);
    JZ_TEST_TRUE(ok);
    JZ_TEST_EQ(str_toInt("FF", &ok, 16), 255);
    JZ_TEST_TRUE(ok);
    return true;
}

bool jzstd_str_encoding_convert()
{
    std::string utf8 = str_local_to_utf8("test一下中文test");
    std::string local = str_utf8_to_local(utf8);
    JZ_TEST_EQ(local, "test一下中文test");

    std::wstring wstr = str_to_wstr("test一下中文test");
    std::string str = wstr_to_str(wstr);
    JZ_TEST_EQ(str, "test一下中文test");
    return true;
}

bool jzstd_vec_pop_front()
{
    std::vector<int> vec = {1, 2, 3};
    vec_popFront(vec);
    JZ_TEST_EQ(vec.size(), 2u);
    JZ_TEST_EQ(vec[0], 2);
    JZ_TEST_EQ(vec[1], 3);
    return true;
}

bool jzstd_vec_remove_one_all()
{
    std::vector<int> vec = {1, 2, 2, 3, 2};
    vec_removeOne(vec, 2);
    JZ_TEST_EQ(vec.size(), 4u);
    JZ_TEST_EQ(vec[0], 1);
    JZ_TEST_EQ(vec[1], 2);

    std::vector<int> vec2 = {1, 2, 2, 3, 2};
    vec_removeAll(vec2, 2);
    JZ_TEST_EQ(vec2.size(), 2u);
    JZ_TEST_EQ(vec2[0], 1);
    JZ_TEST_EQ(vec2[1], 3);
    return true;
}

bool jzstd_vec_append_mid()
{
    std::vector<int> dst = {1, 2};
    std::vector<int> src = {3, 4, 5};
    vec_append(dst, src);
    JZ_TEST_EQ(dst.size(), 5u);
    JZ_TEST_EQ(dst[4], 5);

    std::vector<int> vec = {1, 2, 3, 4, 5};
    std::vector<int> mid = vec_mid(vec, 1, 3);
    JZ_TEST_EQ(mid.size(), 3u);
    JZ_TEST_EQ(mid[0], 2);
    JZ_TEST_EQ(mid[1], 3);
    JZ_TEST_EQ(mid[2], 4);
    return true;
}

bool jzstd_map_insert_remove()
{
    std::map<std::string, int> m;
    map_insert(m, std::string("key1"), 1);
    JZ_TEST_TRUE(map_contains(m, std::string("key1")));

    map_remove(m, std::string("key1"));
    JZ_TEST_FALSE(map_contains(m, std::string("key1")));
    return true;
}

bool jzstd_map_keys_key()
{
    std::map<std::string, int> m;
    m["a"] = 1;
    m["b"] = 2;
    m["c"] = 3;

    auto keys = map_keys(m);
    JZ_TEST_EQ(keys.size(), 3u);
    JZ_TEST_TRUE(map_contains(m, keys[0]));

    JZ_TEST_EQ(map_key(m, 2, std::string("")), std::string("b"));
    JZ_TEST_EQ(map_key(m, 100, std::string("default")), std::string("default"));
    return true;
}

bool jzstd_jz_delete_all()
{
    std::vector<int*> vec;
    vec.push_back(new int(1));
    vec.push_back(new int(2));
    JZ_TEST_EQ(vec.size(), 2u);
    jzDeleteAll(vec);

    std::map<int, int*> m;
    m[1] = new int(10);
    m[2] = new int(20);
    JZ_TEST_EQ(m.size(), 2u);
    jzDeleteAll(m);
    return true;
}

// ---- JZRegExp: 对外全部 UTF-8, 结果坐标是字节下标 ----

bool jzregexp_ascii()
{
    JZRegExp re("(\\w+)@(\\w+)");
    JZ_TEST_TRUE(re.isValid());
    JZ_TEST_TRUE(re.test("mail: user@host"));
    JZ_TEST_FALSE(re.test("no at sign"));

    const std::string subject = "mail: user@host";
    JZRegExpMatch m = re.exec(subject);
    JZ_TEST_TRUE(m.matched);
    // "user@host" 从字节 6 开始, 长 9
    JZ_TEST_EQ(m.start, 6);
    JZ_TEST_EQ(m.end, 15);
    JZ_TEST_EQ(m.captured(subject), "user@host");
    JZ_TEST_EQ(m.captured(subject, 1), "user");
    JZ_TEST_EQ(m.captured(subject, 2), "host");
    return true;
}

bool jzregexp_utf8_offsets()
{
    // 中文: 每个字 3 字节, 结果必须是字节下标 (能直接 substr), 不是码点下标
    const std::string subject = "零一二三";
    JZRegExp re("二");
    JZRegExpMatch m = re.exec(subject);
    JZ_TEST_TRUE(m.matched);
    JZ_TEST_EQ(m.start, 6);          // "二" 是第 3 个字 -> 字节 6
    JZ_TEST_EQ(m.end, 9);
    JZ_TEST_EQ(m.captured(subject), "二");
    JZ_TEST_EQ(subject.substr(m.start, m.end - m.start), "二");

    // exec 的 startIndex 也是字节下标: 从"一"之后开始找不到"一"
    JZ_TEST_FALSE(JZRegExp("一").exec(subject, 6).matched);
    JZ_TEST_TRUE(JZRegExp("三").exec(subject, 6).matched);
    return true;
}

bool jzregexp_ignorecase_dotall()
{
    JZ_TEST_TRUE(JZRegExp("hello", JZRegExp::IgnoreCase).test("HELLO"));
    JZ_TEST_FALSE(JZRegExp("hello").test("HELLO"));
    JZ_TEST_TRUE(JZRegExp("a.b", JZRegExp::DotAll).test("a\nb"));
    JZ_TEST_FALSE(JZRegExp("a.b").test("a\nb"));
    return true;
}

bool jzregexp_invalid_utf8()
{
    // 非法 UTF-8 字节按 U+FFFD 兜底: 整串绝不能变成空串(否则 GBK/二进制行永不匹配)
    std::string bad = "ab";
    bad.push_back(static_cast<char>(0xFF));
    bad += "cd";
    JZ_TEST_TRUE(JZRegExp("cd").test(bad));
    JZ_TEST_TRUE(JZRegExp("ab").test(bad));

    // 截断的多字节序列也不能吃掉后面的内容
    std::string truncated = "x";
    truncated.push_back(static_cast<char>(0xE4));   // UTF-8 首字节, 后面缺两个续字节
    truncated += "yz";
    JZ_TEST_TRUE(JZRegExp("yz").test(truncated));
    return true;
}

bool jzregexp_invalid_pattern()
{
    JZRegExp re("(");
    JZ_TEST_FALSE(re.isValid());
    JZ_TEST_FALSE(re.errorString().empty());
    JZ_TEST_FALSE(re.test("anything"));

    // 空 pattern 合法: 匹配任何串(含空串)
    JZRegExp empty("");
    JZ_TEST_TRUE(empty.isValid());
    JZ_TEST_TRUE(empty.test(""));
    return true;
}

// 引擎是 u8 缓冲 (UTF-8 字节) 但**按码点**匹配: 一个汉字算一个字符
bool jzregexp_utf8_codepoint()
{
    const std::string zh = "零一二";      // 9 字节 / 3 码点

    // dot 吃一个码点 (3 字节), 不是 1 个字节
    JZ_TEST_TRUE(JZRegExp("^零.$").test("零一"));
    JZ_TEST_FALSE(JZRegExp("^零.$").test("零一二"));

    // 捕获组给的是字节下标 (能直接 substr)
    JZRegExp cap("(.)(.)(.)");
    JZRegExpMatch m = cap.exec(zh);
    JZ_TEST_TRUE(m.matched);
    JZ_TEST_EQ(m.start, 0);
    JZ_TEST_EQ(m.end, 9);
    JZ_TEST_EQ(m.captured(zh, 1), "零");
    JZ_TEST_EQ(m.captured(zh, 2), "一");
    JZ_TEST_EQ(m.captured(zh, 3), "二");

    // 字符类范围 (unicode 模式)
    JZ_TEST_TRUE(JZRegExp("^[\\u4e00-\\u9fff]+$", JZRegExp::Unicode).test(zh));
    JZ_TEST_FALSE(JZRegExp("^[\\u4e00-\\u9fff]+$", JZRegExp::Unicode).test("abc"));

    // \u 转义
    JZ_TEST_TRUE(JZRegExp("\\u4e2d", JZRegExp::Unicode).test("中"));
    return true;
}

// 反向引用 (\1) —— u32 老实现里 cptr1 的指针算术是错的, 这里锁住
bool jzregexp_backreference()
{
    JZRegExp re("(\\w+) \\1");
    JZ_TEST_TRUE(re.isValid());
    JZ_TEST_TRUE(re.test("foo foo"));
    JZ_TEST_TRUE(re.test("aa aa"));
    JZ_TEST_FALSE(re.test("foo bar"));
    return true;
}

// \p{...} 需要 libunicode 的属性表 (这个移植版没带): 必须编译失败,
// 不能像空实现那样让解析器原地打转/越界崩溃
bool jzregexp_unicode_property_unsupported()
{
    JZRegExp re("\\p{L}+", JZRegExp::Unicode);
    JZ_TEST_FALSE(re.isValid());
    JZ_TEST_FALSE(re.errorString().empty());
    return true;
}

#ifdef JZ_HAVE_REGEXP_U8
// ============================================================================
// JZRegExpU8: 与上面同一套用例, 但引擎按 **u8**(一个字节 = 一个字符)工作。
//
// 大部分行为与 JZRegExp 一致(ASCII 语义、ignorecase、dotall、字节下标、
// 反向引用、编译错误), 差别集中在"多字节字符"那几条 —— 下面每条都注明
// u8 口径下的结果, 别照抄 JZRegExp 的期望就完事。
// ============================================================================

bool jzregexp_u8_ascii()
{
    JZRegExpU8 re("(\\w+)@(\\w+)");
    JZ_TEST_TRUE(re.isValid());
    JZ_TEST_TRUE(re.test("mail: user@host"));
    JZ_TEST_FALSE(re.test("no at sign"));

    const std::string subject = "mail: user@host";
    JZRegExpMatchU8 m = re.exec(subject);
    JZ_TEST_TRUE(m.matched);
    // "user@host" 从字节 6 开始, 长 9 —— 与 JZRegExp 一样是字节下标
    JZ_TEST_EQ(m.start, 6);
    JZ_TEST_EQ(m.end, 15);
    JZ_TEST_EQ(m.captured(subject), "user@host");
    JZ_TEST_EQ(m.captured(subject, 1), "user");
    JZ_TEST_EQ(m.captured(subject, 2), "host");
    return true;
}

bool jzregexp_u8_start_index()
{
    // startIndex 是字节下标, 直接传给引擎 —— u8 版省掉了 JZRegExp 那层
    // "码点下标 <-> 字节下标"换算(这正是它更快的原因)。
    const std::string subject = "xxabcyy";
    JZRegExpU8 re("\\w+");
    JZRegExpMatchU8 m = re.exec(subject, 2);
    JZ_TEST_TRUE(m.matched);
    JZ_TEST_EQ(m.start, 2);
    JZ_TEST_EQ(m.end, 7);     // \w+ 贪吃到串尾

    // 越界的 startIndex 被夹到 [0, size]
    JZ_TEST_FALSE(JZRegExpU8("\\w+").exec(subject, 99).matched);
    JZ_TEST_TRUE(JZRegExpU8("\\w+").exec(subject, -5).matched);
    return true;
}

bool jzregexp_u8_ignorecase_dotall()
{
    JZ_TEST_TRUE(JZRegExpU8("hello", JZRegExpU8::IgnoreCase).test("HELLO"));
    JZ_TEST_FALSE(JZRegExpU8("hello").test("HELLO"));
    JZ_TEST_TRUE(JZRegExpU8("a.b", JZRegExpU8::DotAll).test("a\nb"));
    JZ_TEST_FALSE(JZRegExpU8("a.b").test("a\nb"));
    // 字符类里的 ignorecase 在**编译期**折叠成 char_i/range_i
    JZ_TEST_TRUE(JZRegExpU8("[a-c]+", JZRegExpU8::IgnoreCase).test("ABC"));
    JZ_TEST_TRUE(JZRegExpU8("[A-C]+", JZRegExpU8::IgnoreCase).test("abc"));
    return true;
}

bool jzregexp_u8_invalid_pattern()
{
    JZRegExpU8 re("(");
    JZ_TEST_FALSE(re.isValid());
    JZ_TEST_FALSE(re.errorString().empty());
    JZ_TEST_FALSE(re.test("anything"));
    JZ_TEST_EQ(re.captureCount(), 0);

    // 空 pattern 合法: 匹配任何串(含空串)
    JZRegExpU8 empty("");
    JZ_TEST_TRUE(empty.isValid());
    JZ_TEST_TRUE(empty.test(""));
    return true;
}

// ⚠ u8 口径的核心差异: . 与 \w 都只看**字节**, 不认多字号码点。
// 这三条与 JZRegExp 的 utf8_codepoint 用例结果不同, 是刻意的。
bool jzregexp_u8_byte_semantics()
{
    const std::string zh = "零一二";      // 9 字节 / 3 码点
    JZRegExpU8 re;
    bool r;

#define U8_T(name, pat, input, expect)                              \
    do {                                                            \
        printf("  .. %s\n", name); fflush(stdout);                  \
        re.compile(pat, 0);                                         \
        r = re.test(input);                                         \
        JZ_TEST_EQ(r, (expect));                                    \
    } while (0)

    // dot 吃 1 个**字节**: "^零.$" 在 "零一"(6 字节)上 = 3 + 1 字节,
    // 剩下 2 字节没被吃掉 -> $ 不成立 -> 不匹配。"^.{6}$"(整串字节数)才匹配。
    U8_T("dot-byte ^零.$", "^零.$", "零一", false);
    U8_T("dot-byte ^.{6}$", "^.{6}$", "零一", true);
    U8_T("dot-byte ^.{9}$", "^.{9}$", "零一二", true);
    U8_T("dot-byte ^.{3}$", "^.{3}$", "零一二", false);

    // ⚠ 模式里的**多字节字面量**在 u8 口径下匹配不上: get_class_atom 遇到
    //   c >= 0x80 会 utf8_decode_len 解成**一个码点**并编成 char16, 而输入
    //   缓冲按字节比 —— 3 字节的码点永远等不上 1 个字节。这是 u8 口径的
    //   固有结果(JZRegExp 的 char32_t 缓冲没这个问题)。要匹配多字节字符就
    //   用 .{n} 数字节, 或改用 JZRegExp。
    U8_T("literal 零", "零", "零一二", false);
    U8_T("literal ^零一二$", "^零一二$", "零一二", false);
    U8_T("literal \\xe9..", "\xe9\x9b\xb6", zh, false);

    // \w 不认 >= 0x80 的字节
    U8_T("w-utf8", "\\w", zh, false);
    U8_T("w-ascii", "\\w", "a", true);
    U8_T("w-underscore", "\\w", "_", true);

#undef U8_T
    return true;
}

bool jzregexp_u8_backreference()
{
    JZRegExpU8 re("(\\w+) \\1");
    JZ_TEST_TRUE(re.isValid());
    JZ_TEST_TRUE(re.test("foo foo"));
    JZ_TEST_TRUE(re.test("aa aa"));
    JZ_TEST_FALSE(re.test("foo bar"));
    return true;
}

bool jzregexp_u8_lookaround()
{
    JZ_TEST_TRUE(JZRegExpU8("a(?=b)").test("ab"));
    JZ_TEST_FALSE(JZRegExpU8("a(?=b)").test("ac"));
    JZ_TEST_TRUE(JZRegExpU8("a(?!b)").test("ac"));
    JZ_TEST_TRUE(JZRegExpU8("(?<=a)b").test("ab"));
    JZ_TEST_TRUE(JZRegExpU8("(?<!a)b").test("cb"));
    return true;
}

bool jzregexp_u8_named_group()
{
    JZRegExpU8 re("(?<word>\\w+)");
    JZ_TEST_TRUE(re.isValid());
    JZ_TEST_EQ(re.groupName(1), "word");
    JZ_TEST_EQ(re.groupName(2), std::string());   // 没有第 2 个命名组

    JZRegExpMatchU8 m = re.exec("abc");
    JZ_TEST_TRUE(m.matched);
    JZ_TEST_EQ(m.captured("abc", 1), "abc");
    return true;
}

bool jzregexp_u8_invalid_utf8()
{
    // 非法 UTF-8 字节在 u8 口径下**就是普通字节**, 不需要 U+FFFD 兜底:
    // 这正是它比 JZRegExp 简单的地方(那边要建码点表 + 兜底)。
    std::string bad = "ab";
    bad.push_back(static_cast<char>(0xFF));
    bad += "cd";
    JZ_TEST_TRUE(JZRegExpU8("cd").test(bad));
    JZ_TEST_TRUE(JZRegExpU8("ab").test(bad));

    // 截断的多字节序列也不吃后面的内容
    std::string truncated = "x";
    truncated.push_back(static_cast<char>(0xE4));
    truncated += "yz";
    JZ_TEST_TRUE(JZRegExpU8("yz").test(truncated));
    return true;
}

bool jzregexp_u8_backtrack_stress()
{
    // (a+)+b 在 "aaaaaaaaab" 上是经典回溯炸弹 —— 必须能跑完不爆栈。
    JZRegExpU8 re("(a+)+b");
    JZ_TEST_TRUE(re.isValid());
    JZ_TEST_TRUE(re.test("aaaaaaaaab"));
    JZ_TEST_FALSE(re.test("aaaaaaaaa"));

    // 死循环守卫: lre_check_timeout 不能恒返回 0(.{6} 的 loop 会来回跳),
    // 也不能用文件级静态预算(第一次 exec 用光后后续全超时)。
    JZRegExpU8 q(".{6}");
    JZ_TEST_TRUE(q.test("\xe6\xbc\xa2\xe5\xad\x97"));   // "漢字" = 6 字节
    JZ_TEST_TRUE(q.test("abcdef"));
    JZ_TEST_FALSE(q.test("abcde"));
    // 连跑多次: 预算必须是 per-exec 的
    for (int i = 0; i < 5; i++)
        JZ_TEST_TRUE(q.test("abcdef"));
    return true;
}

bool jzregexp_u8_copy_semantics()
{
    // 旧实现把 this 捕获进删除器, 拷贝过的 JZRegExp 析构后留悬空指针。
    JZRegExpU8 re1("a+");
    JZRegExpU8 re2 = re1;
    JZRegExpU8 re3;
    re3 = re1;
    JZ_TEST_TRUE(re2.test("aaa"));
    JZ_TEST_TRUE(re3.test("aaa"));
    return true;
}

#endif // JZ_HAVE_REGEXP_U8

bool jzbytearray_basic()
{
    JZByteArray ba;
    JZ_TEST_TRUE(ba.isEmpty());
    JZ_TEST_EQ(ba.size(), 0);
    return true;
}

bool jzbytearray_append()
{
    JZByteArray ba;
    ba.push_back('h');
    ba.push_back('e');
    ba.push_back('l');
    JZ_TEST_EQ(ba.size(), 3);
    JZ_TEST_EQ(ba[0], 'h');
    JZ_TEST_EQ(ba[1], 'e');
    JZ_TEST_EQ(ba[2], 'l');
    return true;
}

bool jzbytearray_mid()
{
    const char* data = "abcdef";
    JZByteArray ba(data, 6);
    JZByteArray mid = ba.mid(2, 3);
    JZ_TEST_EQ(mid.size(), 3);
    JZ_TEST_EQ(mid[0], 'c');
    JZ_TEST_EQ(mid[1], 'd');
    JZ_TEST_EQ(mid[2], 'e');
    return true;
}

bool jzbytearray_resize()
{
    JZByteArray ba;
    ba.resize(5, 'x');
    JZ_TEST_EQ(ba.size(), 5);
    for (int i = 0; i < 5; ++i) {
        JZ_TEST_EQ(ba[i], 'x');
    }
    return true;
}

bool jzbytearray_clear()
{
    JZByteArray ba("test", 4);
    ba.clear();
    JZ_TEST_TRUE(ba.isEmpty());
    JZ_TEST_EQ(ba.size(), 0);
    return true;
}

// ---- JZByteArrayView: 零拷贝只读视图 ----
static bool bytearrayview_basic()
{
    JZByteArray ba("abcdef", 6);
    JZByteArrayView v(ba);
    JZ_TEST_EQ(v.size(), 6);
    JZ_TEST_FALSE(v.isEmpty());
    JZ_TEST_TRUE(v.data() == ba.constData());      // 视图不拷数据: 同一块内存
    JZ_TEST_EQ(v[0], 'a');
    JZ_TEST_EQ(v[5], 'f');

    // 切片返回的也是视图(零拷贝)
    JZByteArrayView s = v.mid(2, 3);
    JZ_TEST_EQ(s.size(), 3);
    JZ_TEST_EQ(s[0], 'c');
    JZ_TEST_TRUE(s.data() == ba.constData() + 2);

    JZ_TEST_TRUE(v.left(3) == JZByteArrayView("abc", 3));
    JZ_TEST_TRUE(v.mid(4) == JZByteArrayView("ef", 2));

    // 越界自动裁剪
    JZ_TEST_EQ(v.mid(4, 100).size(), 2);
    JZ_TEST_TRUE(v.mid(10).isEmpty());
    JZ_TEST_TRUE(JZByteArrayView().isEmpty());

    // toByteArray: 复制一份自有副本, 与源完全独立
    JZByteArray copy = v.mid(1, 3).toByteArray();
    JZ_TEST_EQ(copy.size(), 3);
    JZ_TEST_TRUE(copy.constData() != ba.constData() + 1);   // 不是同一块内存
    JZ_TEST_TRUE(memcmp(copy.constData(), "bcd", 3) == 0);
    copy[0] = 'X';                                          // 改副本不影响源
    JZ_TEST_EQ(ba[1], 'b');
    JZ_TEST_TRUE(JZByteArrayView().toByteArray().isEmpty());
    return true;
}

// ---- JZDataStream 字节序正确性验证 ----
// 这些用例验证: 大小端都能正确序列化/反序列化, 且大端确实做了字节交换,
// 单字节类型不受字节序影响, 与主机字节序无关(任何平台都能跑通)。

static bool jzdatastream_endian_roundtrip()
{
    int32_t val = 0x12345678;

    // 小端写入再读回
    JZByteArray leBuf;
    JZDataStream wle(&leBuf, JZ::WriteOnly);
    wle << val;
    int32_t leBack = 0;
    JZDataStream rle(&leBuf, JZ::ReadOnly);
    rle >> leBack;
    JZ_TEST_EQ(leBack, val);

    // 大端写入再读回
    JZByteArray beBuf;
    JZDataStream wbe(&beBuf, JZ::WriteOnly);
    wbe.setByteOrder(JZDataStream::BigEndian);
    wbe << val;
    int32_t beBack = 0;
    JZDataStream rbe(&beBuf, JZ::ReadOnly);
    rbe.setByteOrder(JZDataStream::BigEndian);
    rbe >> beBack;
    JZ_TEST_EQ(beBack, val);

    // 小端与大端的字节序列互为逆序(证明大端确实做了字节交换)
    JZ_TEST_EQ(leBuf.size(), beBuf.size());
    for (int i = 0; i < (int)leBuf.size(); ++i)
        JZ_TEST_EQ((uint8_t)leBuf[i], (uint8_t)beBuf[beBuf.size() - 1 - i]);

    return true;
}

static bool jzdatastream_endian_cross_order()
{
    // 小端写入, 大端读出 => 得到字节反转后的值
    JZByteArray buf;
    JZDataStream w(&buf, JZ::WriteOnly);
    w << (int32_t)0x12345678;

    int32_t r = 0;
    JZDataStream rds(&buf, JZ::ReadOnly);
    rds.setByteOrder(JZDataStream::BigEndian);
    rds >> r;
    JZ_TEST_EQ(r, (int32_t)0x78563412);

    return true;
}

static bool jzdatastream_endian_byte_pattern()
{
    // 大端下, 0x11223344 的 4 个字节应为 11 22 33 44 (与主机字节序无关)
    JZByteArray beBuf;
    JZDataStream wbe(&beBuf, JZ::WriteOnly);
    wbe.setByteOrder(JZDataStream::BigEndian);
    wbe << (int32_t)0x11223344;
    JZ_TEST_EQ((uint8_t)beBuf[0], (uint8_t)0x11);
    JZ_TEST_EQ((uint8_t)beBuf[1], (uint8_t)0x22);
    JZ_TEST_EQ((uint8_t)beBuf[2], (uint8_t)0x33);
    JZ_TEST_EQ((uint8_t)beBuf[3], (uint8_t)0x44);

    // 小端下应为 44 33 22 11
    JZByteArray leBuf;
    JZDataStream wle(&leBuf, JZ::WriteOnly);
    wle << (int32_t)0x11223344;
    JZ_TEST_EQ((uint8_t)leBuf[0], (uint8_t)0x44);
    JZ_TEST_EQ((uint8_t)leBuf[1], (uint8_t)0x33);
    JZ_TEST_EQ((uint8_t)leBuf[2], (uint8_t)0x22);
    JZ_TEST_EQ((uint8_t)leBuf[3], (uint8_t)0x11);

    return true;
}

static bool jzdatastream_endian_float_double()
{
    double d = 3.141592653589793;
    JZByteArray leBuf, beBuf;

    JZDataStream wle(&leBuf, JZ::WriteOnly); wle << d;
    JZDataStream wbe(&beBuf, JZ::WriteOnly); wbe.setByteOrder(JZDataStream::BigEndian); wbe << d;

    // 大小端字节序列互为逆序
    JZ_TEST_EQ(leBuf.size(), beBuf.size());
    for (int i = 0; i < (int)leBuf.size(); ++i)
        JZ_TEST_EQ((uint8_t)leBuf[i], (uint8_t)beBuf[beBuf.size() - 1 - i]);

    // 同序读回应得到原值
    double dle = 0, dbe = 0;
    JZDataStream rle(&leBuf, JZ::ReadOnly); rle >> dle;
    JZDataStream rbe(&beBuf, JZ::ReadOnly); rbe.setByteOrder(JZDataStream::BigEndian); rbe >> dbe;
    JZ_TEST_EQ(dle, d);
    JZ_TEST_EQ(dbe, d);

    return true;
}

static bool jzdatastream_endian_uint8_noswap()
{
    // 单字节类型不受字节序影响
    JZByteArray leBuf, beBuf;
    JZDataStream wle(&leBuf, JZ::WriteOnly); wle << (uint8_t)0xAB;
    JZDataStream wbe(&beBuf, JZ::WriteOnly); wbe.setByteOrder(JZDataStream::BigEndian); wbe << (uint8_t)0xAB;
    JZ_TEST_EQ(leBuf.size(), 1);
    JZ_TEST_EQ(beBuf.size(), 1);
    JZ_TEST_EQ((uint8_t)leBuf[0], (uint8_t)0xAB);
    JZ_TEST_EQ((uint8_t)beBuf[0], (uint8_t)0xAB);

    uint8_t rle = 0, rbe = 0;
    JZDataStream rle2(&leBuf, JZ::ReadOnly); rle2 >> rle;
    JZDataStream rbe2(&beBuf, JZ::ReadOnly); rbe2.setByteOrder(JZDataStream::BigEndian); rbe2 >> rbe;
    JZ_TEST_EQ(rle, (uint8_t)0xAB);
    JZ_TEST_EQ(rbe, (uint8_t)0xAB);
    return true;
}

static bool jzdatastream_endian_vector()
{
    std::vector<uint32_t> v = {0x11223344u, 0x55667788u, 0x99AABBCCu};

    // 大端写入: 前 4 字节为 size 字段, 之后每个元素应为大端字节排列(与主机序无关)
    JZByteArray beBuf;
    JZDataStream wbe(&beBuf, JZ::WriteOnly);
    wbe.setByteOrder(JZDataStream::BigEndian);
    wbe << v;
    JZ_TEST_EQ((uint8_t)beBuf[4], (uint8_t)0x11);
    JZ_TEST_EQ((uint8_t)beBuf[5], (uint8_t)0x22);
    JZ_TEST_EQ((uint8_t)beBuf[6], (uint8_t)0x33);
    JZ_TEST_EQ((uint8_t)beBuf[7], (uint8_t)0x44);

    // 大端读回应得到原 vector
    std::vector<uint32_t> vr;
    JZDataStream rbe(&beBuf, JZ::ReadOnly);
    rbe.setByteOrder(JZDataStream::BigEndian);
    rbe >> vr;
    JZ_TEST_EQ(vr.size(), v.size());
    for (size_t i = 0; i < v.size(); ++i)
        JZ_TEST_EQ((uint32_t)vr[i], (uint32_t)v[i]);

    // 小端写入: 前 4 字节为 size 字段, 首元素字节应为 44 33 22 11
    JZByteArray leBuf;
    JZDataStream wle(&leBuf, JZ::WriteOnly);
    wle << v;
    JZ_TEST_EQ((uint8_t)leBuf[4], (uint8_t)0x44);
    JZ_TEST_EQ((uint8_t)leBuf[5], (uint8_t)0x33);
    JZ_TEST_EQ((uint8_t)leBuf[6], (uint8_t)0x22);
    JZ_TEST_EQ((uint8_t)leBuf[7], (uint8_t)0x11);

    std::vector<uint32_t> vrl;
    JZDataStream rle(&leBuf, JZ::ReadOnly);
    rle >> vrl;
    JZ_TEST_EQ(vrl.size(), v.size());
    for (size_t i = 0; i < v.size(); ++i)
        JZ_TEST_EQ((uint32_t)vrl[i], (uint32_t)v[i]);

    return true;
}

static bool jzdatastream_endian_vector_bool()
{
    // std::vector<bool> 是位压缩特化, 必须逐元素序列化(走显式特化, 不走批量裸写)。
    std::vector<bool> v = {true, false, true, true, false, true, false, false};

    // 小端写入: 每个 bool 占 1 字节(0/1), 头部为 size
    JZByteArray leBuf;
    JZDataStream wle(&leBuf, JZ::WriteOnly);
    wle << v;
    JZ_TEST_EQ((int32_t)leBuf.size(), (int32_t)(4 + v.size()));   // 4(size) + 8(bool)
    JZ_TEST_EQ((uint8_t)leBuf[4], (uint8_t)1);   // v[0]=true
    JZ_TEST_EQ((uint8_t)leBuf[5], (uint8_t)0);   // v[1]=false

    std::vector<bool> vrl;
    JZDataStream rle(&leBuf, JZ::ReadOnly);
    rle >> vrl;
    JZ_TEST_EQ(vrl.size(), v.size());
    for (size_t i = 0; i < v.size(); ++i)
        JZ_TEST_TRUE((bool)vrl[i] == (bool)v[i]);

    // 大端写入: bool 单字节无字节序问题, 但 size 字段(4 字节)仍受字节序影响,
    // 故大小端缓冲整体不会逐字节相同, 只验证元素部分(跳过 4 字节 size)一致。
    JZByteArray beBuf;
    JZDataStream wbe(&beBuf, JZ::WriteOnly);
    wbe.setByteOrder(JZDataStream::BigEndian);
    wbe << v;
    JZ_TEST_EQ(beBuf.size(), leBuf.size());
    for (int i = 4; i < (int)leBuf.size(); ++i)   // 跳过 size 字段
        JZ_TEST_EQ((uint8_t)beBuf[i], (uint8_t)leBuf[i]);

    std::vector<bool> vrb;
    JZDataStream rbe(&beBuf, JZ::ReadOnly);
    rbe.setByteOrder(JZDataStream::BigEndian);
    rbe >> vrb;
    JZ_TEST_EQ(vrb.size(), v.size());
    for (size_t i = 0; i < v.size(); ++i)
        JZ_TEST_TRUE((bool)vrb[i] == (bool)v[i]);

    return true;
}

bool jztimer_singleShot()
{
    jzInfo() << "jztimer_singleShot begin";

    JZObject root;
    JZTimer timer(&root);
    timer.setSingleShot(true);

    int fired = 0;
    connect(&timer.sigTimeout, [&fired]() { fired += 1; });

    timer.start(100);

    // 等待足够时间让单次定时器触发一次
    JZTest::exec(500);

    jzInfo() << "jztimer_singleShot fired = " << fired;
    JZ_TEST_EQ(fired, 1);
    return true;
}

bool jztimer_repeat()
{
    jzInfo() << "jztimer_repeat begin";

    JZObject root;
    JZTimer timer(&root);
    timer.setSingleShot(false);

    int fired = 0;
    connect(&timer.sigTimeout, [&fired]() { fired += 1; });

    timer.start(100);

    // 等待约 1 秒，预期触发多次
    JZTest::exec(1000);
    timer.stop();

    jzInfo() << "jztimer_repeat fired = " << fired;
    // 误差范围内：至少应触发 5 次（1s / 100ms）
    JZ_TEST_TRUE(fired >= 5);
    return true;
}

bool jztimer_stop()
{
    jzInfo() << "jztimer_stop begin";

    JZObject root;
    JZTimer timer(&root);

    int fired = 0;
    connect(&timer.sigTimeout, [&fired]() { fired += 1; });

    timer.start(100);
    JZTest::exec(200);
    timer.stop();

    int before = fired;
    // 停止后等待，不应再触发
    JZTest::exec(500);

    jzInfo() << "jztimer_stop before = " << before
             << ", after = " << fired;
    JZ_TEST_EQ(fired, before);
    return true;
}

// 命令行解析器: 紧凑短名(`-ab` == `-a -b`)与"短名取值吃掉簇剩余字符"
bool jzcmdline_cluster()
{
    bool a = false, b = false;
    std::string mode;
    JZCommandLineParser p;
    p.addOption("-a,--alpha", &a);
    p.addOption("-b,--beta", &b);
    p.addOption("-m,--mode", &mode);

    // 1) 两个布尔位挤在一起
    {
        a = b = false;
        mode.clear();
        char arg0[] = "prog", arg1[] = "-ab";
        char *argv[] = { arg0, arg1, nullptr };
        JZ_TEST_TRUE(p.parse(2, argv));
        JZ_TEST_TRUE(a);
        JZ_TEST_TRUE(b);
    }

    // 2) 带值的短名把簇里**剩余字符**当自己的值(getopt 语义):
    //    `-mbx` ⇒ -m 的值是 "bx"(不是 -m -b -x)
    {
        a = b = false;
        mode.clear();
        char arg0[] = "prog", arg1[] = "-mbx";
        char *argv[] = { arg0, arg1, nullptr };
        JZ_TEST_TRUE(p.parse(2, argv));
        JZ_TEST_FALSE(b);
        JZ_TEST_EQ(mode, std::string("bx"));
    }

    // 3) 带值的短名在簇末尾: `-am fast` => -a 置位, -m 吃下一个参数
    {
        a = b = false;
        mode.clear();
        char arg0[] = "prog", arg1[] = "-am", arg2[] = "fast";
        char *argv[] = { arg0, arg1, arg2, nullptr };
        JZ_TEST_TRUE(p.parse(3, argv));
        JZ_TEST_TRUE(a);
        JZ_TEST_EQ(mode, std::string("fast"));
    }

    // 4) 单个短名(回归: 不能被"拆簇"逻辑误伤)
    {
        a = b = false;
        mode.clear();
        char arg0[] = "prog", arg1[] = "-a";
        char *argv[] = { arg0, arg1, nullptr };
        JZ_TEST_TRUE(p.parse(2, argv));
        JZ_TEST_TRUE(a);
        JZ_TEST_FALSE(b);
    }
    return true;
}

void test_JZCore(JZTest *test)
{
    auto cmdSuite = std::make_shared<JZTestSuite>("JZCommandLineParser");
    test->addSuite(cmdSuite);
    cmdSuite->addTestCase("cluster_short_options", jzcmdline_cluster);

    auto stdSuite = std::make_shared<JZTestSuite>("JZStd");
    test->addSuite(stdSuite);
    stdSuite->addTestCase("str_basic", jzstd_str_basic);
    stdSuite->addTestCase("str_case_insensitive", jzstd_str_case_insensitive);
    stdSuite->addTestCase("str_match_wildcard", jzstd_str_match_wildcard);
    stdSuite->addTestCase("str_convert", jzstd_str_convert);
    stdSuite->addTestCase("str_split_join", jzstd_str_split_join);
    stdSuite->addTestCase("str_index", jzstd_str_index);
    stdSuite->addTestCase("str_convert_numeric", jzstd_str_convert_numeric);
    stdSuite->addTestCase("str_chop", jzstd_str_chop);
    stdSuite->addTestCase("str_mid_left_right", jzstd_str_mid_left_right);
    stdSuite->addTestCase("str_replace_remove", jzstd_str_replace_remove);
    stdSuite->addTestCase("str_prepend_append", jzstd_str_prepend_append);
    stdSuite->addTestCase("str_simplified", jzstd_str_simplified);
    stdSuite->addTestCase("str_asprintf", jzstd_str_asprintf);
    stdSuite->addTestCase("str_index_case_insensitive", jzstd_str_index_case_insensitive);
    stdSuite->addTestCase("str_convert_numeric_base", jzstd_str_convert_numeric_base);
    stdSuite->addTestCase("str_encoding_convert", jzstd_str_encoding_convert);
    stdSuite->addTestCase("vec_basic", jzstd_vec_basic);
    stdSuite->addTestCase("vec_modify", jzstd_vec_modify);
    stdSuite->addTestCase("vec_pop_front", jzstd_vec_pop_front);
    stdSuite->addTestCase("vec_remove_one_all", jzstd_vec_remove_one_all);
    stdSuite->addTestCase("vec_append_mid", jzstd_vec_append_mid);
    stdSuite->addTestCase("map_basic", jzstd_map_basic);
    stdSuite->addTestCase("map_insert_remove", jzstd_map_insert_remove);
    stdSuite->addTestCase("map_keys_key", jzstd_map_keys_key);
    stdSuite->addTestCase("jz_delete_all", jzstd_jz_delete_all);

    auto regExpSuite = std::make_shared<JZTestSuite>("JZRegExp");
    test->addSuite(regExpSuite);
    regExpSuite->addTestCase("ascii", jzregexp_ascii);
    regExpSuite->addTestCase("utf8_offsets", jzregexp_utf8_offsets);
    regExpSuite->addTestCase("ignorecase_dotall", jzregexp_ignorecase_dotall);
    regExpSuite->addTestCase("invalid_utf8", jzregexp_invalid_utf8);
    regExpSuite->addTestCase("invalid_pattern", jzregexp_invalid_pattern);
    regExpSuite->addTestCase("utf8_codepoint", jzregexp_utf8_codepoint);
    regExpSuite->addTestCase("backreference", jzregexp_backreference);
    regExpSuite->addTestCase("unicode_property_unsupported", jzregexp_unicode_property_unsupported);

#ifdef JZ_HAVE_REGEXP_U8
    auto regExpU8Suite = std::make_shared<JZTestSuite>("JZRegExpU8");
    test->addSuite(regExpU8Suite);
    regExpU8Suite->addTestCase("ascii", jzregexp_u8_ascii);
    regExpU8Suite->addTestCase("start_index", jzregexp_u8_start_index);
    regExpU8Suite->addTestCase("ignorecase_dotall", jzregexp_u8_ignorecase_dotall);
    regExpU8Suite->addTestCase("invalid_pattern", jzregexp_u8_invalid_pattern);
    regExpU8Suite->addTestCase("byte_semantics", jzregexp_u8_byte_semantics);
    regExpU8Suite->addTestCase("backreference", jzregexp_u8_backreference);
    regExpU8Suite->addTestCase("lookaround", jzregexp_u8_lookaround);
    regExpU8Suite->addTestCase("named_group", jzregexp_u8_named_group);
    regExpU8Suite->addTestCase("invalid_utf8", jzregexp_u8_invalid_utf8);
    regExpU8Suite->addTestCase("backtrack_stress", jzregexp_u8_backtrack_stress);
    regExpU8Suite->addTestCase("copy_semantics", jzregexp_u8_copy_semantics);
#endif // JZ_HAVE_REGEXP_U8

    auto bytearraySuite = std::make_shared<JZTestSuite>("JZByteArray");
    test->addSuite(bytearraySuite);
    bytearraySuite->addTestCase("basic", jzbytearray_basic);
    bytearraySuite->addTestCase("append", jzbytearray_append);
    bytearraySuite->addTestCase("mid", jzbytearray_mid);
    bytearraySuite->addTestCase("resize", jzbytearray_resize);
    bytearraySuite->addTestCase("clear", jzbytearray_clear);

    auto baViewSuite = std::make_shared<JZTestSuite>("JZByteArrayView");
    test->addSuite(baViewSuite);
    baViewSuite->addTestCase("basic", bytearrayview_basic);

    auto dataStreamSuite = std::make_shared<JZTestSuite>("JZDataStream");
    test->addSuite(dataStreamSuite);
    dataStreamSuite->addTestCase("endian_roundtrip", jzdatastream_endian_roundtrip);
    dataStreamSuite->addTestCase("endian_cross_order", jzdatastream_endian_cross_order);
    dataStreamSuite->addTestCase("endian_byte_pattern", jzdatastream_endian_byte_pattern);
    dataStreamSuite->addTestCase("endian_float_double", jzdatastream_endian_float_double);
    dataStreamSuite->addTestCase("endian_uint8_noswap", jzdatastream_endian_uint8_noswap);
    dataStreamSuite->addTestCase("endian_vector", jzdatastream_endian_vector);
    dataStreamSuite->addTestCase("endian_vector_bool", jzdatastream_endian_vector_bool);

    auto timerSuite = std::make_shared<JZTestSuite>("JZTimer");
    test->addSuite(timerSuite);
    timerSuite->addTestCase("singleShot", jztimer_singleShot);
    timerSuite->addTestCase("repeat", jztimer_repeat);
    timerSuite->addTestCase("stop", jztimer_stop);
}

static void smoke_debug_optional_result()
{
    // 验证 JZDebug 对 JZOptional / JZResult 的流式输出 (含 void 特化)
    JZOptional<int> oi = JZOptional<int>::Some(42);
    JZOptional<int> on = JZOptional<int>::None();
    JZOptional<void> ov = JZOptional<void>::Some();
    JZOptional<void> onv = JZOptional<void>::None();

    JZResult<int> ri = JZResult<int>::Ok(7);
    JZResult<int> re = JZResult<int>::Error(3, "boom");
    JZResult<void> rv = JZResult<void>::Ok();
    JZResult<void> rev = JZResult<void>::Error(5, "fail");

    jzInfo() << "smoke JZOptional<int> Some:" << oi;
    jzInfo() << "smoke JZOptional<int> None:" << on;
    jzInfo() << "smoke JZOptional<void> Some:" << ov;
    jzInfo() << "smoke JZOptional<void> None:" << onv;
    jzInfo() << "smoke JZResult<int> Ok:" << ri;
    jzInfo() << "smoke JZResult<int> Err:" << re;
    jzInfo() << "smoke JZResult<void> Ok:" << rv;
    jzInfo() << "smoke JZResult<void> Err:" << rev;
}

int main(int argc,char *argv[])
{
    JZApplication app;

    JZTest test;
    
    jzDebug() << jzVersion();
    smoke_debug_optional_result();
    test_JZCore(&test);
    test_JZDateTime(&test);
    test_JZThread(&test);
    test_JZSenderRepro(&test);
    test_JZMutexPointer(&test);
    test_JZReadWriteLock(&test);
    test_JZProcess(&test);
    return test.run(argc, argv);
}