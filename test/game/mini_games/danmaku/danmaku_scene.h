#pragma once

#include "JZGameView.h"
#include "JZGameScene.h"
#include "JZSpriteLayer.h"
#include "JZSprite.h"
#include "JZBody.h"
#include "JZPixmap.h"
#include "JZColor.h"
#include "JZPainter.h"

#include <chrono>
#include <string>

// ============================================================================
// 弹幕游戏示例 (test/game/danmaku): 玩法全部在 DanmakuScene 里。
//   * 场景自带循环/相机; update(dt) 每固定步推进弹幕, render() 画三层内容
//   * 四个精灵层: 敌弹 / 玩家弹 / 角色 / 特效 (JZSpriteLayer 绘制队列)
//   * 弹幕 pattern 三连: 环形 / 瞄准 / 螺旋; 碰撞全走 JZBody(AABB)
//   * Shift = 精准模式 (减速 + 判定点), 空格 = 射击, R = 重开
// DanmakuGame 只是宿主: 挂一个 DanmakuScene, 其余不管。
// ============================================================================
class DanmakuScene : public JZGameScene
{
public:
    DanmakuScene();
    void enter(JZGameView* view) override;
    void update(double dt) override;
    void render(JZPainter* p) override;
    std::string debugText() const override;

private:
    void resetGame();
    void makeTextures();      // 离屏 (JZPainter 画进 JZImage) 生成四张纹理
    void firePlayer();
    void spawnRing(int count, double speed);
    void spawnAimed(int count, double speed);
    void spawnSpiral();
    void explode(double x, double y, const JZColor& c, int n);
    void hitPlayer();
    void reportState();

    void drawHud(JZPainter* p);
    void drawOverlay(JZPainter* p);
    void drawErrorOverlay(JZPainter* p);

    JZSpriteLayer m_enemyBullets;   // 敌弹
    JZSpriteLayer m_playerShots;    // 玩家弹
    JZSpriteLayer m_actors;         // 玩家 + Boss (每帧重建)
    JZSpriteLayer m_fx;             // 爆炸/火花

    JZPixmap m_texPlayer;
    JZPixmap m_texBoss;
    JZPixmap m_texGlow;
    JZPixmap m_texShot;

    double m_px = 0, m_my = 0;      // 玩家中心
    double m_bx = 0, m_by = 0;      // Boss 中心
    int m_bossHp = 0, m_bossMaxHp = 0, m_bossLevel = 0;
    int m_score = 0, m_lives = 3;
    int m_invuln = 0;
    int m_fireCd = 0;
    int m_pattern = 0;
    int m_patTick = 0;
    int m_subCd = 0;
    int m_spiralA = 0;
    int m_bossT = 0;
    bool m_over = false;
    bool m_focus = false;
    bool m_initialized = false;     // 首帧尺寸就绪后 resetGame 一次

    int m_lastReportScore = -1;
    int m_lastReportLives = -1;
    std::chrono::steady_clock::time_point m_lastReportAt;

    static constexpr int kMaxBullets = 900;
};
