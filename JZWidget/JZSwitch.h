#ifndef JZ_WIDGET_SWITCH_H_
#define JZ_WIDGET_SWITCH_H_
#include "JZWidget.h"
#include "JZSignal.h"

class JZFRAMEWORK_API JZSwitch : public JZWidget
{
    JZ_OBJECT_DECLARE(JZSwitch)

public:
    explicit JZSwitch(JZWidget* parent = nullptr);

    JZSize sizeHint() const override;
    JZSize minimumSizeHint() const override;
    void setState(bool on);
    bool isOn() const;

    // 可选中控件协议 (见 JZWidget / JZButtonGroup): 开关以 setState/isOn 表达"选中"
    bool isCheckable() const override { return true; }
    bool isChecked() const override { return m_on; }
    void setChecked(bool on) override;

    // ---- AI 语义 ----
    bool aiChecked() const override { return m_on; }
    std::vector<JZAiAction> aiActions() const override { return {{"click", ""}}; }

jz_signals:
    JZSigBool sigToggled;

protected:
    void paintEvent(JZPainterEvent* event) override;

    // UA 默认外观: 盒子无底色/边框, 轨道/滑块色见 uaStyleFor
    JZStyleSet uaStyle() const override;
    JZStyleSet uaStyleFor(const std::string& part) const override;

    void mousePressEvent(JZMouseEvent* event) override;
    void mouseReleaseEvent(JZMouseEvent* event) override;

private:
    bool m_on = false;
    bool m_pressed = false;
};

#endif
