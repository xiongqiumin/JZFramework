#ifndef JZ_GAME_ANIMATED_SPRITE_H_
#define JZ_GAME_ANIMATED_SPRITE_H_
#pragma once

#include "JZSpriteItems.h"
#include "JZSpriteAction.h"
#include "JZAnimPlayer.h"

#include <functional>
#include <string>
#include <vector>

// ============================================================================
// JZAnimatedSprite: 图元 + 动画 (等价 Qt 的 QGraphicsPixmapItem + 外挂动画控制器)。
//
// 职责边界:
//   * JZSprite       —— 画什么 / 画在哪 (变换 + 外观);
//   * JZAnimPlayer   —— 播到第几帧 (帧/时间/播放状态);
//   * 本类           —— 把两者接起来, 外加"命名动作表 + 帧事件 + 播完回调"。
//
// clip / 动作集都是**借用** (不拥有): 资源由 JZGameResourceManager 缓存或场景成员
// 持有, 调用方要保证它们活得比精灵久 (clear/reload 资源前先清掉精灵)。
// ============================================================================
class JZGAME_API JZAnimatedSprite : public JZPixmapSprite
{
public:
    // ---- 序列动画 (直接给 clip, 绕过命名动作) ----
    void setAnimation(const JZAnimClip* clip, bool autoPlay = true);
    const JZAnimClip* animation() const { return m_player.clip(); }
    void play();
    void stop();
    void setFrame(int index);
    void setAnimSpeed(double speed);

    // 逻辑步推进 (重写 JZSprite::advance 的虚钩子)。
    void advance(double dt) override;

    bool isAnimPlaying() const { return m_player.playing(); }
    bool animationFinished() const { return m_player.finished(); }
    int currentFrame() const { return m_player.frame(); }
    JZRect currentSourceRect() const;
    JZAnimFrame currentFrameData() const;

    JZAnimPlayer& player() { return m_player; }
    const JZAnimPlayer& player() const { return m_player; }

    // ---- 命名动作 (语义名 -> clip + 速度 + 帧事件) ----
    void setActionSet(const JZSpriteActionSet* set);
    const JZSpriteActionSet* actionSet() const { return m_actions; }
    bool playAction(const std::string& name);   // 固定: 从头播; 找不到返回 false
    const std::string& currentAction() const { return m_actionName; }
    bool isActionFinished() const;

    using ActionCallback = std::function<void(const std::string& action)>;
    using EventCallback = std::function<void(const std::string& event, int frame)>;
    void setActionFinishedCallback(ActionCallback cb);
    void setActionEventCallback(EventCallback cb);

protected:
    void onDraw(JZPainter* painter) const override;
    void effectiveSize(double& w, double& h) const override;

    // 从图集里按帧元数据取块绘制 (处理 plist 的 rotated/trimmed)。
    void drawFrameAt(JZPainter* painter, const JZPixmap& atlas,
                     const JZAnimFrame& frame) const;

private:
    void fireFrame(int frame);

    JZAnimPlayer m_player;
    const JZSpriteActionSet* m_actions = nullptr;   // 借用, 不拥有
    std::string m_actionName;
    ActionCallback m_actionFinishedCb;
    EventCallback m_actionEventCb;
    std::vector<char> m_firedEvents;
    bool m_actionFinishedFired = false;
};

#endif // !JZ_GAME_ANIMATED_SPRITE_H_
