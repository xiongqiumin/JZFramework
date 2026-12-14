#ifndef JZ_WIDGET_RADIO_BUTTON_H_
#define JZ_WIDGET_RADIO_BUTTON_H_
#include "JZWidget.h"
#include "JZSignal.h"

class JZFRAMEWORK_API JZRadioButton : public JZWidget
{
    JZ_OBJECT_DECLARE(JZRadioButton)

public:
    explicit JZRadioButton(JZWidget* parent = nullptr);
    JZRadioButton(const std::string& text, JZWidget* parent = nullptr);

    JZSize sizeHint() const override;
    JZSize minimumSizeHint() const override;
    void setText(const std::string& text);
    std::string text() const;

    bool isChecked() const override;
    void setChecked(bool on) override;
    bool isCheckable() const override { return true; }

    // ---- AI 语义 ----
    std::string aiText() const override { return m_text; }
    bool aiChecked() const override { return m_checked; }
    std::vector<JZAiAction> aiActions() const override { return {{"click", ""}}; }

    // 消费的样式属性: 基类盒子 + 文字色 (能力查询, 故为 public)
    std::vector<std::string> styleProps() const override;

jz_signals:
    JZSigVoid sigToggled;   // 选中时触发

protected:
    void paintEvent(JZPainterEvent* event) override;

    // UA 默认外观: 盒子无底色/边框, 指示器与文字色见 uaStyleFor / uaStyle
    JZStyleSet uaStyle() const override;
    JZStyleSet uaStyleFor(const std::string& part) const override;

    void mousePressEvent(JZMouseEvent* event) override;
    void mouseReleaseEvent(JZMouseEvent* event) override;

    bool m_checked = false;
    bool m_pressed = false;
    std::string m_text;
};

#endif
