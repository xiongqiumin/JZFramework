#ifndef JZ_DATE_TIME_H_
#define JZ_DATE_TIME_H_
#include <inttypes.h>
#include <string>
#include <time.h>
#include "JZGlobal.h"

// ============================================================================
// 时区 —— 参考 Qt 的 Qt::TimeSpec, 只实现"够用"的三档, 不引入 QTimeZone。
//   JZTimeZoneLocal   本地时间(默认)。m_time 仍是 epoch 毫秒, 与时区无关;
//                     时区只影响"怎么把它拆成 y/m/d H:m:s"。
//   JZTimeZoneUtc     UTC。fromMSecsSinceEpoch(ms, JZTimeZoneUtc) 出来的对象
//                     各字段就是 UTC 的年月日时分秒(等价 Qt 的 Qt::UTC)。
//   JZTimeZoneFixed   固定偏移分钟(如 +480 = UTC+8)。Qt 里对应 Qt::OffsetFromUTC。
// ⚠ 只做了固定偏移, **没有** IANA 时区名("Asia/Shanghai")与夏令时规则:
//   跨时区/跨夏令时的场景请直接用 JZTimeZoneUtc + 自己算偏移(见 offsetFromUtc)。
// ============================================================================
enum JZTimeZoneType { JZTimeZoneLocal = 0, JZTimeZoneUtc = 1, JZTimeZoneFixed = 2 };

class JZFRAMEWORK_API JZTimeZone
{
public:
    JZTimeZone() : m_type(JZTimeZoneLocal), m_offsetMin(0) {}

    static JZTimeZone local() { return JZTimeZone(); }
    static JZTimeZone utc()   { JZTimeZone t; t.m_type = JZTimeZoneUtc; return t; }
    /// 固定偏移: offsetMinutes = 480 表示 UTC+8(即 Qt 的 Qt::OffsetFromUTC)
    static JZTimeZone fixed(int offsetMinutes)
    {
        JZTimeZone t; t.m_type = JZTimeZoneFixed; t.m_offsetMin = offsetMinutes; return t;
    }

    JZTimeZoneType type() const { return (JZTimeZoneType)m_type; }
    int offsetMinutes() const { return m_offsetMin; }

    bool isUtc()   const { return m_type == JZTimeZoneUtc; }
    bool isLocal() const { return m_type == JZTimeZoneLocal; }

private:
    // 0 = Local, 1 = Utc, 2 = Fixed(用 m_offsetMin)
    int  m_type;
    int  m_offsetMin;
};

class JZFRAMEWORK_API JZDateTime
{
public:
    static int64_t currentMSecsSinceEpoch();
    static JZDateTime currentDateTime();

    /// epoch 毫秒 -> 对象。timeSpec 默认本地时间(与老接口一致)。
    /// 传 JZTimeZoneUtc 则按 UTC 拆字段; 传 JZTimeZoneFixed(min) 则按该偏移拆。
    static JZDateTime fromMSecsSinceEpoch(int64_t time, const JZTimeZone &spec = JZTimeZone::local());

    JZDateTime();
    JZDateTime(int year, int month, int day, int hour = 0, int minute = 0, int sec = 0);

    int64_t toMSecsSinceEpoch() const;
    void setMSecsSinceEpoch(int64_t msecs);

    int64_t msecTo(JZDateTime &other) const;

    int year() const;
    int month() const;
    int day() const;

    int hour() const;
    int minute() const;
    int second() const;

    void setYear(int year);
    void setMonth(int month);
    void setDay(int day);
    void setHour(int hour);
    void setMinute(int minute);
    void setSecond(int second);

    JZDateTime addYears(int years) const;
    JZDateTime addMonths(int months) const;
    JZDateTime addDays(int days) const;
    JZDateTime addHours(int hours) const;
    JZDateTime addMinutes(int minutes) const;
    JZDateTime addSeconds(int seconds) const;

    // ---- 日期字段(Qt 口径) ----
    /// Qt 的 dayOfWeek(): **1=周一 … 7=周日**。
    /// ⚠ 老接口 weekDay() 是 C tm_wday 口径(0=周日 … 6=周六), 已删 —— 两者差一位,
    ///   混用会差一天。要 0=周日 就用 dayOfWeek() % 7。
    int dayOfWeek() const;

    /// Qt 的 date().dayOfMonth(): 1-31
    int dayOfMonth() const;
    /// Qt 的 date().dayOfYear(): 1-366
    int dayOfYear() const;

    /// 当天 0 点的 epoch 毫秒(本地时间)。Qt 的 QDateTime::startOfDay()。
    int64_t startOfDay() const;

    /// 本地时间相对 UTC 的偏移, 单位秒(+8 时区 => 28800)。Qt 的 offsetFromUtc()。
    /// 做法: 拿本地与 UTC 的"当日秒数"之差, 再按 ±12h 环绕修正跨日情形 ——
    /// 够用到 +05:45/+08:45 这类半小时/45 分偏移, 但不处理夏令时切换的瞬间。
    int offsetFromUtc() const;

    // ---- 格式化(格式串与 Qt 的 QDateTime::toString 同名同义) ----
    //   yyyy  年(4 位)     MM  月(01-12)     dd  日
    //   HH    时(24h)      hh  时(24h)       mm  分      ss  秒
    //   zzz   毫秒(000-999)
    //   z     时区: 缩写("CST")或 "+08"      zz  偏移: "+08:00"
    //   其余字符原样输出。
    // spec 默认本地时间; 传 JZTimeZoneUtc / JZTimeZoneFixed(min) 则按该时区拆字段
    // (Qt 里对应 toString(fmt, Qt::UTC) / toString(fmt, Qt::OffsetFromUTC))。
    std::string toString(const std::string& format,
                         const JZTimeZone &spec = JZTimeZone::local()) const;

    // ---- 解析(格式串同上字母表, 与 toString 对称) ----
    // 字面字符(如 'T' '-' ' ' ':')按原样匹配; 未识别的字母段原样跳过。
    // 解析失败返回 ok=false。
    static JZDateTime fromString(const std::string& text, const std::string& format, bool *ok = nullptr);

protected:
    int64_t m_time;
};

#endif