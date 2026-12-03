#include "fruit_scene.h"

#include "JZApplication.h"
#include "JZBrush.h"
#include "JZColor.h"
#include "JZFont.h"
#include "JZImage.h"
#include "JZKeyEvent.h"
#include "JZMouseEvent.h"
#include "JZPainter.h"
#include "JZPainterPath.h"
#include "JZPen.h"
#include "JZWindow.h"
#include "../particle_art.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {

const double kPi = 3.14159265358979323846;
const double kDeg2Rad = kPi / 180.0;

const double kGravity = 1100.0;       // 像素/秒^2
const double kBladeRadius = 10.0;     // 刀线粗细的一半 (胶囊半径)
const double kMinSwipeSpeed = 160.0;  // 划得比这还慢就不算切 (px/s)
const int kTrailMax = 14;
const int kMaxFruits = 14;

JZColor rindOf(int kind)
{
    switch (kind) {
    case FruitSprite::Watermelon: return JZColor(46, 122, 62);
    case FruitSprite::Orange:     return JZColor(226, 132, 36);
    case FruitSprite::Lemon:      return JZColor(224, 198, 58);
    default:                      return JZColor(126, 98, 62);
    }
}

JZColor fleshOf(int kind)
{
    switch (kind) {
    case FruitSprite::Watermelon: return JZColor(226, 62, 74);
    case FruitSprite::Orange:     return JZColor(255, 186, 92);
    case FruitSprite::Lemon:      return JZColor(250, 238, 160);
    default:                      return JZColor(154, 214, 116);
    }
}

// 果汁颜色靠粒子图集的固定帧 (particle_art.h: 1=yellow 2=orange 3=red 6=green)
int juiceFrameOf(int kind)
{
    switch (kind) {
    case FruitSprite::Watermelon: return 3;
    case FruitSprite::Orange:     return 2;
    case FruitSprite::Lemon:      return 1;
    default:                      return 6;
    }
}

} // namespace

// ============================================================================
// FruitSprite
// ============================================================================

JZRectF FruitSprite::body() const
{
    return JZRectF::fromCenter(x, y, r * 2.0, r * 2.0);
}

JZShape2D FruitSprite::shapeWorld() const
{
    return JZShape2D::circle(x, y, r);
}

void FruitSprite::onDraw(JZPainter* p) const
{
    const int ri = (int)std::lround(r);
    const int d = ri * 2;
    const JZColor rind = rindOf(kind);
    const JZColor flesh = fleshOf(kind);

    if (half == 0) {
        // 完整水果: 果皮 -> 果肉 -> 高光 -> 籽/瓣
        p->fillEllipse(-ri, -ri, d, d, rind);
        p->fillEllipse(-ri + 6, -ri + 6, d - 12, d - 12, flesh);
        p->fillEllipse(-ri + 9, -ri + 8, (int)(ri * 0.9), (int)(ri * 0.6),
                       JZColor(255, 255, 255, 70));

        if (kind == Watermelon) {
            const double seeds[4][2] = { { -0.32, -0.12 }, { 0.22, -0.3 },
                                         { 0.05, 0.24 }, { 0.42, 0.1 } };
            for (const auto& s : seeds) {
                const int sx = (int)std::lround(s[0] * ri);
                const int sy = (int)std::lround(s[1] * ri);
                p->fillEllipse(sx - 3, sy - 5, 6, 10, JZColor(48, 34, 30));
            }
        } else if (kind == Orange) {
            p->setPen(JZPen(JZColor(255, 226, 168, 120), 1));
            for (int i = 0; i < 6; ++i) {
                const double a = i * kPi / 3.0;
                p->drawLine(0, 0, (int)std::lround(std::cos(a) * ri * 0.8),
                            (int)std::lround(std::sin(a) * ri * 0.8));
            }
        } else if (kind == Kiwi) {
            p->fillEllipse(-ri / 3, -ri / 3, d / 3, d / 3, JZColor(240, 246, 220, 180));
        }
        // 小叶子
        p->fillEllipse(ri / 3, -ri - 2, ri / 2, 8, JZColor(86, 168, 84));
        return;
    }

    // 半块: 沿切口方向画一个半圆盘 (弦 = 切口)
    const double a0 = cutDeg + (half == 1 ? 0.0 : 180.0);
    const double a1 = a0 + 180.0;

    JZPainterPath shell;
    shell.addArc(-ri, -ri, d, d, a0, a1);
    shell.lineTo(std::cos(a0 * kDeg2Rad) * ri, std::sin(a0 * kDeg2Rad) * ri);
    shell.closeSubpath();

    p->setBrush(JZBrush(rind));
    p->fillPath(shell);

    const int inner = ri - 7;
    if (inner > 3) {
        JZPainterPath face;
        face.addArc(-inner, -inner, inner * 2, inner * 2, a0, a1);
        face.lineTo(std::cos(a0 * kDeg2Rad) * inner, std::sin(a0 * kDeg2Rad) * inner);
        face.closeSubpath();
        p->setBrush(JZBrush(flesh));
        p->fillPath(face);
    }

    // 切面上的一条亮线, 让"刚刚切开"看得出方向
    p->setPen(JZPen(JZColor(255, 255, 255, 110), 2));
    p->drawLine((int)std::lround(std::cos(a0 * kDeg2Rad) * ri),
                (int)std::lround(std::sin(a0 * kDeg2Rad) * ri),
                (int)std::lround(std::cos(a1 * kDeg2Rad) * ri),
                (int)std::lround(std::sin(a1 * kDeg2Rad) * ri));
}

