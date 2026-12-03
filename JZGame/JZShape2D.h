#ifndef JZ_GAME_SHAPE2D_H_
#define JZ_GAME_SHAPE2D_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZRectF.h"
#include "JZPoint.h"

// ============================================================================
// JZShape2D: 精确碰撞形状 (世界坐标), 对齐 Qt 的 QGraphicsItem::shape()。
//
// 分工与 Qt 一致, 分两层:
//   * JZSprite::body()    = boundingRect (粗筛, 永远是矩形, 便宜);
//   * JZShape2D           = shape (精确, 只在粗筛命中后才用)。
//
// 只覆盖 Rect / Circle / Capsule 三种 —— 弹幕/战棋里的 95% 用例。
// 曲线轮廓 (任意多边形/星形) 先 flatten 成折线, 之后再加 Polygon 分支, 别在
// 这里引入通用路径 (每次查询都要 flatten, 旋转缩放还缓存不了)。
// ============================================================================
struct JZGAME_API JZShape2D
{
    enum Kind { Rect, Circle, Capsule };

    Kind kind = Rect;
    double cx = 0.0, cy = 0.0;   // Rect: 中心; Circle: 圆心; Capsule: 端点 A
    double hw = 0.0, hh = 0.0;   // Rect 半宽/半高
    double r = 0.0;              // Circle / Capsule 半径
    double bx = 0.0, by = 0.0;   // Capsule 端点 B (A = cx,cy)

    static JZShape2D rect(const JZRectF& b);
    static JZShape2D rect(double cx, double cy, double hw, double hh);
    static JZShape2D circle(double cx, double cy, double r);
    static JZShape2D capsule(double ax, double ay, double bx, double by, double r);

    // 形状的外接矩形 (与 JZSprite::body() 同口径, 用于粗筛/剔除)。
    JZRectF bounds() const;

    bool containsPoint(double x, double y) const;
    bool intersects(const JZShape2D& other) const;

    // 平移整个形状 (Capsule 两个端点一起移)。物理移动接口的基础操作。
    void translate(double dx, double dy);
};

#endif // !JZ_GAME_SHAPE2D_H_
