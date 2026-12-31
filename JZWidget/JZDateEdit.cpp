// JZDateEdit —— 日期编辑框(对齐 Qt QDateEdit)。见 JZDateEdit.h 顶部说明。
//
// 已实现: setDate/date、范围夹取、setDisplayFormat、stepBy、dateChanged 信号;
//         **文本 -> 日期解析**(回车/失焦时走 JZDateTime::fromString);
//         **键盘上下微调**(Key_Up/Key_Down => stepBy ±1);
//         **滚轮微调**(wheelEvent => stepBy ±wheelDelta)。
// 仍缺: 弹出日历(要 JZCalendarWidget)。
#include "JZDateEdit.h"

#include "JZDateTime.h"
#include "JZKeyEvent.h"
#include "JZMouseEvent.h"

JZ_OBJECT_IMPL(JZDateEdit, JZLineEdit)

JZDateEdit::JZDateEdit(JZWidget* parent)
    : JZLineEdit(parent)
    , dateChanged(this)
{
    // Qt 的 QDateEdit 默认带一个初始日期(这里是"今天"); 调用方一般会显式 setDate。
    m_date = JZDateTime::currentDateTime();
    applyTextFromDate();

    // 单行框的回车/失焦都会发 sigEditingFinished => 在那里把文本解析回日期。
    connect(&sigEditingFinished, [this]() { commitEditText(); });

    // 用户每敲一个字符就尝试解析(Qt 的 QDateEdit 也是"边敲边校验")。
    // applyTextFromDate 写文本时 m_applyingText=true, onTextChanged 会跳过 ——
    // 否则 setDate -> setText -> sigTextChanged -> 解析 -> setDate 会成环。
    connect(&sigTextChanged, [this](const std::string& text) { onTextChanged(text); });
}

JZSize JZDateEdit::sizeHint() const
{
    // TODO(实现): 日期框通常比普通输入框窄一点/固定宽; 先直接沿用单行框的尺寸提示。
    return JZLineEdit::sizeHint();
}

// ---------------------------------------------------------------------------
// 日期 / 范围
// ---------------------------------------------------------------------------
JZDateTime JZDateEdit::clampToRange(const JZDateTime& d) const
{
    JZDateTime v = d;
    if (m_hasMin && v.toMSecsSinceEpoch() < m_min.toMSecsSinceEpoch())
        v = m_min;
    if (m_hasMax && v.toMSecsSinceEpoch() > m_max.toMSecsSinceEpoch())
        v = m_max;
    return v;
}

void JZDateEdit::setDate(const JZDateTime& d)
{
    const JZDateTime v = clampToRange(d);
    if (v.toMSecsSinceEpoch() == m_date.toMSecsSinceEpoch())
        return;   // 值没变不发信号(Qt 同口径)

    m_date = v;
    applyTextFromDate();
    dateChanged.emit(m_date);
}

JZDateTime JZDateEdit::date() const
{
    return m_date;
}

void JZDateEdit::setMinimumDate(const JZDateTime& d)
{
    m_min = d;
    m_hasMin = true;
    setDate(m_date);   // 新范围可能把当前值夹住
}

JZDateTime JZDateEdit::minimumDate() const
{
    return m_min;
}

bool JZDateEdit::hasMinimumDate() const
{
    return m_hasMin;
}

void JZDateEdit::setMaximumDate(const JZDateTime& d)
{
    m_max = d;
    m_hasMax = true;
    setDate(m_date);
}

JZDateTime JZDateEdit::maximumDate() const
{
    return m_max;
}

bool JZDateEdit::hasMaximumDate() const
{
    return m_hasMax;
}

void JZDateEdit::clearMinimumDate()
{
    m_hasMin = false;
}

void JZDateEdit::clearMaximumDate()
{
    m_hasMax = false;
}

// ---------------------------------------------------------------------------
// 格式 / 弹出日历 / 微调
// ---------------------------------------------------------------------------
void JZDateEdit::setDisplayFormat(const std::string& format)
{
    if (format.empty() || format == m_format)
        return;

    m_format = format;
    applyTextFromDate();
}

std::string JZDateEdit::displayFormat() const
{
    return m_format;
}

void JZDateEdit::setCalendarPopup(bool on)
{
    // TODO(实现): 真正做弹出日历需要 JZCalendarWidget(尚未做)。
    //   Qt 语义: 点击右侧按钮/下拉弹出月历, 选中的日期回写 setDate()。
    m_calendarPopup = on;
}

bool JZDateEdit::calendarPopup() const
{
    return m_calendarPopup;
}

void JZDateEdit::stepBy(int days)
{
    if (days == 0)
        return;
    setDate(m_date.addDays(days));
}

// ---------------------------------------------------------------------------
// 事件: 键盘上下 / 滚轮 / 失焦解析
// ---------------------------------------------------------------------------
void JZDateEdit::keyPressEvent(JZKeyEvent* event)
{
    if (event->isPress() && !event->ctrl() && !event->alt())
    {
        // Qt 的 QDateEdit: 上下键就是 ±1 天(Shift+上下 = ±1 月, 这里先不做)
        if (event->key() == JZKey::Key_Up)
        {
            stepBy(event->shift() ? -1 : 1);
            event->accept();
            return;
        }
        if (event->key() == JZKey::Key_Down)
        {
            stepBy(event->shift() ? 1 : -1);
            event->accept();
            return;
        }
    }
    JZLineEdit::keyPressEvent(event);
}

void JZDateEdit::wheelEvent(JZMouseEvent* event)
{
    if (event->wheelDelta() != 0)
    {
        stepBy(event->wheelDelta() > 0 ? 1 : -1);
        event->accept();   // 已消费, 不向父链冒泡(与 JZSpinBox 同口径)
        return;
    }
    JZLineEdit::wheelEvent(event);
}

void JZDateEdit::focusOutEvent(JZEvent* event)
{
    commitEditText();      // 失焦先把文本解析回日期
    JZLineEdit::focusOutEvent(event);
}

// ---------------------------------------------------------------------------
// 内部
// ---------------------------------------------------------------------------
void JZDateEdit::applyTextFromDate()
{
    m_applyingText = true;
    setText(m_date.toString(m_format));
    m_applyingText = false;
}

void JZDateEdit::commitEditText()
{
    const std::string text = this->text();
    if (text.empty())
        return;

    bool ok = false;
    const JZDateTime parsed = JZDateTime::fromString(text, m_format, &ok);
    if (!ok)
    {
        // 解析不出来(键入了乱七八糟的内容): 把文本改回 m_date 的显示, 不发信号。
        applyTextFromDate();
        return;
    }

    // 只取日期部分: 用户键入的时分秒对"日期框"没意义(QDateEdit 也只存日期)。
    // 做法: 用解析出的 y/m/d 重建一个 00:00:00 的对象。
    const JZDateTime dayOnly(parsed.year(), parsed.month(), parsed.day(), 0, 0, 0);
    setDate(dayOnly);
}

void JZDateEdit::onTextChanged(const std::string& text)
{
    if (m_applyingText)
        return;                       // applyTextFromDate 写的, 不是用户敲的
    if (text.empty())
        return;                       // 清空时不动日期(Qt 同口径)
    commitEditText();
}