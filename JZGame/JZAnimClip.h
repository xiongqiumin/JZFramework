#ifndef JZ_GAME_ANIM_CLIP_H_
#define JZ_GAME_ANIM_CLIP_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZPixmap.h"
#include "JZRect.h"

#include <vector>

// ============================================================================
// JZAnimClip: 序列动画的**数据** (共享), 与 JZSprite 上的播放状态分离。
//
// 一帧 = 图集里的一个源矩形 + 停留时长; 所有帧共用同一张 JZPixmap (引用计数)。
// 多个敌人/金币可以共享同一个 clip, 只有各自主体的 currentFrame/time 是独立的。
// ============================================================================
struct JZGAME_API JZAnimFrame
{
    JZRect source;          // 图集中的源矩形
    double duration = 0.1;  // 秒; <=0 时按 0.1 处理
};

class JZGAME_API JZAnimClip
{
public:
    JZPixmap texture;
    std::vector<JZAnimFrame> frames;
    bool loop = true;

    bool isEmpty() const { return texture.isNull() || frames.empty(); }
    int frameCount() const { return (int)frames.size(); }

    // 从等宽等高的图集快速造 clip: 按行优先取 count 帧。
    static JZAnimClip fromGrid(const JZPixmap& tex, int frameW, int frameH,
                               int count, double duration, bool loop = true)
    {
        JZAnimClip c;
        c.texture = tex;
        c.loop = loop;
        if (tex.isNull() || frameW <= 0 || frameH <= 0 || count <= 0)
            return c;
        const int cols = tex.width() / frameW;
        if (cols <= 0)
            return c;
        c.frames.reserve(count);
        for (int i = 0; i < count; i++) {
            JZAnimFrame f;
            f.source = JZRect((i % cols) * frameW, (i / cols) * frameH, frameW, frameH);
            f.duration = duration;
            c.frames.push_back(f);
        }
        return c;
    }
};

#endif // !JZ_GAME_ANIM_CLIP_H_
