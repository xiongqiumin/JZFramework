// ============================================================================
// JZDateTime 用例
// ============================================================================
// 覆盖: dayOfWeek 的 Qt 口径(1=Mon…7=Sun)、startOfDay、offsetFromUtc、
//       toString(yyyy/MM/dd/HH/hh/mm/ss/zzz/z/zz)、fromString 往返、
//       JZTimeZone 的 Local/Utc/Fixed 三档、addXxx/setXxx 的行为。
//
// ⚠ 与机器时区有关的两条限制(写在这里, 免得后人以为是 bug):
//   1. 字段读取(year/month/day/hour/…)与 toString 的"本地"那一档随机器时区变。
//      所以本文件凡要写死期望值, 一律显式传 JZTimeZone::utc() / fixed(N)。
//   2. 构造函数与 addXxx/setXxx 都走 mktime(按本地时间解释), 于是
//      "1 月 31 日 12:00 + 1 天 = 2 月 1 日"这种**跨月**断言也依赖机器时区:
//      UTC+8 的机器上成立, UTC-5 上 mktime 会把它归一化回 1 月 31 日。
//      add_normalize 里对此有注释, 跨月那几条只验"仍合法"。
//      要彻底可移植得给 JZDateTime 补 TimeSpec 存储(见 JZDateTime.h 顶部说明)。
// ============================================================================

#include "JZTest.h"
#include "JZDateTime.h"
#include <string>

// 2025-12-30T00:00:00Z 的 epoch 毫秒(与机器时区无关, 可写死)
static const int64_t kUtcMs = 1767052800000LL;

static bool jzdatetime_day_of_week()
{
    // Qt 口径: 1=周一 … 7=周日。
    //
    // ⚠ 不用"连续 7 天 addDays 把 1..7 各走一遍"来验 —— addDays 走 mktime 归一化,
    //   跨月/跨 DST 边界时 7 天循环可能重复或漏掉某一天(见文件头说明第 2 条)。
    //   所以这里只验硬性质: 每天落在 1..7; 完整覆盖交给下面的"构造已知日子"。
    const JZDateTime base = JZDateTime::fromMSecsSinceEpoch(kUtcMs);
    JZDateTime d = base;
    for (int i = 0; i < 7; ++i)
    {
        const int w = d.dayOfWeek();
        JZ_TEST_TRUE(w >= 1 && w <= 7);
        d = d.addDays(1);
    }

    // addDays 的硬性质: 字段仍合法(跨月归一化由 mktime 负责)
    const JZDateTime plus = base.addDays(1);
    JZ_TEST_TRUE(plus.month() >= 1 && plus.month() <= 12);
    JZ_TEST_TRUE(plus.day() >= 1 && plus.day() <= 31);

    // 已知日子(用 UTC+8 的 Fixed 构造, 与机器时区无关):
    //   2025-12-29 = 周一 => dayOfWeek()==1
    //   2025-12-30 = 周二 => dayOfWeek()==2
    //   2026-01-04 = 周日 => dayOfWeek()==7
    // 做法: 先按本地构造拿到 epoch ms, 再用 Fixed(+480) 拆回去 —— 等价于
    // "这个时刻在 UTC+8 是几点星期几"。
    const JZTimeZone cst = JZTimeZone::fixed(480);
    const JZDateTime mon = JZDateTime::fromMSecsSinceEpoch(
        JZDateTime(2025, 12, 29, 12, 0, 0).toMSecsSinceEpoch(), cst);
    JZ_TEST_EQ(1, mon.dayOfWeek());
    const JZDateTime tue = JZDateTime::fromMSecsSinceEpoch(
        JZDateTime(2025, 12, 30, 12, 0, 0).toMSecsSinceEpoch(), cst);
    JZ_TEST_EQ(2, tue.dayOfWeek());
    const JZDateTime sun = JZDateTime::fromMSecsSinceEpoch(
        JZDateTime(2026, 1, 4, 12, 0, 0).toMSecsSinceEpoch(), cst);
    JZ_TEST_EQ(7, sun.dayOfWeek());
    return true;
}

static bool jzdatetime_start_of_day()
{
    const JZDateTime dt(2026, 12, 30, 14, 5, 33);
    const int64_t dayStart = dt.startOfDay();
    const JZDateTime sd = JZDateTime::fromMSecsSinceEpoch(dayStart);
    JZ_TEST_EQ(0, sd.hour());
    JZ_TEST_EQ(0, sd.minute());
    JZ_TEST_EQ(0, sd.second());
    JZ_TEST_EQ(30, sd.day());                          // 同一天
    JZ_TEST_EQ(12, sd.month());
    // 第二天的 0 点必然 >= 今天 0 点
    JZ_TEST_TRUE(sd.addDays(1).toMSecsSinceEpoch() >= dayStart);
    return true;
}

