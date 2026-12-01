#pragma once

#include "JZGameView.h"
#include "JZGameScene.h"
#include "JZSpriteLayer.h"
#include "JZSprite.h"
#include "JZParticle.h"
#include "JZBody.h"
#include "JZPixmap.h"
#include "JZColor.h"
#include "JZPainter.h"
#include "JZBehaviorTree.h"

#include <chrono>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

// ============================================================================
// 速度是玩法数据, 不进精灵: 由场景侧的并行数组按索引持有。
// JZMotionLayer = JZSpriteLayer + 长度/顺序永远一致的 motion 数组;
// 只覆写会改变索引的 create/removeIf/removeAt/clear, 绘制与查询接口沿用基类。
// ============================================================================
struct JZMotion
{
    double vx = 0;
    double vy = 0;
};

class JZMotionLayer : public JZSpriteLayer
{
public:
    std::vector<JZMotion> motion;   // motion[i] 属于 (*this)[i]

    template <class T = JZSprite, class... A>
    T& create(A&&... a)
    {
        T& s = JZSpriteLayer::create<T>(std::forward<A>(a)...);
        motion.push_back(JZMotion{});
        return s;
    }

    // ⚠ pred 会被调用两次 (先压缩 motion, 再交给基类删除), 必须是纯谓词。
    template <class Pred>
    void removeIf(Pred pred)
    {
        size_t w = 0;
        for (size_t i = 0; i < size(); ++i) {
            if (pred(*at(i)))
                continue;
            if (w != i)
                motion[w] = motion[i];
            ++w;
        }
        motion.resize(w);
        JZSpriteLayer::removeIf(pred);
    }

    void removeAt(size_t index)
    {
        JZSpriteLayer::removeAt(index);
        if (index < motion.size())
            motion.erase(motion.begin() + (std::ptrdiff_t)index);
    }

    void clear()
    {
        motion.clear();
        JZSpriteLayer::clear();
    }

    // 按当前速度推进位置 (每逻辑步一次)。
    void step()
    {
        for (size_t i = 0; i < size(); ++i) {
            JZSprite* s = at(i);
            s->x += motion[i].vx;
            s->y += motion[i].vy;
        }
    }
};

// ============================================================================
// 弹幕游戏示例 (test/game/danmaku): 玩法全部在 DanmakuScene 里。
//   * 场景自带循环/相机; update(dt) 每固定步推进弹幕, render() 画三层内容
//   * 三个精灵层 (敌弹 / 玩家弹 / 角色) + 一个粒子池 (爆炸/火花/枪口)
//   * 弹幕 pattern 三连: 环形 / 瞄准 / 螺旋; 碰撞全走 JZBody(AABB)
//   * Boss 决策走 JZBehaviorTree (JZBehaviorUtility 按血量/冷却评分选弹幕, 见 buildBossTree)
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
    // 三种弹幕 (也是 JZBehaviorUtility 的三个选项)
    enum Pattern { PatRing = 0, PatAimed = 1, PatSpiral = 2, PatCount = 3 };

    void resetGame();
    void makeTextures();      // 离屏 (JZPainter 画进 JZImage) 生成四张纹理
    void firePlayer();
    void spawnRing(int count, double speed);
    void spawnAimed(int count, double speed);
    void spawnSpiral();
    void explode(double x, double y, const JZColor& c, int n);
    void hitPlayer();
    void reportState();

    // ---- Boss 决策 (JZBehaviorUtility: 每轮选一种弹幕, 打满 kPatternTicks 步再重评) ----
    void buildBossTree();
    double scorePattern(JZBehaviorTree& tree, int pattern) const;
    JZBehaviorStatus tickPattern(JZBehaviorTree& tree, int pattern);
    void tickPatternCooldowns();
    static const char* patternName(int pattern);
    static std::string cooldownKey(int pattern);

    void drawHud(JZPainter* p);
    void drawOverlay(JZPainter* p);
    void drawErrorOverlay(JZPainter* p);

    JZMotionLayer m_enemyBullets;   // 敌弹 (速度在 m_enemyBullets.motion)
    JZMotionLayer m_playerShots;    // 玩家弹
    JZSpriteLayer m_actors;         // 玩家 + Boss (每帧重建)
    JZParticleSystem m_fx;          // 爆炸/火花/枪口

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
    int m_spiralA = 0;              // 螺旋弹当前角度 (玩法状态, 不属于决策)
    int m_bossT = 0;

    JZBehaviorTree m_bossTree;             // Boss 决策: 效用评分挑弹幕 + 黑板存节拍
    bool m_over = false;
    bool m_focus = false;
    bool m_initialized = false;     // 首帧尺寸就绪后 resetGame 一次

    int m_lastReportScore = -1;
    int m_lastReportLives = -1;
    std::chrono::steady_clock::time_point m_lastReportAt;

    static constexpr int kMaxBullets = 900;
    static constexpr int kPatternTicks = 200;      // 一种弹幕持续多少逻辑步
    static constexpr int kPatternCooldown = 300;   // 用过后的降权时长 (逻辑步)
};
