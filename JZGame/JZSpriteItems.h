#ifndef JZ_GAME_SPRITE_ITEMS_H_
#define JZ_GAME_SPRITE_ITEMS_H_
#pragma once

#include "JZColor.h"
#include "JZFont.h"
#include "JZPixmap.h"
#include "JZSprite.h"

#include <string>

class JZPainter;

// ============================================================================
// 图元族 (基础图元集中在本文件; 每个类都是独立的可替换类型, 只是不再一文件一类)。
//
//   QGraphicsItem                 -> JZSprite          (抽象基类, 见 JZSprite.height())
//   QAbstractGraphicsShapeItem    -> JZShapeSprite     (抽象: 填充色 + 描边)
//   QGraphicsRectItem             -> JZRectSprite
//   QGraphicsEllipseItem          -> JZEllipseSprite
//   QGraphicsLineItem             -> JZLineSprite      (精确形状 = capsule)
//   QGraphicsPixmapItem           -> JZPixmapSprite    (单张纹理)
//   QGraphicsSimpleTextItem       -> JZTextSprite      (单行文字)
//   QGraphicsItem + 控制器        -> JZAnimatedSprite  (图集序列 + 命名动作, 单独文件)
//
// 为什么不再用"一个类 + shape 枚举 + texture 字段": 那样会出现 texture 与 color
// 同时有效、borderWidth 对贴图无意义之类的无效组合; 拆开后每个类只带自己的字段
// (纯色弹不再背 16B 的 shared_ptr)。
// ============================================================================

// ---- 程序化形状的共同基类: 只有填充 + 描边 ----
class JZGAME_API JZShapeSprite : public JZSprite
{
public:
    JZColor color = JZColor::White;        // 填充色 (Qt: brush)
    JZColor borderColor = JZColor::Black;  // 描边色 (Qt: pen color)
    int borderWidth = 0;                   // 0 = 不描边

protected:
    // 按当前尺寸/锚点画填充 + 可选描边 (ellipse=true 画椭圆, 否则画矩形)。
    void paintShape(JZPainter* painter, bool ellipse) const;
};

// ---- 矩形 (地格高亮 / 血条 / 选中框 / UI 色块) ----
class JZGAME_API JZRectSprite : public JZShapeSprite
{
protected:
    void onDraw(JZPainter* painter) const override;
};

// ---- 椭圆 (w==h 即圆; 弹丸 / 范围圈 / 光环) ----
class JZGAME_API JZEllipseSprite : public JZShapeSprite
{
protected:
    void onDraw(JZPainter* painter) const override;
};

// ---- 线段 (激光 / 连线 / 攻击指示): 端点用**局部坐标**, 原点是锚点 ----
// 精确形状是 capsule(端点 A, 端点 B, lineWidth/2), 会跟随 rotation/scale/flipX。
class JZGAME_API JZLineSprite : public JZSprite
{
public:
    double x1 = -16, y1 = 0;   // 起点 (局部)
    double x2 = 16, y2 = 0;    // 终点 (局部)
    JZColor color = JZColor::White;
    int lineWidth = 2;

    JZShape2D shapeWorld() const override;
    JZRectF body() const override;   // 端点胶囊的外接框 (锚点中心 AABB 会漏粗筛)

protected:
    void onDraw(JZPainter* painter) const override;
    void effectiveSize(double& w, double& h) const override;
};

// ---- 单张纹理 (Boss / 座机 / 静态贴图) ----
// 纹理按值持 JZPixmap (内部 shared_ptr): 同一张图上千个精灵 = 引用计数 +1,
// drawPixmap 走预转 PARGB, 每发子弹零逐像素开销。
class JZGAME_API JZPixmapSprite : public JZSprite
{
public:
    JZPixmap texture;   // 空 = 不画 (要程序化图形请换 JZRectSprite/JZEllipseSprite)

protected:
    void onDraw(JZPainter* painter) const override;
    void effectiveSize(double& w, double& h) const override;   // 退到纹理原始尺寸
};

// ---- 单行文字 (伤害数字 / 城名 / 单位标签) ----
// width/height <= 0 时用字体度量自动取尺寸; 换行/富文本不在这里 (归控件层)。
class JZGAME_API JZTextSprite : public JZSprite
{
public:
    // 文字默认按内容自适应尺寸 (width/height = 0 => effectiveSize 用字体度量)。
    JZTextSprite()
    {
        width = 0;
        height = 0;
    }

    std::string text;
    JZFont font;
    JZColor color = JZColor::White;

protected:
    void onDraw(JZPainter* painter) const override;
    void effectiveSize(double& w, double& h) const override;
};

#endif // !JZ_GAME_SPRITE_ITEMS_H_
