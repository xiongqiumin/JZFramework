#ifndef JZ_WIDGET_BAR_H_
#define JZ_WIDGET_BAR_H_
#include "JZWidget.h"

class JZFRAMEWORK_API JZProgressBar : public JZWidget
{
    JZ_OBJECT_DECLARE(JZProgressBar)

public:
    explicit JZProgressBar(JZWidget* parent = nullptr);

    JZSize sizeHint() const override;
    void setRange(int32_t min, int32_t max);
    void setValue(int32_t v, bool anim = false);
    int32_t value() const;

    // 消费的样式属性: 基类盒子 + 百分比文字色 (能力查询, 故为 public)
    std::vector<std::string> styleProps() const override;

protected:
    void paintEvent(JZPainterEvent* event) override;

    // UA 默认外观: 凹槽底色/边框/圆角 + 文字色, 填充段见 uaStyleFor
    JZStyleSet uaStyle() const override;
    JZStyleSet uaStyleFor(const std::string& part) const override;

private:
    int32_t m_min = 0;
    int32_t m_max = 100;
    int32_t m_value = 0;
};

#endif
