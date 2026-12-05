#ifndef JZ_GAME_SPRITE_H_
#define JZ_GAME_SPRITE_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZRectF.h"
#include "JZShape2D.h"

#include <memory>
#include <utility>
#include <vector>

class JZPainter;

// ============================================================================
// JZSprite: 图元基类, 对齐 Qt 的 QGraphicsItem (抽象, 不能直接实例化)。
//
// 只留所有图元共有的东西: 变换 / 可见性 / 绘制顺序 / 尺寸 / 碰撞 / 每帧推进。
// "画什么" 交给子类 —— 与 Qt 的图元族一一对应:
//
//   QGraphicsItem                 -> JZSprite          (抽象: 变换 + 碰撞 + draw 模板)
//   QAbstractGraphicsShapeItem    -> JZShapeSprite     (抽象: 填充色 + 描边)
//   QGraphicsRectItem             -> JZRectSprite
//   QGraphicsEllipseItem          -> JZEllipseSprite
//   QGraphicsPixmapItem           -> JZPixmapSprite    (单张纹理)
//   QGraphicsItem + 控制器        -> JZAnimatedSprite  (图集序列动画 + 命名动作)
//
// 为什么不把 texture / shape 枚举塞回基类: 那正是"一个类 + 开关字段"的联合体,
// 会出现 texture 与 color 同时有效、borderWidth 对贴图无意义这类无效组合;
// 拆开后每个子类只带自己的字段 (纯色弹不再背 16B 的 shared_ptr)。
//
// draw() 非虚 (模板方法): save -> 父变换 -> 本地变换 -> behind 子 -> onDraw -> 普通子 -> restore。
// z 只排同父子项; 父所在层/父 z 决定整棵子树相对其它根节点的先后。
// ============================================================================
class JZGAME_API JZSprite
{
public:
    JZ_DISABLE_COPY(JZSprite)
    JZSprite() = default;
    virtual ~JZSprite();   // 多态基类: 虚析构 (派生类经 unique_ptr<JZSprite> 删除)

    // ---- 变换 ----
    double x = 0;          // 世界坐标 (锚点所在位置)
    double y = 0;
    double rotation = 0;   // 度, 屏幕顺时针为正
    double scaleX = 1;     // 缩放 (绕锚点)
    double scaleY = 1;
    double anchorX = 0.5;  // 锚点 0..1 (0.5,0.5 = 中心; 0,0 = 左上角)
    double anchorY = 0.5;
    // 水平镜像 (等价 Cocos2d setFlippedX / Godot flip_h / Unity flipX):
    // 与 scaleX 语义分开 —— 翻转只改朝向, 不改变缩放, 也不会把锚点一起翻过去。
    bool flipX = false;

    // ---- 尺寸 (逻辑单位) ----
    // width/height > 0 为显示尺寸; <=0 时 draw() 不画 (个别子类如文字可自定义有效尺寸)。
    double width = 16;
    double height = 16;

    // ---- 通用外观状态 ----
    double alpha = 1.0;              // 0..1 整体不透明度 (所有子类都生效)
    bool visible = true;
    // 绘制顺序 (纵深): 大者后画 = 在上层; 同 z 保持加入顺序。
    // 只用于排序**同一父节点下的兄弟**; 最终顺序由层+父子树递归决定。
    // 父先画, 然后按 z 递归画子; 若子 stackBehindParent=true, 则该子画在父后面。
    double z = 0;
    bool stackBehindParent = false;

    // ---- 父子节点 (对齐 QGraphicsItem 的相对坐标语义) ----
    // 父拥有子; 子的 x/y/rotation/scale/flip 都叠加在父变换之后。
    // 子不应再加入 JZSpriteLayer, 否则会被画两次。
    JZSprite* parent() const { return m_parent; }
    bool hasParent() const { return m_parent != nullptr; }
    size_t childCount() const { return m_children.size(); }