// ============================================================================
// FruitScene
// ============================================================================

FruitScene::FruitScene()
{
    setRenderInterval(16);
    setMaxCatchUp(60);
    m_particles.setTexture(miniParticleArt().atlas, miniParticleArt().frames);
    m_particles.setCapacity(700);
    m_particles.setSeed(0x51cedu);
}

void FruitScene::startPlay()
{
    m_fruits.clear();
    m_particles.clear();
    m_hits.clear();
    m_trail.clear();
    m_bladeActive = false;
    m_slashSteps = 0;
    m_slashCooldown = 0.6;
    m_spawnTimer = 0.7;

    m_score = 0;
    m_slices = 0;
    m_missed = 0;
    m_combo = 0;
    m_comboTimer = 0.0;
    m_lives = 3;
    m_step = 0;
    m_nextReport = 60;
    m_done = false;
    m_shotDone = false;
}

void FruitScene::update(double dt)
{
    JZGameScene::update(dt);

    if (!m_initialized) {
        if (width() <= 0 || height() <= 0)
            return;
        m_initialized = true;
        startPlay();
    }
    if (justPressed(JZKey::Key_R))
        startPlay();                    // 结束画面也能直接重开

    if (m_done)
        return;

    m_step++;
    const double w = width();
    const double h = height();

    updateFruits(dt);
    updateBlade(dt);
    m_particles.update(dt);

    if (m_comboTimer > 0.0) {
        m_comboTimer -= dt;
        if (m_comboTimer <= 0.0)
            m_combo = 0;
    }

    // ---- 漏掉的水果: 落地扣命 (物理不会帮你删对象, 这里是玩法自己的责任) ----
    int missed = 0;
    m_fruits.forEach([&](JZSprite& s) {
        FruitSprite& f = static_cast<FruitSprite&>(s);
        if (f.alpha <= 0.0)
            return;
        if (f.half == 0 && f.y - f.r > h + 30.0) {
            f.alpha = 0.0;
            ++missed;
        } else if (f.half != 0 && f.y - f.r > h + 120.0) {
            f.alpha = 0.0;             // 半块飞出去不算漏
        }
    });
    if (missed > 0) {
        m_fruits.removeIf([](const JZSprite& s) { return s.alpha <= 0.0; });
        m_missed += missed;
        for (int i = 0; i < missed; ++i)
            loseLife();
        if (m_done)
            return;
    }

    // ---- 生成 ----
    m_spawnTimer -= dt;
    if (m_spawnTimer <= 0.0 && m_fruits.size() < (size_t)kMaxFruits) {
        const int n = 1 + (int)(nextRandom() % 2u);
        for (int i = 0; i < n; ++i)
            spawnFruit();
        const double base = std::max(0.55, 1.25 - m_slices * 0.012);
        m_spawnTimer = base;
    }

    if (m_step >= m_nextReport) {
        report();
        m_nextReport += 60;
    }

    if (!m_shotPath.empty() && !m_shotDone && m_step >= 150) {
        JZImage img = grab();
        const bool ok = !img.isNull() && img.save(m_shotPath);
        std::printf("[fruit] shot %s -> %s (%dx%d)\n", ok ? "ok" : "FAIL",
                    m_shotPath.c_str(), img.width(), img.height());
        std::fflush(stdout);
        m_shotDone = true;
    }

    // 自动模式只用来冒烟: 跑够一段时间就收工, 不追求无限刷分。
    if (m_auto && m_step >= 900)
        finish();
}

