#ifndef JZ_GAME_PARTICLE_H_
#define JZ_GAME_PARTICLE_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZRectF.h"
#include "JZPixmap.h"
#include "JZRect.h"

#include <cstddef>
#include <cstdint>
#include <vector>

class JZPainter;

// ============================================================================
// JZParticleSystem: 轻量 2D 粒子池。
//
// 定位: 只管"表现层粒子", 不是物理实体、不参与碰撞/寻路/行为树。
//   * 粒子是 POD, 存在一个连续数组里; update 原地压缩, 热路径不分配;
//   * 一个 system 共享一张图集, 粒子只存 frame index, 不逐粒子持有 JZPixmap;
//   * draw 每条粒子一次 drawPixmap (轴对齐), 整个 system 只 save/restore 一次。
//
// v1 能力:
//   * 生命周期、速度/扩散角、重力、阻尼、尺寸/alpha 插值;
//   * 图集取帧 (frame < 0 = 随机帧);
//   * 世界坐标 + 可见区剔除。
//
// v1 不提供: 逐粒子 tint、加法混合、逐粒子旋转。D2D1.0 没有这些能力,
// 不要在这里放一个"看起来支持"的字段。
// ============================================================================
struct JZParticleDesc
{
    double lifeMin = 0.35;
    double lifeMax = 0.60;

    // 速度方向: 0 度 = +x, 屏幕 y 向下; spread = 360 即整圈。
    double angle = 0.0;
    double spread = 360.0;
    double speedMin = 40.0;
    double speedMax = 120.0;

    double gravity = 0.0;     // 正数向下
    double drag = 0.0;        // 每秒速度衰减

    double size0 = 6.0;
    double size1 = 0.0;
    uint8_t alpha0 = 255;
    uint8_t alpha1 = 0;

    // -1 = 随机帧; >=0 = 固定帧 (对 frames.size() 取模)。
    int frame = -1;
};

struct JZParticle
{
    double x = 0, y = 0;
    double vx = 0, vy = 0;
    double age = 0;
    double life = 1;

    double size0 = 6, size1 = 0;
    double gravity = 0, drag = 0;
    uint8_t alpha0 = 255, alpha1 = 0;
    uint16_t frame = 0;
};

class JZGAME_API JZParticleSystem
{
public:
    JZParticleSystem() = default;
    JZ_DISABLE_COPY(JZParticleSystem)

    void setTexture(const JZPixmap& atlas, const std::vector<JZRect>& frames = {});
    void setCapacity(int maxParticles);
    int capacity() const { return m_capacity; }

    void setSeed(uint32_t seed) { m_rng = seed ? seed : 0x9e3779b9u; }

    void clear();
    bool empty() const { return m_particles.empty(); }
    size_t activeCount() const { return m_particles.size(); }

    // 在 (x,y) 生成 count 个粒子; 超过 capacity 的部分直接丢弃。
    void burst(int count, double x, double y, const JZParticleDesc& desc);

    // 固定逻辑步推进: 重力/阻尼/位移/年龄, 死亡粒子原地压缩。
    void update(double dt);

    // visible 为空 (w/h <= 0) 时不做剔除。
    // 内部会 save/restore, 不把 opacity/smooth 状态泄漏给后续绘制。
    void draw(JZPainter* painter, const JZRectF& visible = JZRectF()) const;

private:
    uint32_t nextRandom();
    double random01();

    JZPixmap m_texture;
    std::vector<JZRect> m_frames;
    std::vector<JZParticle> m_particles;
    int m_capacity = 512;
    uint32_t m_rng = 0x9e3779b9u;
};

#endif // !JZ_GAME_PARTICLE_H_
