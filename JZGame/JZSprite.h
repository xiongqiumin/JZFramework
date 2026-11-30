#ifndef JZ_GAME_SPRITE_H_
#define JZ_GAME_SPRITE_H_
#pragma once

#include "JZGameGlobal.h"   // JZGAME_API
#include "JZAnimClip.h"
#include "JZSpriteAction.h"
#include "JZBody.h"
#include "JZColor.h"
#include "JZPixmap.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

class JZPainter;

// ============================================================================
// JZSprite: 可继承的轻量精灵 (多态基类)。
//
// 2026-10-12: 从"纯值语义"改为"可继承"—— 用户要子类化定制绘制。取舍:
//   * **draw() 非虚 (模板方法)**: save -> translate/rotate/scale -> onDraw -> restore
//     全在基类, 子类只重写 onDraw 换外观, 不可能弄坏 save/restore 平衡或变换顺序。
//   * **onDraw() 虚钩子**: 默认实现 = 纹理(drawPixmap) / 程序化 Rect/Ellipse;
//     子类重写即整体替换 (进入时局部原点已落在**锚点处**, 见 draw 注释)。
//   * 代价: 多态基类不能按值存进 vector<JZSprite> (派生状态会被切片), 所以
//     JZGameScene 持 unique_ptr。900 个指针的缓存未中在 GDI 后端 (每图元一次调用,
//     μs 级) 下可忽略; 将来上 GPU 批量后端再拆连续组件 (真 ECS) 不迟。
//
// 弹幕向设计 (不变的部分):
//   * 纹理按值持 JZPixmap (内部 shared_ptr): 全弹幕共享一张图 = 引用计数 +1,
//     drawPixmap 走预转 PARGB, 每发子弹零逐像素开销。
//   * 锚点 (anchorX/anchorY, 0..1): 旋转/缩放绕锚点, (0.5,0.5)=中心。
//   * vx/vy 由玩法层自管: 引擎不积分、不解释。
//   * alpha 仅程序化图形路径生效 (drawPixmap 无逐次 alpha)。
// ============================================================================
class JZGAME_API JZSprite
{
public:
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
    // width/height == 0 且设了纹理 => 取纹理原始尺寸; 否则按本值。
    double width = 16;
    double height = 16;

    // ---- 外观 ----
    JZPixmap texture;                // 空 = 程序化图形; 非空 = 贴图 (默认 onDraw 里优先)
    enum Shape {
        Rect,      // 矩形 (fillRect)
        Ellipse    // 椭圆/圆 (fillEllipse, w==h 即圆 —— 弹幕玉的主流形状)
    };
    Shape shape = Rect;
    JZColor color = JZColor::White;        // 程序化图形的填充色
    JZColor borderColor = JZColor::Black;  // 描边色 (borderWidth > 0 时生效)
    int borderWidth = 0;             // 0 = 不描边
    double alpha = 1.0;              // 0..1 整体不透明度: 贴图与程序化图形都生效 (经 painter->setOpacity)
    bool visible = true;
    int z = 0;                       // 绘制顺序 (大者后画 = 在上层; 同 z 保持加入顺序)

    // ---- 运动 (玩法层自管, 引擎不解释/不积分) ----
    double vx = 0;
    double vy = 0;

    // 绘制到 painter (通常由 JZGameScene::draw 批量调用; 也可单独画)。
    // **非虚**: 统一做 save/变换/restore 后调虚钩子 onDraw (模板方法模式)。
    void draw(JZPainter* painter) const;

    // 世界坐标 AABB (不计旋转的外接框; 旋转 45° 的方形请自行放大或换碰撞体)。
    // 会考虑 flipX 与负 scale 的镜像方向, 与 draw() 画的矩形一致。
    JZBody body() const;

    // 以精灵当前位置为中心的碰撞体 (玩家判定点: 比贴图小一圈)
    JZBody centeredBody(double w, double h) const
    {
        return JZBody::fromCenter(x, y, w, h);
    }

    // ---- 序列动画 ----
    // clip 是共享数据 (shared_ptr), 多个精灵可共用; 播放状态在本对象上。
    void setAnimation(std::shared_ptr<const JZAnimClip> clip, bool autoPlay = true);
    std::shared_ptr<const JZAnimClip> animation() const { return m_anim; }
    void play();
    void stop();
    void setAnimSpeed(double speed) { m_animSpeed = speed > 0 ? speed : 1.0; }
    void setFrame(int index);
    // 由逻辑步调用 (JZGameScene::advanceAnimations(dt) 会遍历调用); **不要**在 draw() 里推进,
    // 否则动画速度会跟渲染帧率绑定, 暂停/慢放/固定步长回放都会坏。
    void advance(double dt);
    bool isAnimPlaying() const { return m_animPlaying; }
    bool animationFinished() const { return m_animFinished; }
    int currentFrame() const { return m_animFrame; }
    // 当前帧在图集里的源矩形; 没有活动动画时返回空矩形 (表示整张 texture)。
    JZRect currentSourceRect() const;
    // 当前帧的完整元数据 (旋转/裁剪); 没有活动动画时 source 为空矩形。
    JZAnimFrame currentFrameData() const;

    // ---- 命名播放项 (动作层) ----
    // 只负责"按名字播 clip + 帧事件 + 播完通知"; 何时切换/能否打断由玩法层决定。
    void setActionSet(std::shared_ptr<const JZSpriteActionSet> set);
    std::shared_ptr<const JZSpriteActionSet> actionSet() const { return m_actions; }
    bool playAction(const std::string& name);   // 固定: 从头播; 找不到返回 false
    const std::string& currentAction() const { return m_actionName; }
    bool isActionFinished() const { return !m_actionName.empty() && m_animFinished; }

    using ActionCallback = std::function<void(const std::string& action)>;
    void setActionFinishedCallback(ActionCallback cb);
    using EventCallback = std::function<void(const std::string& event, int frame)>;
    void setActionEventCallback(EventCallback cb);

protected:
    // 外观钩子 (虚): 默认实现 = 纹理/程序化图形 (见 .cpp)。
    // 进入时 painter 已完成 translate(x,y) -> rotate(rotation) -> scale(sx,sy),
    // **局部原点落在锚点处**: 默认实现按 anchorX/Y 把几何左上角对齐到锚点;
    // 子类若用中心锚 (0.5,0.5), 直接以 (0,0) 为中心画即可。
    // 子类可继续 save/restore 叠加自己的变换 (如自转), 不必管外层状态。
    virtual void onDraw(JZPainter* painter) const;

private:
    // 有效绘制尺寸: width/height > 0 直接用; 否则退到动画帧 sourceW/H、帧源矩形、贴图原始尺寸。
    // draw()/onDraw()/body() 共用这一份, 避免三处各自推导后跑偏。
    void effectiveSize(double& w, double& h) const;

    std::shared_ptr<const JZAnimClip> m_anim;
    std::shared_ptr<const JZSpriteActionSet> m_actions;
    std::string m_actionName;
    ActionCallback m_actionFinishedCb;
    EventCallback m_actionEventCb;
    std::vector<char> m_firedEvents;
    bool m_actionFinishedFired = false;
    int    m_animFrame = 0;
    double m_animTime = 0.0;
    double m_animSpeed = 1.0;
    bool   m_animPlaying = false;
    bool   m_animFinished = false;
};

#endif // !JZ_GAME_SPRITE_H_