void FruitScene::updateFruits(double dt)
{
    m_fruits.forEach([&](JZSprite& s) {
        FruitSprite& f = static_cast<FruitSprite&>(s);
        if (f.alpha <= 0.0)
            return;
        f.vy += kGravity * dt;
        f.x += f.vx * dt;
        f.y += f.vy * dt;
        f.rotation += f.spin * dt;
    });
}

uint32_t FruitScene::nextRandom()
{
    m_rng ^= m_rng << 13;
    m_rng ^= m_rng >> 17;
    m_rng ^= m_rng << 5;
    return m_rng;
}

void FruitScene::spawnFruit()
{
    const double w = (double)width();
    const double h = (double)height();

    FruitSprite& f = m_fruits.create<FruitSprite>();
    f.kind = (FruitSprite::Kind)(nextRandom() % (uint32_t)FruitSprite::KindCount);
    f.r = 30.0 + (double)(nextRandom() % 12u);
    f.x = 90.0 + (double)(nextRandom() % (uint32_t)std::max(1.0, w - 180.0));
    f.y = h + f.r + 20.0;
    f.anchorX = f.anchorY = 0.5;
    f.rotation = (double)(nextRandom() % 360u);
    f.spin = ((double)(nextRandom() % 200u) - 100.0) * 0.4;
    f.z = 10;

    // 上抛: 保证最高点落在屏幕上半区, 再自己掉回来。
    const double peakY = 80.0 + (double)(nextRandom() % 130u);
    const double rise = std::max(80.0, f.y - peakY);
    f.vy = -std::sqrt(2.0 * kGravity * rise);
    const double flight = -f.vy * 2.0 / kGravity;
    const double targetX = w * 0.5 + ((double)(nextRandom() % 320u) - 160.0);
    f.vx = (targetX - f.x) / std::max(0.4, flight * 0.85);
}

void FruitScene::spawnHalf(const Hit& h, double cutDeg, int half)
{
    FruitSprite& f = m_fruits.create<FruitSprite>();
    f.kind = (FruitSprite::Kind)h.kind;
    f.r = h.r;
    f.half = half;
    f.rotation = h.rot;
    // cutDeg 是世界角度, 精灵会再旋转 rotation, 所以存"局部角度"才能对上切口。
    f.cutDeg = cutDeg - h.rot;
    f.anchorX = f.anchorY = 0.5;
    f.z = 11;

    // 两半沿切口法线各飞一边, 再带一点点自转
    const double sign = (half == 1) ? 1.0 : -1.0;
    const double nrm = (cutDeg + 90.0) * kDeg2Rad;
    const double nx = std::cos(nrm) * sign;
    const double ny = std::sin(nrm) * sign;
    const double push = 130.0 + (double)(nextRandom() % 60u);

    f.x = h.x + nx * h.r * 0.25;
    f.y = h.y + ny * h.r * 0.25;
    f.vx = h.vx + nx * push;
    f.vy = h.vy + ny * push;
    f.spin = h.spin + sign * 150.0;
}

void FruitScene::sliceAt(const JZPoint& a, const JZPoint& b)
{
    const double dx = (double)b.x() - (double)a.x();
    const double dy = (double)b.y() - (double)a.y();
    const double len = std::sqrt(dx * dx + dy * dy);
    if (len < 4.0)
        return;

    const double cutDeg = std::atan2(dy, dx) / kDeg2Rad;
    const JZShape2D blade = JZShape2D::capsule((double)a.x(), (double)a.y(),
                                               (double)b.x(), (double)b.y(),
                                               kBladeRadius);

    // 一刀切多个: 收集而非直接改层 (回调里不能增删精灵)。
    m_hits.clear();
    m_fruits.forEachOverlap(blade, [&](JZSprite& s) {
        FruitSprite& f = static_cast<FruitSprite&>(s);
        if (f.half != 0 || f.alpha <= 0.0)
            return;                       // 半块不再切
        Hit h;
        h.kind = (int)f.kind;
        h.x = f.x;
        h.y = f.y;
        h.r = f.r;
        h.vx = f.vx;
        h.vy = f.vy;
        h.rot = f.rotation;
        h.spin = f.spin;
        m_hits.push_back(h);
        f.alpha = 0.0;                    // 标记删除
    });
    if (m_hits.empty())
        return;

    const int n = (int)m_hits.size();
    m_fruits.removeIf([](const JZSprite& s) { return s.alpha <= 0.0; });
    for (const Hit& h : m_hits) {
        spawnHalf(h, cutDeg, 1);
        spawnHalf(h, cutDeg, 2);
        burstJuice(h.x, h.y, h.kind, 90.0 + h.r * 2.0);
    }
    m_hits.clear();

    m_slices += n;
    m_score += n * 10 + (n > 1 ? (n - 1) * 15 : 0);
    if (n > 1) {
        m_combo = n;
        m_comboTimer = 1.2;
        m_score += 20 * (n - 1);
    }
}

