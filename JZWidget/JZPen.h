#ifndef JZ_PEN_H_
#define JZ_PEN_H_
#include "JZColor.h"

#include <vector>

// 画笔: 颜色 + 线宽 + 线型 + 端点/连接样式。语义对齐 Qt QPen。
// 只携带描述, 真正的原生笔对象 (D2D 的 brush + stroke style) 由渲染后端按此描述缓存创建。
class JZFRAMEWORK_API JZPen
{
public:
    // 线型 (对齐 Qt::PenStyle)
    enum Style {
        Solid = 0,    // 实线
        Dash,         // 虚线   ------
        Dot,          // 点线   ......
        DashDot,      // 点划线 -.-.-.
        DashDotDot,   // 双点划线 -..-..-
        CustomDash    // 自定义 (见 setDashPattern)
    };

    // 端点 (对齐 Qt::PenCapStyle)
    enum Cap {
        FlatCap = 0,  // 齐平: 恰好到端点
        SquareCap,    // 方帽: 超出半个线宽
        RoundCap      // 圆帽
    };

    // 连接 (对齐 Qt::PenJoinStyle)
    enum Join {
        MiterJoin = 0, // 尖角
        BevelJoin,     // 斜切
        RoundJoin      // 圆角
    };

    JZPen() = default;
    JZPen(const JZColor& color, int width = 1);
    JZPen(const JZColor& color, int width, Style style);

    void setColor(const JZColor& color);
    JZColor color() const;

    void setWidth(int width);
    int width() const;

    void setStyle(Style style);
    Style style() const;

    // 自定义虚线模式: 依次 "实长, 空长, 实长, ...", 单位是**线宽倍数**
    // (与 Qt::setDashPattern 同口径, 所以线宽变了图案跟着缩放)。
    // 非正值会被夹到 0.01 (D2D 不接受 0/负); 调用本接口会自动切到 CustomDash。
    void setDashPattern(const std::vector<double>& pattern);
    const std::vector<double>& dashPattern() const;

    void setCapStyle(Cap cap);
    Cap capStyle() const;

    void setJoinStyle(Join join);
    Join joinStyle() const;

    // 尖角连接超出多少倍线宽就改斜切 (默认 10, 同 Qt::miterLimit); 仅 MiterJoin 生效。
    void setMiterLimit(double limit);
    double miterLimit() const;

private:
    JZColor m_color;
    int m_width = 1;
    Style m_style = Solid;
    Cap m_cap = FlatCap;
    Join m_join = MiterJoin;
    double m_miterLimit = 10.0;
    std::vector<double> m_dash;
};

#endif // JZ_PEN_H_
