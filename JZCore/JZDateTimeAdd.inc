// ============================================================================
// JZDateTime::addXxx —— 增量版(setXxx 的兄弟)
// ============================================================================
// 语义与 setXxx 相同: 保留毫秒, 改一个字段后由 mktime 归一化越界字段
// (addDays(40) 会自动进到下个月)。
// ⚠ addXxx 是 const 成员函数, 而 m_time 在 protected 段 —— 直接写
//   m_time = ... 会被 MSVC 判成"通过 const 成员引用改写"(C3490),
//   所以用 const_cast<JZDateTime*>(this)->m_time 绕开。
#define JZ_DATETIME_ADD(field, amount)                                  \
    do {                                                                \
        const int ms = (int)(m_time % 1000);                            \
        tm t = localTmOf((time_t)msecsToSecs(m_time));                  \
        t.field += (amount);                                            \
        const_cast<JZDateTime *>(this)->m_time = tmToMSecs(t) + ms;     \
    } while (0)

JZDateTime JZDateTime::addYears(int years) const
{
    JZDateTime dt = *this;
    JZ_DATETIME_ADD(tm_year, years);
    return dt;
}
JZDateTime JZDateTime::addMonths(int months) const
{
    JZDateTime dt = *this;
    JZ_DATETIME_ADD(tm_mon, months);
    return dt;
}
JZDateTime JZDateTime::addDays(int days) const
{
    JZDateTime dt = *this;
    JZ_DATETIME_ADD(tm_mday, days);
    return dt;
}
JZDateTime JZDateTime::addHours(int hours) const
{
    JZDateTime dt = *this;
    JZ_DATETIME_ADD(tm_hour, hours);
    return dt;
}
JZDateTime JZDateTime::addMinutes(int minutes) const
{
    JZDateTime dt = *this;
    JZ_DATETIME_ADD(tm_min, minutes);
    return dt;
}
JZDateTime JZDateTime::addSeconds(int seconds) const
{
    JZDateTime dt = *this;
    JZ_DATETIME_ADD(tm_sec, seconds);
    return dt;
}

#undef JZ_DATETIME_ADD