void FruitScene::updateBlade(double dt)
{
    if (m_auto) {
        updateAutoBlade(dt);
        return;
    }

    if (!mouseDown(JZMouseEvent::LeftButton)) {
        m_bladeActive = false;
        if (!m_trail.empty())
            m_trail.erase(m_trail.begin());
        return;
    }

    const JZPoint cur = mousePos();
    if (!m_bladeActive) {
        m_bladeActive = true;
        m_bladePrev = cur;
        m_trail.clear();
        m_trail.push_back(cur);
        return;
    }

    const double dx = (double)cur.x() - (double)m_bladePrev.x();
    const double dy = (double)cur.y() - (double)m_bladePrev.y();
    const double dist = std::sqrt(dx * dx + dy * dy);
    if (dist < 2.0)
        return;

    // 划得太慢不算切: 否则"按住不动"也能蹭到水果。
    if (dist / dt >= kMinSwipeSpeed)
        sliceAt(m_bladePrev, cur);

    m_bladePrev = cur;
    m_trail.push_back(cur);
    if ((int)m_trail.size() > kTrailMax)
        m_trail.erase(m_trail.begin());
}

void FruitScene::updateAutoBlade(double dt)
{
    if (m_slashSteps > 0) {
        --m_slashSteps;
        const double t = 1.0 - (double)m_slashSteps / 3.0;
        const double x = (double)m_slashA.x() + ((double)m_slashB.x() - (double)m_slashA.x()) * t;
        const double y = (double)m_slashA.y() + ((double)m_slashB.y() - (double)m_slashA.y()) * t;
        const JZPoint cur((int)std::lround(x), (int)std::lround(y));
        sliceAt(m_bladePrev, cur);
        m_bladePrev = cur;
        m_trail.push_back(cur);
        if ((int)m_trail.size() > kTrailMax)
            m_trail.erase(m_trail.begin());
        if (m_slashSteps == 0)
            m_slashCooldown = 0.5;
        return;
    }

    m_slashCooldown -= dt;
    if (m_slashCooldown > 0.0)
        return;

    // 挑最高(最小 y)的完整水果, 从左上往右下扫过去。
    FruitSprite* target = nullptr;
    m_fruits.forEach([&](JZSprite& s) {
        FruitSprite& f = static_cast<FruitSprite&>(s);
        if (f.half != 0 || f.alpha <= 0.0)
            return;
        if (!target || f.y < target->y)
            target = &f;
    });
    if (!target)
        return;
    if (target->y > height() * 0.6) {
        m_slashCooldown = 0.12;           // 还没升高, 等一等
        return;
    }

    m_slashA = JZPoint((int)std::lround(target->x - 170.0),
                       (int)std::lround(target->y - 70.0));
    m_slashB = JZPoint((int)std::lround(target->x + 170.0),
                       (int)std::lround(target->y + 60.0));
    m_slashSteps = 3;
    m_bladePrev = m_slashA;
    m_trail.clear();
    m_trail.push_back(m_slashA);
}

void FruitScene::burstJuice(double x, double y, int kind, double speed)
{
    JZParticleDesc d;
    d.lifeMin = 0.30;
    d.lifeMax = 0.55;
    d.spread = 360.0;
    d.speedMin = speed * 0.35;
    d.speedMax = speed;
    d.gravity = 900.0;
    d.drag = 1.6;
    d.size0 = 9.0;
    d.size1 = 0.0;
    d.frame = juiceFrameOf(kind);
    m_particles.burst(12, x, y, d);
}

void FruitScene::loseLife()
{
    if (m_done)
        return;
    --m_lives;
    if (m_lives <= 0) {
        m_lives = 0;
        finish();
    }
}

