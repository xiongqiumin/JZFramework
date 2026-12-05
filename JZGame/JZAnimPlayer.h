#ifndef JZ_GAME_ANIM_PLAYER_H_
#define JZ_GAME_ANIM_PLAYER_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZAnimClip.h"

#include <functional>

// ============================================================================
// JZAnimPlayer: 纯序列动画播放器 (只有"播到第几帧")。
//
// 与 JZSprite 分开的理由 (对齐 Qt: QGraphicsItem 不含动画, 动画是外挂控制器):
//   * 播放器不知道谁在画、画在哪 —— 不依赖 sprite/控件/场景;
//   * 便于对象池复用: 回收时一句 resetProgress() 就干净了;
//   * 命名动作 / 帧事件 / 完成回调属于"语义层", 放在 JZAnimatedSprite 里,
//     播放器只按 clip 的逐帧时长推进。
//
// clip 是**借用** (非拥有): 一般由 JZGameResourceManager 缓存或场景成员持有,
// 调用方要保证它活得比播放器久。
// ============================================================================
class JZGAME_API JZAnimPlayer
{
public:
    // 每"进入"一帧回调一次 (含循环回到第 0 帧; 同一帧连续多帧停留只回调一次)。
    using FrameFn = std::function<void(int frame)>;

    void setClip(const JZAnimClip* clip, bool autoPlay = true);
    const JZAnimClip* clip() const { return m_clip; }
    void clear();

    void play();
    void stop();
    void setFrame(int index);
    void setSpeed(double speed);
    double speed() const { return m_speed; }
    // 循环是播放参数: setClip 时用 clip->loop 初始化, 动作可用它覆盖。
    void setLoop(bool loop) { m_loop = loop; }
    bool loop() const { return m_loop; }

    // 推进 dt 秒; 逐帧补发进入事件, 不限制单次跨过的帧数。
    void advance(double dt, const FrameFn& onFrameEntered = FrameFn());

    bool playing() const { return m_playing; }
    bool finished() const { return m_finished; }
    int frame() const { return m_frame; }
    // 当前帧元数据; 没有 clip / 帧越界返回 nullptr。
    const JZAnimFrame* frameData() const;

    // 帧/时间/结束标志归零 (对象池复用、重新播放时用; 不清 clip)。
    void resetProgress();

private:
    const JZAnimClip* m_clip = nullptr;   // 借用, 不拥有
    int m_frame = 0;
    double m_time = 0.0;
    double m_speed = 1.0;
    bool m_loop = false;      // 由 setClip 初始化, 可被动作覆盖
    bool m_playing = false;
    bool m_finished = false;
};

#endif // !JZ_GAME_ANIM_PLAYER_H_
