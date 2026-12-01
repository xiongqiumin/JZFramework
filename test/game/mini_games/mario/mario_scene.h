#pragma once

#include "JZGameView.h"
#include "JZGameScene.h"
#include "JZPhysics.h"
#include "JZSprite.h"
#include "JZParticle.h"
#include "JZAnimatedSprite.h"
#include "JZSpriteLayer.h"
#include "JZAnimClip.h"
#include "JZTileMap.h"
#include "JZPixmap.h"

#include <memory>
#include <string>

// 超级玛丽式平台跳跃: 玩法全在 MarioScene (相机/循环/JZTileMap/序列动画)。
// 无音频、无外部素材: 图集运行时程序化生成。
class MarioScene : public JZGameScene
{
public:
    static constexpr int kViewW = 960;
    static constexpr int kViewH = 540;
    static constexpr int kTile = 32;
    static constexpr int kMapCols = 80;
    static constexpr int kMapRows = 17;

    MarioScene();
    void enter(JZGameView* view) override;
    void update(double dt) override;

    void setAutoMode(bool on) { m_auto = on; }
    void setShotPath(const std::string& path) { m_shotPath = path; }
    bool finished() const { return m_done; }
    void enterAutoPlay();   // 直接进关卡 (跳过菜单)

protected:
    void renderBackground(JZPainter* p) override;
    void renderWorld(JZPainter* p) override;
    void renderHud(JZPainter* p) override;
    std::string debugText() const override;

private:
    void buildAtlas();
    void buildLevel();
    void resetPlayer();
    void startPlay();
    void stepPlay(double dt);
    void loseLife();
    void report();
    void finish();
    void burstAt(double x, double y, int count, int frame, double size, double gravity);

    JZPixmap m_atlas;
    JZTileset m_tileset;
    JZTileMap m_map;
    // 玩家移动交给通用物理 (轴分离扫掠): 撞墙/贴地/不穿薄砖都由它保证。
    JZPhysicsWorld m_world;

    JZAnimClip m_playerWalk;
    JZAnimClip m_playerJump;
    JZAnimClip m_coinAnim;
    JZAnimClip m_enemyWalk;

    std::shared_ptr<const JZAnimClip> m_walkClip;
    std::shared_ptr<const JZAnimClip> m_jumpClip;
    std::shared_ptr<const JZAnimClip> m_coinClip;
    std::shared_ptr<const JZAnimClip> m_enemyClip;

    JZSpriteLayer m_coins;
    JZSpriteLayer m_enemies;
    JZAnimatedSprite m_player;
    JZParticleSystem m_particles;

    double m_vx = 0;    // 玩家水平速度 (玩法自管, 不进 JZSprite)
    double m_vy = 0;
    bool m_onGround = false;
    double m_prevBottom = 0;

    int m_score = 0;
    int m_collected = 0;
    int m_lives = 3;
    int m_step = 0;
    int m_nextReport = 60;
    bool m_auto = false;
    bool m_done = false;
    bool m_initialized = false;
    std::string m_shotPath;
    bool m_shotDone = false;
};