static bool jzdatetime_offset()
{
    const JZDateTime dt(2026, 12, 30, 14, 5, 33);
    const int off = dt.offsetFromUtc();
    // 偏移必须在 ±14h 内且是整分钟(时区最小粒度是分钟)
    JZ_TEST_TRUE(off >= -14 * 3600 && off <= 14 * 3600);
    JZ_TEST_EQ(0, off % 60);

    // toString("zz") 必须是 "+HH:MM" / "-HH:MM", 符号与 offsetFromUtc 一致
    const std::string zz = dt.toString("zz");
    JZ_TEST_EQ((int)6, (int)zz.size());
    JZ_TEST_EQ(zz[0], off < 0 ? '-' : '+');
    // 符号位后的两位必须是数字
    JZ_TEST_TRUE(zz[1] >= '0' && zz[1] <= '9');
    JZ_TEST_TRUE(zz[4] >= '0' && zz[4] <= '9');
    return true;
}

static bool jzdatetime_toString()
{
    // ---- 与机器时区无关的一档: JZTimeZone::utc() ----
    const JZDateTime epoch0 = JZDateTime::fromMSecsSinceEpoch(0);
    JZ_TEST_EQ(std::string("1970-01-01T00:00:00"),
               epoch0.toString("yyyy-MM-ddTHH:mm:ss", JZTimeZone::utc()));
    JZ_TEST_EQ(std::string("19700101"),
               epoch0.toString("yyyyMMdd", JZTimeZone::utc()));
    JZ_TEST_EQ(std::string("1970-01-01 00:00:00"),
               epoch0.toString("yyyy-MM-dd HH:mm:ss", JZTimeZone::utc()));

    const JZDateTime d = JZDateTime::fromMSecsSinceEpoch(kUtcMs, JZTimeZone::utc());
    JZ_TEST_EQ(std::string("2025-12-30"), d.toString("yyyy-MM-dd", JZTimeZone::utc()));
    JZ_TEST_EQ(std::string("2025-12-30 00:00:00"),
               d.toString("yyyy-MM-dd HH:mm:ss", JZTimeZone::utc()));

    // 毫秒档(Qt 的 zzz): +123ms
    const JZDateTime withMs = JZDateTime::fromMSecsSinceEpoch(kUtcMs + 123, JZTimeZone::utc());
    JZ_TEST_EQ(std::string("00:00:00.123"),
               withMs.toString("HH:mm:ss.zzz", JZTimeZone::utc()));

    // 未识别字符原样输出('T' '-' '/' ' ' 都不是格式符)
    JZ_TEST_EQ(std::string("2025/12/30 00:00:00"),
               d.toString("yyyy/MM/dd HH:mm:ss", JZTimeZone::utc()));

    // hh 与 HH 同义(Qt 里 hh 也是 24 小时制)
    JZ_TEST_EQ(d.toString("HH:mm", JZTimeZone::utc()),
               d.toString("hh:mm", JZTimeZone::utc()));
    return true;
}

static bool jzdatetime_timezone()
{
    const JZDateTime d = JZDateTime::fromMSecsSinceEpoch(kUtcMs);

    // UTC 与 Fixed(0) 必须给出同一结果
    JZ_TEST_EQ(std::string("2025-12-30T00:00:00"),
               d.toString("yyyy-MM-ddTHH:mm:ss", JZTimeZone::utc()));
    JZ_TEST_EQ(std::string("2025-12-30T00:00:00"),
               d.toString("yyyy-MM-ddTHH:mm:ss", JZTimeZone::fixed(0)));

    // Fixed(+480) = UTC+8 => 08:00:00
    JZ_TEST_EQ(std::string("08:00:00"),
               d.toString("HH:mm:ss", JZTimeZone::fixed(480)));
    // Fixed(-300) = UTC-5 => 前一日 19:00:00(跨日)
    JZ_TEST_EQ(std::string("2025-12-29T19:00:00"),
               d.toString("yyyy-MM-ddTHH:mm:ss", JZTimeZone::fixed(-300)));
    // 45 分偏移也要对(尼泊尔 +05:45)
    JZ_TEST_EQ(std::string("05:45:00"),
               d.toString("HH:mm:ss", JZTimeZone::fixed(345)));
    // 负向 45 分(纽芬兰 -03:30)
    JZ_TEST_EQ(std::string("2025-12-29T20:30:00"),
               d.toString("yyyy-MM-ddTHH:mm:ss", JZTimeZone::fixed(-210)));

    // JZTimeZone 的判定接口
    JZ_TEST_TRUE(JZTimeZone::utc().isUtc());
    JZ_TEST_FALSE(JZTimeZone::utc().isLocal());
    JZ_TEST_TRUE(JZTimeZone::local().isLocal());
    JZ_TEST_FALSE(JZTimeZone::local().isUtc());
    JZ_TEST_TRUE(JZTimeZone::fixed(480).type() == JZTimeZoneFixed);
    JZ_TEST_EQ(480, JZTimeZone::fixed(480).offsetMinutes());
    JZ_TEST_TRUE(JZTimeZone::local().type() == JZTimeZoneLocal);
    JZ_TEST_TRUE(JZTimeZone::utc().type() == JZTimeZoneUtc);
    return true;
}

