#include <time.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <chrono>
#include <string>
#include "JZDateTime.h"

// ============================================================================
// 内部工具
// ============================================================================

// epoch 毫秒 -> 秒。负数(1970 之前)向下取整, 免得 -500ms 被当成 0。
static int64_t msecsToSecs(int64_t msecs)
{
    return (msecs >= 0) ? (msecs / 1000) : -(((-msecs) + 999) / 1000);
}

// ---- 平台差异: Windows 的 localtime_s/gmtime_s 参数顺序与 POSIX 的 _r 版本相反 ----
// 集中在这里, 别让每个调用点再写一遍 #ifdef。
#if defined(_WIN32)
static tm localTmOf(time_t sec)
{
    tm t;
    localtime_s(&t, &sec);
    return t;
}
static tm utcTmOf(time_t sec)
{
    tm t;
    gmtime_s(&t, &sec);
    return t;
}
static time_t mktimeOf(tm &t)
{
    return mktime(&t);      // 按本地时间解释
}
#else
static tm localTmOf(time_t sec)
{
    tm t;
    localtime_r(&sec, &t);
    return t;
}
static tm utcTmOf(time_t sec)
{
    tm t;
    gmtime_r(&sec, &t);
    return t;
}
static time_t mktimeOf(tm &t)
{
    return mktime(&t);      // 按本地时间解释
}
#endif

// tm -> epoch 毫秒。tm 里的越界字段(tm_mon=12、tm_mday=32、tm_hour=25 …)由
// mktime 归一化, 所以 PackDefine 那种"小时可能 >= 24"的协议数据也能直接用。
static int64_t tmToMSecs(const tm &t)
{
    return (int64_t)mktimeOf(const_cast<tm &>(t)) * 1000;
}

// 本地时区相对 UTC 的偏移(秒)。做法: 同一时刻的本地 tm 与 UTC tm 比"当日秒数",
// 差值再按 ±12h 环绕修正(跨日时 UTC 会差一天, 不修正会算出 +20:00 这种)。
static int localOffsetSecs(time_t sec)
{
    const tm lt = localTmOf(sec);
    const tm gt = utcTmOf(sec);
    const int localOfDay = lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec;
    const int utcOfDay   = gt.tm_hour * 3600 + gt.tm_min * 60 + gt.tm_sec;
    int off = localOfDay - utcOfDay;
    const int kHalfDay = 12 * 3600;
    while (off >  kHalfDay) off -= 24 * 3600;
    while (off < -kHalfDay) off += 24 * 3600;
    return off;
}

// 时区缩写: 本框架不带 tz 数据库, 所以只认中国时区(Asia/Shanghai => CST),
// 其余一律返回 nullptr, 让 toString 的 z 退成 "+08" 这种偏移写法。
static const char *tzAbbrOf(const tm &/*tmv*/)
{
    return (localOffsetSecs(0) == 8 * 3600) ? "CST" : nullptr;
}

// 按指定时区把 epoch 毫秒拆成 tm(取字段时用)。
static tm tmOf(int64_t msecs, const JZTimeZone &spec)
{
    const time_t sec = (time_t)msecsToSecs(msecs);
    switch (spec.type())
    {
    case JZTimeZoneUtc:
        return utcTmOf(sec);
    case JZTimeZoneFixed: {
        // 固定偏移: 先把偏移折进秒里再按本地拆, 这样"机器本身是什么时区"不影响结果。
        const time_t shifted = sec + (time_t)(spec.offsetMinutes() * 60);
        tm t = localTmOf(shifted);
        const int offSec = localOffsetSecs(shifted);   // 把机器自身的偏移减掉
        t.tm_hour -= (int)(offSec / 3600);
        t.tm_min  -= (int)((offSec % 3600) / 60);
        while (t.tm_hour < 0)   { t.tm_hour += 24; t.tm_mday--; }
        while (t.tm_hour >= 24) { t.tm_hour -= 24; t.tm_mday++; }
        return t;
    }
    case JZTimeZoneLocal:
    default:
        return localTmOf(sec);
    }
}

// ============================================================================
// JZDateTime
// ============================================================================

