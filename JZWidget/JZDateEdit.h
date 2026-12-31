#ifndef JZ_DATE_EDIT_H_
#define JZ_DATE_EDIT_H_

#include "JZLineEdit.h"
#include "JZDateTime.h"

// ==================== 日期编辑框 (对齐 Qt QDateEdit) ====================
// 底子是 JZLineEdit(单行编辑/输入法/绘制都现成), 日期模型是本类里的一个 JZDateTime。
//
// 已实现:
//   * setDate/date、setMinimumDate/setMaximumDate(+has/clear)、setDisplayFormat、
//     stepBy(编程接口)、dateChanged 信号(值真变了才发);
//   * **文本 -> 日期解析**: 键入 "2026-10-04" 后回车/失焦, 走
//     JZDateTime::fromString(text, displayFormat) 回写 m_date(2026-10-19 补齐,
//     此前 JZDateTime 没有 fromString, 见 JZDateTime.h);
//   * **键盘上下微调**: Key_Up/Key_Down => stepBy(±1);
//   * **滚轮微调**: wheelEvent => stepBy(±wheelDelta)。
//
// 仍留 TODO 的:
//   * 弹出日历(calendarPopup): 需要 JZCalendarWidget, 尚未做 ⇒ setCalendarPopup 只记状态。
//
// 为什么先把接口立起来: BTEServer 的 BTEServer.ui 里有 2 个 QDateEdit("从/至"时间查询), TS 移植时
// 因为"引擎没有日期控件"被转换器降级成 LineEdit(见 BTEServer.ui.report.txt), setDate()/date()
// 这些调用点只能靠兼容层兜。C++ 版 bteserver 照原版 C++ 写, 所以类要先在。
//
// 用法(照 Qt 写就行):
//     auto* ed = new JZDateEdit(parent);
//     ed->setDisplayFormat("yyyy-MM-dd");
//     ed->setDate(JZDateTime(2026, 10, 4));
//     connect(&ed->dateChanged, this, &Xxx::onDateChanged);
class JZFRAMEWORK_API JZDateEdit : public JZLineEdit
{
    JZ_OBJECT_DECLARE(JZDateEdit)

public:
    explicit JZDateEdit(JZWidget* parent = nullptr);

    JZSize sizeHint() const override;

    // ---- 日期 ----
    void setDate(const JZDateTime& d);
    JZDateTime date() const;

    // ---- 范围: Qt 的 setMinimumDate/setMaximumDate。默认未设置(不做夹取) ----
    void setMinimumDate(const JZDateTime& d);
    JZDateTime minimumDate() const;
    bool hasMinimumDate() const;

    void setMaximumDate(const JZDateTime& d);
    JZDateTime maximumDate() const;
    bool hasMaximumDate() const;

    void clearMinimumDate();
    void clearMaximumDate();

    // ---- 显示格式: 与 Qt 同名同义("yyyy-MM-dd"), 字母表沿用 JZDateTime::toString 的口径 ----
    void setDisplayFormat(const std::string& format);
    std::string displayFormat() const;

    // ---- 弹出日历(Qt: setCalendarPopup)。JZCalendarWidget 还没做 ⇒ 现在只记录状态 ----
    void setCalendarPopup(bool on);
    bool calendarPopup() const;

    // ---- 微调(对应 Qt 的键盘上下/滚轮): 正数往后, 负数往前 ----
    void stepBy(int days);

jz_signals:
    JZSigDateTime dateChanged;   // 日期真的变了才发(值相同不发)

protected:
    // 按 displayFormat 把 m_date 写进文本框
    void applyTextFromDate();
    // 夹到 [min,max](未设置的一边不夹)
    JZDateTime clampToRange(const JZDateTime& d) const;

    // ---- 事件入口(Qt 的 QDateEdit 也有这几条) ----
    // 键盘上下 => stepBy(±1); 滚轮 => stepBy(±wheelDelta); 其余交回 JZLineEdit。
    void keyPressEvent(JZKeyEvent* event) override;
    void wheelEvent(JZMouseEvent* event) override;
    // 失焦/回车时把文本框里的内容解析回 m_date(解析不出来就回退成当前日期)
    void focusOutEvent(JZEvent* event) override;

private:
    // 把文本框当前内容按 displayFormat 解析成日期并 setDate。
    // 解析失败: 回退成 applyTextFromDate()(把文本改回 m_date 的显示), 不发信号。
    void commitEditText();
    // sigTextChanged 的槽: 用户真的改了文本才解析(m_applyingText 期间跳过)。
    void onTextChanged(const std::string& text);

    JZDateTime m_date;
    JZDateTime m_min;
    JZDateTime m_max;
    bool m_hasMin = false;
    bool m_hasMax = false;
    std::string m_format = "yyyy-MM-dd";
    bool m_calendarPopup = false;
    bool m_applyingText = false;   // applyTextFromDate 期间抑制 sigTextChanged 回环
};

#endif // !JZ_DATE_EDIT_H_