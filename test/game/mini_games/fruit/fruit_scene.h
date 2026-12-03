#pragma once

#include "JZGameView.h"
#include "JZGameScene.h"
#include "JZSprite.h"
#include "JZSpriteLayer.h"
#include "JZParticle.h"
#include "JZPoint.h"

#include <string>
#include <vector>

// ============================================================================
// 切水果 (Fruit Ninja 式)
//
// 这个 demo 刻意**不使用 JZPhysicsWorld**: 水果只受重力、不碰地形, 属于
// "街机/射击类游戏并不需要物理系统" 的样板。真正用到的引擎能力只有三样:
//   * 运动学自己积分 (vy += g*dt) —— 抛体;
//   * JZShape2D::capsule 刀线 vs 水果圆 —— 一刀切多个靠 forEachOverlap;
//   * JZParticleSystem 果汁。
// 切开后的"半个水果"用 JZPainterPath::addArc 画半圆 (D2D1.0 没有任意直线裁剪,
// 所以不走图片裁剪那条路)。
// ============================================================================

// 单个水果/半块。位置/速度/自转都在这里自管, 不进物理世界。
class FruitSprite : public JZSprite
{
public:
    enum Kind { Watermelon, Orange, Lemon, Kiwi, KindCount };

    Kind kind = Watermelon;
    double r = 34.0;
    double vx = 0.0;
    double vy = 0.0;
    double spin = 0.0;      // 自转 (度/秒), 纯表现

    int half = 0;           // 0 = 完整; 1/2 = 切开的两半
    double cutDeg = 0.0;    // 切口方向 (度, 0 = 3 点钟, 顺时针); 半块按它画哪半边

    JZShape2D shapeWorld() const override;
    JZRectF body() const override;

protected:
    void onDraw(JZPainter* painter) const override;
};

class FruitScene : public JZGameScene
{
public:
    FruitScene();

    void update(double dt) override;

    void setAutoMode(bool on) { m_auto = on; }
    void setShotPath(const std::string& path) { m_shotPath = path; }
    bool finished() const { return m_done; }

protected:
    void renderBackground(JZPainter* p) override;
    void renderWorld(JZPainter* p) override;
    void renderHud(JZPainter* p) override;
    std::string debugText() const override;

private:
    // 切开时需要的数据 (不能在 forEachOverlap 回调里增删精灵)。
    struct Hit
    {
        int kind = 0;
        double x = 0, y = 0, r = 0;
        double vx = 0, vy = 0, rot = 0, spin = 0;
    };

    uint32_t nextRandom();
    void startPlay();
    void spawnFruit();
    void spawnHalf(const Hit& h, double cutDeg, int half);
    void sliceAt(const JZPoint& a, const JZPoint& b);
    void updateBlade(double dt);
    void updateAutoBlade(double dt);
    void updateFruits(double dt);
    void burstJuice(double x, double y, int kind, double speed);
    void loseLife();
    void report();
    void finish();

    JZSpriteLayer m_fruits;
    JZParticleSystem m_particles;

    std::vector<Hit> m_hits;        // 复用缓冲
    std::vector<JZPoint> m_trail;   // 刀光渲染用的最近轨迹点

    // 手动刀 (鼠标左键拖动)
    bool m_bladeActive = false;
    JZPoint m_bladePrev;

    // 自动刀 (--auto 冒烟用)
    JZPoint m_slashA;
    JZPoint m_slashB;
    int m_slashSteps = 0;
    double m_slashCooldown = 0.0;

    double m_spawnTimer = 0.8;
    uint32_t m_rng = 0x2f6e2b1u;

    int m_score = 0;
    int m_slices = 0;
    int m_missed = 0;
    int m_combo = 0;
    double m_comboTimer = 0.0;
    int m_lives = 3;
    int m_step = 0;
    int m_nextReport = 60;
    bool m_auto = false;
    bool m_done = false;
    bool m_initialized = false;
    std::string m_shotPath;
    bool m_shotDone = false;
};