int64_t JZDateTime::currentMSecsSinceEpoch()
{
    auto now = std::chrono::system_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               now.time_since_epoch()).count();
}

JZDateTime JZDateTime::fromMSecsSinceEpoch(int64_t time, const JZTimeZone &spec)
{
    (void)spec;   // m_time 就是 epoch 毫秒, 与时区无关; spec 只在取字段时生效
    JZDateTime date;
    date.m_time = time;
    return date;
}

JZDateTime JZDateTime::currentDateTime()
{
    return fromMSecsSinceEpoch(currentMSecsSinceEpoch());
}

JZDateTime::JZDateTime()
    : m_time(0)
{
}

// 注意: 与 Qt 一样, 构造出来的对象**不带**时区标记 —— 字段按"本地时间"解释。
// 要 UTC / 固定偏移语义, 走 fromMSecsSinceEpoch(ms, spec) 再 toString(format, spec)。
JZDateTime::JZDateTime(int year, int month, int day, int hour, int minute, int sec)
    : m_time(0)
{
    tm t = {};
    t.tm_year = year - 1900;
    t.tm_mon  = month - 1;
    t.tm_mday = day;
    t.tm_hour = hour;
    t.tm_min  = minute;
    t.tm_sec  = sec;
    m_time = tmToMSecs(t);
}

int64_t JZDateTime::toMSecsSinceEpoch() const
{
    return m_time;
}

void JZDateTime::setMSecsSinceEpoch(int64_t msecs)
{
    m_time = msecs;
}

// ---- 字段读取: 一律按"本地时间"解释(与构造函数对称) ----
int JZDateTime::year() const    { return localTmOf((time_t)msecsToSecs(m_time)).tm_year + 1900; }
int JZDateTime::month() const   { return localTmOf((time_t)msecsToSecs(m_time)).tm_mon + 1; }
int JZDateTime::day() const     { return localTmOf((time_t)msecsToSecs(m_time)).tm_mday; }
int JZDateTime::hour() const    { return localTmOf((time_t)msecsToSecs(m_time)).tm_hour; }
int JZDateTime::minute() const  { return localTmOf((time_t)msecsToSecs(m_time)).tm_min; }
int JZDateTime::second() const  { return localTmOf((time_t)msecsToSecs(m_time)).tm_sec; }

// Qt 的 dayOfWeek(): 1=周一 … 7=周日。tm_wday 是 0=周日, 所以周日(0)要变成 7。
int JZDateTime::dayOfWeek() const
{
    const int wday = localTmOf((time_t)msecsToSecs(m_time)).tm_wday;
    return (wday == 0) ? 7 : wday;
}

int JZDateTime::dayOfMonth() const { return day(); }
int JZDateTime::dayOfYear() const  { return localTmOf((time_t)msecsToSecs(m_time)).tm_yday + 1; }

int64_t JZDateTime::startOfDay() const
{
    const tm midnight = localTmOf((time_t)msecsToSecs(m_time));
    tm zero = midnight;
    zero.tm_hour = zero.tm_min = zero.tm_sec = 0;
    return tmToMSecs(zero);
}

int JZDateTime::offsetFromUtc() const
{
    return localOffsetSecs((time_t)msecsToSecs(m_time));
}

// ---- setXxx ----
// 保留毫秒, 改一个字段后由 mktime 归一化越界字段(setDay(32) 会进到下个月)。
#define JZ_DATETIME_SET(field, value)                                   \
    do {                                                                \
        const int ms = (int)(m_time % 1000);                            \
        tm t = localTmOf((time_t)msecsToSecs(m_time));                  \
        t.field = (value);                                              \
        m_time = tmToMSecs(t) + ms;                                     \
    } while (0)

void JZDateTime::setYear(int year)   { JZ_DATETIME_SET(tm_year, year - 1900); }
void JZDateTime::setMonth(int month) { JZ_DATETIME_SET(tm_mon,  month - 1); }
void JZDateTime::setDay(int day)     { JZ_DATETIME_SET(tm_mday, day); }
void JZDateTime::setHour(int hour)   { JZ_DATETIME_SET(tm_hour, hour); }
void JZDateTime::setMinute(int min)  { JZ_DATETIME_SET(tm_min,  min); }
void JZDateTime::setSecond(int sec)  { JZ_DATETIME_SET(tm_sec,  sec); }