void FruitScene::report()
{
    std::printf("[fruit] step=%d fruits=%zu slices=%d score=%d lives=%d combo=%d fx=%zu\n",
                m_step, m_fruits.size(), m_slices, m_score, m_lives, m_combo,
                m_particles.activeCount());
    std::fflush(stdout);
}

void FruitScene::finish()
{
    if (m_done)
        return;
    m_done = true;
    std::printf("[fruit] DONE slices=%d score=%d missed=%d lives=%d\n",
                m_slices, m_score, m_missed, m_lives);
    std::fflush(stdout);

    // 自动模式是冒烟入口, 直接收摊; 手动模式停在结算画面, 按 R 重开。
    if (!m_auto)
        return;
    stopLogic();
    if (JZWindow* w = window())
        w->close();
    else if (jzApp)
        jzApp->quit();
}

std::string FruitScene::debugText() const
{
    char buf[160];
    std::snprintf(buf, sizeof(buf), "\nFruit %zu  FX %zu  combo %d",
                  m_fruits.size(), m_particles.activeCount(), m_combo);
    return buf;
}

// ============================================================================
// 绘制
// ============================================================================

void FruitScene::renderBackground(JZPainter* p)
{
    const int w = width();
    const int h = height();

    // 深色台面 + 顶部微光 (几条横向渐变色带就够了, 不引额外纹理)
    p->fillRect(0, 0, w, h, JZColor(20, 18, 30));
    const int bands = 10;
    for (int i = 0; i < bands; ++i) {
        const int bh = h / bands + 1;
        const uint8_t a = (uint8_t)(30 - i * 2);
        p->fillRect(0, i * (h / bands), w, bh, JZColor(70, 60, 110, a));
    }
    p->fillRect(0, h - 46, w, 46, JZColor(14, 12, 22));
    p->setPen(JZPen(JZColor(60, 52, 86), 1));
    p->drawLine(0, h - 46, w, h - 46);
}

void FruitScene::renderWorld(JZPainter* p)
{
    m_fruits.draw(p);

    // 刀光: 越靠后越细越淡, 看起来像一条拖尾
    if (m_trail.size() >= 2) {
        const int n = (int)m_trail.size();
        for (int i = 1; i < n; ++i) {
            const double t = (double)i / (double)n;
            const uint8_t a = (uint8_t)(60 + t * 180.0);
            const int width = 1 + (int)(t * 5.0);
            p->setPen(JZPen(JZColor(210, 245, 255, a), width));
            p->drawLine(m_trail[i - 1].x(), m_trail[i - 1].y(),
                        m_trail[i].x(), m_trail[i].y());
        }
    }

    m_particles.draw(p);
}

void FruitScene::renderHud(JZPainter* p)
{
    JZFont big(30);
    p->setFont(big);
    p->setPen(JZPen(JZColor(236, 244, 255)));
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%d", m_score);
    p->drawText(24, 20, buf);

    JZFont small(14);
    p->setFont(small);
    p->setPen(JZPen(JZColor(150, 165, 195)));
    std::snprintf(buf, sizeof(buf), "slices %d   missed %d", m_slices, m_missed);
    p->drawText(24, 58, buf);

    // 命: 右上角三个圆
    for (int i = 0; i < 3; ++i) {
        const bool on = i < m_lives;
        p->fillEllipse(width() - 40 - i * 34, 24, 22, 22,
                       on ? JZColor(255, 96, 96) : JZColor(70, 66, 84));
    }

    if (m_combo > 1) {
        JZFont combo(26);
        p->setFont(combo);
        p->setPen(JZPen(JZColor(255, 214, 110)));
        std::snprintf(buf, sizeof(buf), "x%d COMBO", m_combo);
        p->drawText(width() / 2 - 70, 60, buf);
    }

    if (m_slices == 0 && m_missed == 0) {
        JZFont hint(17);
        p->setFont(hint);
        p->setPen(JZPen(JZColor(190, 200, 230)));
        p->drawText(24, height() - 34, "Hold left mouse and swipe across the fruit    R restart");
    }

    if (m_done) {
        p->fillRect(0, 0, width(), height(), JZColor(0, 0, 0, 120));
        JZFont over(40);
        p->setFont(over);
        p->setPen(JZPen(JZColor(255, 120, 120)));
        p->drawText(width() / 2 - 130, height() / 2 - 50, "GAME OVER");
        JZFont foot(18);
        p->setFont(foot);
        p->setPen(JZPen(JZColor(220, 226, 240)));
        p->drawText(width() / 2 - 110, height() / 2 + 6, "Press R to play again");
    }
}
