#ifndef JZ_GAME_ANIM_CLIP_H_
#define JZ_GAME_ANIM_CLIP_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZPixmap.h"
#include "JZRect.h"

#include <algorithm>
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

    // plist 图集支持 (默认全 0/false = 未旋转、未裁剪, 老代码行为不变)
    bool rotated = false;         // 图集里顺时针旋转了 90°, 绘制时要反向转回来
    JZRect sourceColorRect;       // 裁剪前在原图中的有效矩形; 空 = 未裁剪
    int sourceW = 0, sourceH = 0;  // 未裁剪的原图尺寸
    double offsetX = 0, offsetY = 0;  // plist 的 offset (有效矩形中心 - 原图中心)
};

class JZGAME_API JZAnimClip
{
public:
    JZPixmap texture;
    std::vector<JZAnimFrame> frames;
    // 缺省不循环: 忘了设就"播一次停住", 比"无限循环"安全 (循环的一次性动作
    // 永远不会触发完成回调)。要循环请显式给 true, 或用 fromGrid 的默认值。
    bool loop = false;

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
        const int rows = tex.height() / frameH;
        if (cols <= 0 || rows <= 0)
            return c;
        // count 超过图集容量时按容量截断, 不然帧矩形会指到图外 (取到空白/花边)。
        count = std::min(count, cols * rows);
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