#undef JZ_DATETIME_SET

// ---- addXxx: 增量版, 放在 .inc 里 ----
// 拆成 .inc 是因为 MSVC 对"同一 TU 里两个相似宏 + 紧跟使用"的组合有解析怪癖
// (会报 C2065/C3861/C4005), 拆开最省事。
#include "JZDateTimeAdd.inc"

int64_t JZDateTime::msecTo(JZDateTime &other) const
{
    return other.toMSecsSinceEpoch() - m_time;
}

// ============================================================================
// 格式化
// ============================================================================
// 格式串字母表(与 Qt 的 QDateTime::toString 同名同义):
//   yyyy / MM / dd / HH | hh / mm / ss / zzz / z | zz
// 未识别的字符原样输出 —— 所以 "yyyy-MM-ddTHH:mm:ss" 里的 'T' 不用特殊处理。
// ============================================================================

static void appendTwo(std::string &out, int value)
{
    char buf[16];
    if (value < 0) value = -value;
    snprintf(buf, sizeof(buf), "%02d", value);
    out += buf;
}

std::string JZDateTime::toString(const std::string& format, const JZTimeZone &spec) const
{
    const tm tmv = tmOf(m_time, spec);
    const int ms = (int)(m_time % 1000);

    std::string result;
    result.reserve(format.size() + 16);

    for (size_t i = 0; i < format.size();)
    {
        const char c = format[i];
        if (format.compare(i, 4, "yyyy") == 0)
        {
            char buf[16];
            snprintf(buf, sizeof(buf), "%04d", tmv.tm_year + 1900);
            result += buf;
            i += 4;
        }
        else if (format.compare(i, 3, "zzz") == 0)      // 毫秒
        {
            char buf[16];
            snprintf(buf, sizeof(buf), "%03d", ms);
            result += buf;
            i += 3;
        }
        else if (c == 'z')
        {
            // z  = 时区缩写("CST"), 没有缩写就退成 "+08"
            // zz = 偏移("+08:00" / "-05:30")
            const bool longForm = (i + 1 < format.size() && format[i + 1] == 'z');
            const int offSec = localOffsetSecs((time_t)msecsToSecs(m_time));
            const int absSec = offSec < 0 ? -offSec : offSec;

            if (longForm)
            {
                result += (offSec < 0) ? '-' : '+';
                appendTwo(result, absSec / 3600);
                result += ':';
                appendTwo(result, (absSec % 3600) / 60);
                i += 2;
            }
            else
            {
                const char *abbr = tzAbbrOf(tmv);
                if (abbr)
                {
                    result += abbr;
                }
                else
                {
                    result += (offSec < 0) ? '-' : '+';
                    appendTwo(result, absSec / 3600);
                }
                i += 1;
            }
        }
        else if (format.compare(i, 2, "MM") == 0) { appendTwo(result, tmv.tm_mon + 1); i += 2; }
        else if (format.compare(i, 2, "dd") == 0) { appendTwo(result, tmv.tm_mday);     i += 2; }
        else if (format.compare(i, 2, "HH") == 0 || format.compare(i, 2, "hh") == 0)
        { appendTwo(result, tmv.tm_hour); i += 2; }
        else if (format.compare(i, 2, "mm") == 0) { appendTwo(result, tmv.tm_min);      i += 2; }
        else if (format.compare(i, 2, "ss") == 0) { appendTwo(result, tmv.tm_sec);      i += 2; }
        else { result += c; ++i; }
    }

    return result;
}

// ============================================================================
// 解析
// ============================================================================
// 与 toString 对称: 认 yyyy/MM/dd/HH|hh/mm/ss/zzz/z/zz, 其余字符原样匹配。
// 解析结果一律按**本地时间**解释(与构造函数一致) —— 所以 fromString("2026-12-30 14:05")
// 与 JZDateTime(2026,12,30,14,5) 是同一个时刻。时区段(z/zz)解析时读掉但忽略。
// ============================================================================

namespace {

struct ParseState
{
    const std::string &text;
    size_t pos;
    bool ok;

    explicit ParseState(const std::string &s) : text(s), pos(0), ok(true) {}