    template <class T = JZSprite, class... A>
    T& createChild(A&&... a)
    {
        std::unique_ptr<T> child(new T(std::forward<A>(a)...));
        T& ref = *child;
        adoptChild(std::move(child));
        return ref;
    }

    void adoptChild(std::unique_ptr<JZSprite> child);
    // 解除父子关系并返回所有权; unknown = 空。
    std::unique_ptr<JZSprite> takeChild(const JZSprite* child);
    void removeChild(const JZSprite* child);
    void clearChildren();

    template <class F>
    void forEachChild(F&& f) const
    {
        for (const auto& child : m_children)
            f(*child);
    }

    // 绘制到 painter (通常由 JZGameScene::draw 批量调用; 也可单独画)。
    // **非虚**: 统一做 save/变换/restore 后调虚钩子 onDraw (模板方法模式)。
    void draw(JZPainter* painter) const;

    // 推进整棵子树: 先自己再子。JZSpriteLayer 走这个入口。
    void advanceTree(double dt)
    {
        advance(dt);
        for (const auto& child : m_children)
            child->advanceTree(dt);
    }

    // 逻辑步回调 (JZSpriteLayer::advanceAnimations 每帧调一次)。
    // 基类默认空; 需要推进状态的子类重写 (见 JZAnimatedSprite)。
    virtual void advance(double dt) { (void)dt; }

    // 世界坐标 AABB (按四角映射, 含父链变换; 旋转时取四角外接框)。
    // 会考虑 flipX 与负 scale 的镜像方向, 与 draw() 画的矩形一致。
    // 虚: 线段等精确形状与锚点中心 AABB 不一致的图元要自己覆盖, 否则粗筛会漏。
    virtual JZRectF body() const;

    // 以精灵当前位置为中心的碰撞体 (玩家判定点: 比贴图小一圈)
    JZRectF centeredBody(double w, double h) const
    {
        return JZRectF::fromCenter(x, y, w, h);
    }

    // ---- 碰撞: 两层 (对齐 Qt 的 boundingRect + shape) ----
    // body() 粗筛 (永远矩形, 便宜) → shapeWorld() 精确 (只在粗筛命中后才用)。
    // hitRadius > 0: 精确形状 = 以锚点为圆心、半径 hitRadius*scale 的圆
    //   (子弹/单位/判定点最常用, 不用为此写子类); 0 = 退回 body() 的矩形。
    // 需要胶囊/多边形时重写 shapeWorld() (激光 = capsule(A, B, 线宽/2))。
    double hitRadius = 0;

    virtual JZShape2D shapeWorld() const;
    virtual bool hitTest(double wx, double wy) const
    {
        return shapeWorld().containsPoint(wx, wy);
    }
    // 两个精灵是否相交 (先 AABB 粗筛, 再精确形状)。
    bool collidesWith(const JZSprite& other) const;

protected:
    // 外观钩子 (纯虚): 进入时 painter 已完成 translate(x,y) -> rotate -> scale -> flip,
    // **局部原点落在锚点处**。子类按 anchorX/Y 把几何左上角对齐到锚点
    // (中心锚 (0.5,0.5) 直接以 (0,0) 为中心画)。
    virtual void onDraw(JZPainter* painter) const = 0;

    // 有效绘制尺寸: 默认 width/height; 贴图/动画子类重写 (退到纹理/帧尺寸)。
    virtual void effectiveSize(double& w, double& h) const;

private:
    void drawChildren(JZPainter* painter, bool behind) const;
    // 当前精灵局部点映射到父坐标系 (含自己的 x/y/旋转/缩放/翻转), 父再递归映射。
    void applyToParent(double& lx, double& ly) const;
    double worldScaleFactor() const;

    JZSprite* m_parent = nullptr;
    std::vector<std::unique_ptr<JZSprite>> m_children;
    mutable std::vector<const JZSprite*> m_childDrawList;
};

#endif // !JZ_GAME_SPRITE_H_
