#include "JZParticle.h"
#include "JZPainter.h"

#include <algorithm>
#include <cmath>

namespace {
constexpr double kPi = 3.14159265358979323846;
}

void JZParticleSystem::setTexture(const JZPixmap& atlas, const std::vector<JZRect>& frames)
{
    m_texture = atlas;
    m_frames = frames;
}

void JZParticleSystem::setCapacity(int maxParticles)
{
    m_capacity = std::max(1, std::min(maxParticles, 1 << 20));
    if ((int)m_particles.size() > m_capacity)
        m_particles.resize((size_t)m_capacity);
    m_particles.reserve((size_t)m_capacity);
}

void JZParticleSystem::clear()
{
    m_particles.clear();
}

uint32_t JZParticleSystem::nextRandom()
{
    // xorshift32: 小、快、够用; 不依赖全局 rand, 每个 system 可复现。
    uint32_t x = m_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    m_rng = x ? x : 0x9e3779b9u;
    return m_rng;
}

double JZParticleSystem::random01()
{
    return (double)(nextRandom() >> 8) * (1.0 / 16777216.0);
}

void JZParticleSystem::burst(int count, double x, double y, const JZParticleDesc& desc)
{
    if (count <= 0 || m_capacity <= 0)
        return;

    const int room = m_capacity - (int)m_particles.size();
    if (room <= 0)
        return;
    count = std::min(count, room);

    const double lifeMin = std::max(0.001, desc.lifeMin);
    const double lifeMax = std::max(lifeMin, desc.lifeMax);
    const double speedMin = std::max(0.0, desc.speedMin);
    const double speedMax = std::max(speedMin, desc.speedMax);
    const double spread = std::max(0.0, std::min(360.0, desc.spread));
    const int frameCount = (int)m_frames.size();

    for (int i = 0; i < count; ++i) {
        JZParticle p;
        p.x = x;
        p.y = y;
        p.life = lifeMin + (lifeMax - lifeMin) * random01();
        p.age = 0;

        const double speed = speedMin + (speedMax - speedMin) * random01();
        double angleDeg = desc.angle;
        if (spread >= 359.999) {
            angleDeg = random01() * 360.0;
        } else {
            angleDeg += (random01() - 0.5) * spread;
        }
        const double angle = angleDeg * kPi / 180.0;
        p.vx = std::cos(angle) * speed;
        p.vy = std::sin(angle) * speed;

        p.gravity = desc.gravity;
        p.drag = std::max(0.0, desc.drag);
        p.size0 = std::max(0.0, desc.size0);
        p.size1 = std::max(0.0, desc.size1);
        p.alpha0 = desc.alpha0;
        p.alpha1 = desc.alpha1;

        if (frameCount > 0) {
            if (desc.frame >= 0)
                p.frame = (uint16_t)(desc.frame % frameCount);
            else
                p.frame = (uint16_t)(nextRandom() % (uint32_t)frameCount);
        } else {
            p.frame = 0;
        }

        m_particles.push_back(p);
    }
}

void JZParticleSystem::update(double dt)
{
    if (dt <= 0.0 || m_particles.empty())
        return;

    size_t write = 0;
    for (size_t i = 0; i < m_particles.size(); ++i) {
        JZParticle& p = m_particles[i];
        p.age += dt;
        if (p.age >= p.life)
            continue;

        if (p.drag > 0.0) {
            const double k = std::max(0.0, 1.0 - p.drag * dt);
            p.vx *= k;
            p.vy *= k;
        }
        p.vy += p.gravity * dt;
        p.x = p.x + p.vx * dt;
        p.y = p.y + p.vy * dt;

        if (write != i)
            m_particles[write] = p;
        ++write;
    }
    m_particles.resize(write);
}

void JZParticleSystem::draw(JZPainter* painter, const JZRectF& visible) const
{
    if (!painter || m_texture.isNull() || m_particles.empty())
        return;

    const bool cull = visible.width() > 0.0 && visible.height() > 0.0;

    // 整个 system 一次 Push/Pop: 粒子循环里只改 opacity, 不逐粒子 save/restore。
    painter->save();
    painter->setSmoothPixmapTransform(true);

    for (const JZParticle& p : m_particles) {
        const double t = p.life > 0.0 ? std::min(1.0, p.age / p.life) : 1.0;
        const double size = p.size0 + (p.size1 - p.size0) * t;
        if (size <= 0.0)
            continue;

        const int a = (int)std::lround((double)p.alpha0 +
                                       ((double)p.alpha1 - (double)p.alpha0) * t);
        if (a <= 0)
            continue;

        const double w = size;
        const double h = size;
        if (cull) {
            if (p.x + w * 0.5 < visible.x() || p.x - w * 0.5 > visible.x() + visible.width() ||
                p.y + h * 0.5 < visible.y() || p.y - h * 0.5 > visible.y() + visible.height())
                continue;
        }

        const JZRect source = m_frames.empty()
            ? JZRect()
            : m_frames[(size_t)p.frame % m_frames.size()];

        const int x = (int)std::lround(p.x - w * 0.5);
        const int y = (int)std::lround(p.y - h * 0.5);
        const int iw = std::max(1, (int)std::lround(w));
        const int ih = std::max(1, (int)std::lround(h));

        painter->setOpacity((double)std::max(0, std::min(255, a)) / 255.0);
        painter->drawPixmap(m_texture, source, x, y, iw, ih);
    }

    painter->restore();
}
