#pragma once

#include "JZGameView.h"
#include "JZGameScene.h"
#include "JZParticle.h"
#include "JZColor.h"
#include "JZPainter.h"

#include <chrono>
#include <string>
#include <vector>

// 飞行射击示例: 玩法全部在 ShooterScene; ShooterGame 只是挂载场景的宿主。
class ShooterScene : public JZGameScene
{
public:
    ShooterScene();
    void enter(JZGameView* view) override;
    void update(double dt) override;
    void render(JZPainter* p) override;
    std::string debugText() const override;

private:
    void resetGame();
    struct Enemy;
    void firePlayer();
    void spawnEnemy();
    void enemyFire(Enemy& e);
    void hitPlayer();
    void updateGame();
    void reportState();
    void burstAt(double x, double y, int count, int frame, double size);

    void drawBackground(JZPainter* p);
    void drawShip(JZPainter* p, int cx, int cy, const JZColor& c, bool scalePulse);
    void drawEnemy(JZPainter* p, int cx, int cy, int w, int h, int type);
    void drawBullets(JZPainter* p);
    void drawEnemyBullets(JZPainter* p);
    void drawPowerUps(JZPainter* p);
    void drawHud(JZPainter* p);
    void drawOverlay(JZPainter* p);
    void drawErrorOverlay(JZPainter* p);

    struct Star    { int x, y, spd, sz; };
    struct Bullet  { int x, y, vx, vy; };
    struct EBullet { int x, y, vx, vy; };
    struct Enemy   { int x, y, w, h, hp, spd, type, fireCd; };
    struct PowerUp { int x, y, vy, type; };

    int m_playerX = 0, m_playerY = 0;
    int m_playerCd = 0, m_spawnCd = 0, m_invuln = 0;
    int m_score = 0, m_lives = 3;
    int m_multi = 1, m_ring = 0;
    bool m_over = false;
    bool m_initialized = false;

    int m_lastReportScore = -1;
    std::chrono::steady_clock::time_point m_lastReportAt;
    bool m_gameOverReported = false;
    bool m_clearReported = false;

    int m_frameDraws = 0, m_peakDraws = 0;

    std::vector<Star>    m_stars;
    std::vector<Bullet>  m_bullets;
    std::vector<EBullet> m_ebullets;
    std::vector<Enemy>   m_enemies;
    std::vector<PowerUp> m_pwups;
    JZParticleSystem     m_particles;

    static constexpr int kTargetScore = 300;
    static constexpr int kPlayerSpd = 6;
    static constexpr int kBulletSpd = 11;
    static constexpr int kEBulletSpd = 4;
    static constexpr int kMaxEnemy  = 140;
};
