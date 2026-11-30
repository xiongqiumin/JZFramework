#ifndef JZ_BRUSH_H_
#define JZ_BRUSH_H_
#include "JZGlobal.h"
#include "JZColor.h"
#include "JZPoint.h"
#include "JZPixmap.h"

#include <cstdint>
#include <memory>
#include <vector>

// 渐变停靠点: pos 为 0..1 的位置 (越界会被夹紧), color 自带 alpha 且与画刷不透明度相乘。
struct JZFRAMEWORK_API JZGradientStop
{
    double pos = 0.0;
    JZColor color;

    JZGradientStop() = default;
    JZGradientStop(double p, const JZColor& c) : pos(p), color(c) {}
};

// 画刷: 纯色 / 线性渐变 / 径向渐变 / 纹理平铺。语义对齐 Qt QBrush。
// 只携带描述 (不含设备资源), 由渲染后端按描述创建并缓存原生刷子。
//
// 坐标约定: 渐变的起点/终点、圆心/半径、纹理原点都是**控件本地坐标**
// (与 drawXxx 一致), 因此会和图元一起被 painter 的变换矩阵缩放/旋转。
class JZFRAMEWORK_API JZBrush
{
public:
    static constexpr uint8_t kOpaCover = 255;

    enum Style {
        Solid = 0,      // 纯色
        LinearGradient, // 线性渐变
        RadialGradient, // 径向 (椭圆) 渐变
        Texture         // 纹理平铺
    };

    JZBrush() = default;
    JZBrush(const JZColor& color, uint8_t opa = kOpaCover);

    // ---- 纯色 ----
    void setColor(const JZColor& color);   // 同时把 style 复位成 Solid
    JZColor color() const;                 // 渐变/纹理时返回兜底色 (首个停靠点色; 纹理为白色)

    void setOpacity(uint8_t opa);
    uint8_t opacity() const;

    Style style() const;
    void setStyle(Style style);   // 从渐变/纹理切回纯色用它 (或直接 setColor)

    // ---- 线性渐变: 从 from 到 to, stops 至少要 2 个 (少于 2 个时调用被忽略) ----
    void setLinearGradient(const JZPoint& from, const JZPoint& to,
                           const std::vector<JZGradientStop>& stops);
    // ---- 径向渐变: 圆心 + 椭圆半径 ----
    void setRadialGradient(const JZPoint& center, double rx, double ry,
                           const std::vector<JZGradientStop>& stops);

    const JZPoint& gradientFrom() const;
    const JZPoint& gradientTo() const;
    const JZPoint& gradientCenter() const;
    double gradientRadiusX() const;
    double gradientRadiusY() const;
    const std::vector<JZGradientStop>& gradientStops() const;

    // ---- 纹理平铺: 源图按本地坐标 1:1 平铺 (配合 painter 的 scale 可放大图案) ----
    void setTexture(const JZPixmap& pixmap);
    JZPixmap texture() const;

private:
    JZColor m_color;
    uint8_t m_opa = kOpaCover;
    Style m_style = Solid;

    JZPoint m_from;
    JZPoint m_to;
    JZPoint m_center;
    double m_rx = 0.0;
    double m_ry = 0.0;
    std::vector<JZGradientStop> m_stops;

    std::shared_ptr<JZPixmapData> m_texture;
};

#endif // JZ_BRUSH_H_
