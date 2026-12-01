#ifndef MINI_GAMES_PARTICLE_ART_H_
#define MINI_GAMES_PARTICLE_ART_H_
#pragma once

// 四个 mini game 共用的粒子图集: 4x2 个 32x32 的柔光圆点。
// 只用于 demo; JZParticleSystem 本身不依赖这张图。

#include "JZColor.h"
#include "JZImage.h"
#include "JZPainter.h"
#include "JZPixmap.h"
#include "JZRect.h"

#include <vector>

struct MiniParticleArt
{
    JZPixmap atlas;
    std::vector<JZRect> frames;

    int white = 0;
    int yellow = 1;
    int orange = 2;
    int red = 3;
    int cyan = 4;
    int magenta = 5;
    int green = 6;
    int gray = 7;
};

inline const MiniParticleArt& miniParticleArt()
{
    static const MiniParticleArt art = []() {
        constexpr int cell = 32;
        constexpr int cols = 4;
        constexpr int rows = 2;
        JZImage img = JZImage::create(cell * cols, cell * rows);
        MiniParticleArt out;
        if (img.isNull())
            return out;

        const JZColor colors[8] = {
            JZColor(255, 255, 255),
            JZColor(255, 232, 120),
            JZColor(255, 160, 60),
            JZColor(255, 80, 70),
            JZColor(110, 225, 255),
            JZColor(255, 120, 235),
            JZColor(120, 240, 150),
            JZColor(170, 176, 190),
        };

        {
            JZPainter p(img);
            for (int i = 0; i < cols * rows; ++i) {
                const int cx = (i % cols) * cell + cell / 2;
                const int cy = (i / cols) * cell + cell / 2;
                const JZColor c = colors[i];
                for (int layer = 0; layer < 5; ++layer) {
                    const int r = 15 - layer * 2;
                    const int a = 18 + layer * 12;
                    p.fillEllipse(cx - r, cy - r, r * 2, r * 2, JZColor(c.red(), c.green(), c.blue(), (uint8_t)a));
                }
                p.fillEllipse(cx - 4, cy - 4, 8, 8, JZColor(c.red(), c.green(), c.blue(), 210));
            }
        }

        out.atlas = JZPixmap::fromImage(img);
        out.frames.reserve(8);
        for (int i = 0; i < cols * rows; ++i) {
            out.frames.push_back(JZRect((i % cols) * cell, (i / cols) * cell, cell, cell));
        }
        return out;
    }();
    return art;
}

#endif // !MINI_GAMES_PARTICLE_ART_H_
