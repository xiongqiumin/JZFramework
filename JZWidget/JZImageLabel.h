#ifndef JZ_WIDGET_IMAGE_H_
#define JZ_WIDGET_IMAGE_H_
#include "JZWidget.h"
#include "JZImage.h"

class JZFRAMEWORK_API JZImageLabel : public JZWidget
{
    JZ_OBJECT_DECLARE(JZImageLabel)

public:
    explicit JZImageLabel(JZWidget* parent = nullptr);

    JZSize sizeHint() const override;
    void setImage(const JZImage& img);
    JZImage image() const;

    // 图片在内容区 (border+padding 内缩) 里的缩放策略, 默认 Stretch = 旧行为(拉伸铺满)。
    enum class ScaleMode {
        Stretch = 0,                  // 无视宽高比, 铺满内容区
        KeepAspectRatio = 1,          // 等比缩放到完全放进内容区 (Fit, 可能留白)
        KeepAspectRatioByExpanding = 2, // 等比放大到覆盖内容区 (Fill, 超出部分裁剪)
        Original = 3,                 // 原始像素尺寸 (再乘 scale)
        Tile = 4,                     // 原始尺寸平铺 (再乘 scale)
    };
    void setScaleMode(ScaleMode mode);
    ScaleMode scaleMode() const;

    // 0=左 1=中 2=右 (垂直方向始终居中); 对 Fit/原始尺寸/填充的留白分配生效。
    void setAlign(int align);
    int align() const;

    // 缩放倍率 (倍): 1.0=原大, 2.0=两倍; <=0 视为自动(=1.0)。
    void setScale(double scale);
    double scale() const;
    void setRotation(int32_t angle);
    void setPivot(int x, int y);

protected:
    void paintEvent(JZPainterEvent* event) override;

    // UA 默认外观 (等价原来的硬编码): #EEEEEE 占位底 + #AAAAAA 1px 边框
    JZStyleSet uaStyle() const override;

private:
    JZImage m_image;
    ScaleMode m_scaleMode = ScaleMode::Stretch;
    int m_align = 1;
    double m_scale = 1.0;
};

#endif