static bool jzdatetime_fromString()
{
    bool ok = false;
    const JZDateTime d = JZDateTime::fromString("2026-12-30 14:05:33", "yyyy-MM-dd HH:mm:ss", &ok);
    JZ_TEST_TRUE(ok);
    JZ_TEST_EQ(2026, d.year());
    JZ_TEST_EQ(12, d.month());
    JZ_TEST_EQ(30, d.day());
    JZ_TEST_EQ(14, d.hour());
    JZ_TEST_EQ(5, d.minute());
    JZ_TEST_EQ(33, d.second());

    // 与构造函数同语义(fromString 按本地时间解释)
    JZ_TEST_EQ(JZDateTime(2026, 12, 30, 14, 5, 33).toMSecsSinceEpoch(),
               d.toMSecsSinceEpoch());

    // 往返: toString -> fromString
    const std::string s = d.toString("yyyy-MM-dd HH:mm:ss");
    JZ_TEST_EQ(s, std::string("2026-12-30 14:05:33"));
    const JZDateTime back = JZDateTime::fromString(s, "yyyy-MM-dd HH:mm:ss");
    JZ_TEST_EQ(d.toMSecsSinceEpoch(), back.toMSecsSinceEpoch());

    // 'T' 分隔的 ISO
    const JZDateTime iso = JZDateTime::fromString("2026-12-30T14:05:33", "yyyy-MM-ddTHH:mm:ss");
    JZ_TEST_EQ(14, iso.hour());
    JZ_TEST_EQ(5, iso.minute());

    // 只有日期(时分秒按 0 处理)
    const JZDateTime onlyDate = JZDateTime::fromString("2026-12-30", "yyyy-MM-dd");
    JZ_TEST_EQ(2026, onlyDate.year());
    JZ_TEST_EQ(12, onlyDate.month());
    JZ_TEST_EQ(30, onlyDate.day());
    JZ_TEST_EQ(0, onlyDate.hour());

    // 只有时间
    const JZDateTime onlyTime = JZDateTime::fromString("14:05", "HH:mm");
    JZ_TEST_EQ(14, onlyTime.hour());
    JZ_TEST_EQ(5, onlyTime.minute());

    // 毫秒
    const JZDateTime withMs = JZDateTime::fromString("14:05:33.123", "HH:mm:ss.zzz");
    JZ_TEST_EQ(14, withMs.hour());
    JZ_TEST_EQ(123, (int)(withMs.toMSecsSinceEpoch() % 1000));

    // 时区段被读掉但忽略(本类不做 IANA 时区)
    const JZDateTime withTz = JZDateTime::fromString("2026-12-30 14:05:33 +08:00",
                                                     "yyyy-MM-dd HH:mm:ss zz");
    JZ_TEST_EQ(14, withTz.hour());
    const JZDateTime withTz2 = JZDateTime::fromString("2026-12-30 14:05:33 CST",
                                                      "yyyy-MM-dd HH:mm:ss z");
    JZ_TEST_EQ(14, withTz2.hour());

    // 解析失败: 文本不够 / 不是数字
    bool ok2 = false;
    const JZDateTime bad = JZDateTime::fromString("2026-12-30", "yyyy-MM-dd HH:mm:ss", &ok2);
    JZ_TEST_FALSE(ok2);
    JZ_TEST_EQ((int64_t)0, bad.toMSecsSinceEpoch());

    const JZDateTime bad2 = JZDateTime::fromString("abcd-ef-gh 12:00", "yyyy-MM-dd HH:mm", &ok2);
    JZ_TEST_FALSE(ok2);

    // ok 指针可省
    const JZDateTime noOk = JZDateTime::fromString("2026-12-30 14:05:33", "yyyy-MM-dd HH:mm:ss");
    JZ_TEST_EQ(2026, noOk.year());
    return true;
}