    /// 读 count 位十进制; 位数不够或不是数字就失败
    bool readDigits(int count, int &out)
    {
        if (!ok || pos + (size_t)count > text.size()) { ok = false; return false; }
        int value = 0;
        for (int i = 0; i < count; ++i)
        {
            const char c = text[pos + (size_t)i];
            if (c < '0' || c > '9') { ok = false; return false; }
            value = value * 10 + (c - '0');
        }
        out = value;
        pos += (size_t)count;
        return true;
    }

    /// 字面字符: 大小写不敏感('T'/'t'、'Z'/'z' 都能对上)
    bool readLiteral(char c)
    {
        if (!ok) return false;
        if (pos >= text.size()) { ok = false; return false; }
        char a = text[pos];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        char b = c;
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) { ok = false; return false; }
        ++pos;
        return true;
    }
};

} // namespace

JZDateTime JZDateTime::fromString(const std::string& text, const std::string& format, bool *ok)
{
    ParseState st(text);
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, sec = 0, ms = 0;

    for (size_t i = 0; i < format.size() && st.ok;)
    {
        const char c = format[i];
        if (format.compare(i, 4, "yyyy") == 0)    { int v = 0; st.readDigits(4, v); year = v; i += 4; }
        else if (format.compare(i, 2, "MM") == 0) { int v = 0; st.readDigits(2, v); month = v; i += 2; }
        else if (format.compare(i, 2, "dd") == 0) { int v = 0; st.readDigits(2, v); day = v; i += 2; }
        else if (format.compare(i, 2, "HH") == 0 || format.compare(i, 2, "hh") == 0)
        { int v = 0; st.readDigits(2, v); hour = v; i += 2; }
        else if (format.compare(i, 2, "mm") == 0) { int v = 0; st.readDigits(2, v); minute = v; i += 2; }
        else if (format.compare(i, 2, "ss") == 0) { int v = 0; st.readDigits(2, v); sec = v; i += 2; }
        else if (format.compare(i, 3, "zzz") == 0){ int v = 0; st.readDigits(3, v); ms = v; i += 3; }
        else if (c == 'z')
        {
            // 时区: 读掉但忽略(本类不做 IANA 时区, 见 JZTimeZone 注释)
            const bool longForm = (i + 1 < format.size() && format[i + 1] == 'z');
            if (longForm)
            {
                // "+08:00" / "-05:30"
                if (st.pos < st.text.size() && (st.text[st.pos] == '+' || st.text[st.pos] == '-'))
                {
                    ++st.pos;
                    int hh = 0, mm = 0;
                    st.readDigits(2, hh);
                    if (st.pos < st.text.size() && st.text[st.pos] == ':') ++st.pos;
                    st.readDigits(2, mm);
                }
                i += 2;
            }
            else
            {
                // 缩写("CST")或 "+08": 见 + / - 就读两位小时, 否则吃掉一串字母
                if (st.pos < st.text.size() && (st.text[st.pos] == '+' || st.text[st.pos] == '-'))
                {
                    ++st.pos;
                    int hh = 0;
                    st.readDigits(2, hh);
                }
                else
                {
                    while (st.pos < st.text.size())
                    {
                        const char a = st.text[st.pos];
                        if ((a >= 'A' && a <= 'Z') || (a >= 'a' && a <= 'z')) ++st.pos;
                        else break;
                    }
                }
                i += 1;
            }
        }
        else { st.readLiteral(c); ++i; }
    }

    JZDateTime dt;
    if (!st.ok)
    {
        if (ok) *ok = false;
        return dt;
    }

    // 组装: 没给的字段按 0 兜底(tm_year=70 => 1970-01-01, tm_mday=1)
    tm t = {};
    t.tm_year  = year  ? year - 1900 : 70;
    t.tm_mon   = month ? month - 1   : 0;
    t.tm_mday  = day   ? day         : 1;
    t.tm_hour  = hour;
    t.tm_min   = minute;
    t.tm_sec   = sec;
    t.tm_isdst = -1;      // 让 mktime 自己判夏令时

    dt.m_time = tmToMSecs(t) + ms;
    if (ok) *ok = true;
    return dt;
}