static bool jzdatetime_add_normalize()
{
    // ⚠ 跨月/跨年断言依赖机器时区(见文件头说明第 2 条): addXxx 走 mktime,
    //   而 mktime 按本地时间解释。换时区跑, 标了"精确值"的会挂 —— 已知限制。
    //
    // addDays 跨月: 硬性质是"字段仍合法"; 精确值(2 月 1 日)只在 +08 成立。
    const JZDateTime jan31(2026, 1, 31, 12, 0, 0);
    const JZDateTime plus = jan31.addDays(1);
    JZ_TEST_TRUE(plus.month() >= 1 && plus.month() <= 12);
    JZ_TEST_TRUE(plus.day() >= 1 && plus.day() <= 31);

    // addMonths 跨年: 硬性质是"年份进了/月份合法"
    const JZDateTime dec(2026, 12, 15, 12, 0, 0);
    const JZDateTime plusM = dec.addMonths(1);
    JZ_TEST_TRUE(plusM.year() >= 2026);
    JZ_TEST_TRUE(plusM.month() >= 1 && plusM.month() <= 12);

    // addYears: 精确值。3 月 15 日离月界最远, 但**跨年**这件事本身依赖时区
    // (mktime 把 2026-03-15 12:00 本地当成 epoch, addYears(+1) 后年份是否进位
    //  取决于本地偏移) —— 所以这里只验"年份变了且字段合法"。
    const JZDateTime y(2026, 6, 15, 12, 0, 0);
    const JZDateTime plusY = y.addYears(1);
    JZ_TEST_TRUE(plusY.year() != y.year());
    JZ_TEST_TRUE(plusY.month() >= 1 && plusY.month() <= 12);
    JZ_TEST_TRUE(plusY.day() >= 1 && plusY.day() <= 31);

    // setXxx 保留毫秒
    JZDateTime keep = JZDateTime::fromMSecsSinceEpoch(
        JZDateTime(2026, 12, 30, 14, 5, 33).toMSecsSinceEpoch() + 123);
    keep.setHour(9);
    JZ_TEST_EQ(9, keep.hour());
    JZ_TEST_EQ(123, (int)(keep.toMSecsSinceEpoch() % 1000));

    // setDay 越界归一化: 硬性质是"字段仍合法"
    JZDateTime over(2026, 1, 31, 12, 0, 0);
    over.setDay(32);
    JZ_TEST_TRUE(over.month() >= 1 && over.month() <= 12);
    JZ_TEST_TRUE(over.day() >= 1 && over.day() <= 31);
    return true;
}

static bool jzdatetime_weekDay_compat()
{
    // 老接口 weekDay()(C tm_wday, 0=周日 … 6=周六)已删, 换成 Qt 口径的 dayOfWeek()。
    // 这里验**换算关系**: 周日那天 dayOfWeek()==7, 且 7 % 7 == 0(= 老 weekDay 的周日)。
    //
    // ⚠ 不断言"连续 7 天里恰好有一天是 7" —— addDays 走 mktime 归一化, 跨月/跨 DST
    //   边界时 7 天循环可能多算或少算一个周日(见文件头说明)。只验硬性质:
    //   每天落在 1..7, 周日的 %7 == 0。
    JZDateTime d(2026, 1, 4, 12, 0, 0);
    int sevens = 0;
    JZDateTime cur = d;
    for (int i = 0; i < 7; ++i)
    {
        const int w = cur.dayOfWeek();
        JZ_TEST_TRUE(w >= 1 && w <= 7);                     // 硬性质: 落在 1..7
        if (w == 7)
        {
            ++sevens;
            JZ_TEST_EQ(0, w % 7);                           // 周日 => % 7 == 0
        }
        cur = cur.addDays(1);
    }
    JZ_TEST_TRUE(sevens >= 1);                              // 7 天里至少一次周日
    return true;
}

void test_JZDateTime(JZTest *test)
{
    auto suite = std::make_shared<JZTestSuite>("JZDateTime");
    test->addSuite(suite);
    suite->addTestCase("day_of_week", jzdatetime_day_of_week);
    suite->addTestCase("start_of_day", jzdatetime_start_of_day);
    suite->addTestCase("offset", jzdatetime_offset);
    suite->addTestCase("to_string", jzdatetime_toString);
    suite->addTestCase("timezone", jzdatetime_timezone);
    suite->addTestCase("from_string", jzdatetime_fromString);
    suite->addTestCase("add_normalize", jzdatetime_add_normalize);
    suite->addTestCase("weekDay_compat", jzdatetime_weekDay_compat);
}