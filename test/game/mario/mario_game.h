#pragma once

#include "JZGameView2D.h"
#include "JZScene.h"
#include "JZSprite.h"
#include "JZAnimClip.h"
#include "JZTileMap.h"
#include "JZPixmap.h"

#include <memory>
#include <string>

// ============================================================================
// MarioGame: 超级玛丽式平台跳跃 demo 的画布。
//   * 场景栈由 JZGameView 管: 启动进 MenuScene (进入游戏 / 退出游戏), 再 push PlayScene
//   * 本类只持有玩法状态并向 PlayScene 提供 step/render 方法, 不自己接管主循环
//   * 关卡: JZTileMap; 角色/金币/敌人: JZSprite + 共享 JZAnimClip
// 无音频、无外部素材: 图集在运行时用 JZImage/JZPainter 程序化生成。
// ============================================================================
class MarioGame : public JZGameView2D
{
public:
    static constexpr int kViewW = 960;
    static constexpr int kViewH = 540;
    static constexpr int kTile = 32;
    static constexpr int kMapCols = 80;   // 2560px
    static constexpr int kMapRows = 17;   // 544px

    explicit MarioGame(JZWidget* parent = nullptr);

    void setAutoMode(bool on) { m_auto = on; }
    void setShotPath(const std::string& path) { m_shotPath = path; }
    bool finished() const { return m_done; }
    void enterAutoPlay();   // --auto: 跳过菜单直接进关卡

    // 供 PlayScene 调用的玩法钩子
    void startPlay();
    void stepPlay(double dt);
    void renderPlayBackground(JZPainter* p);
    void renderPlayWorld(JZPainter* p);
    void renderPlayHud(JZPainter* p);

protected:
    void keyPressEvent(JZKeyEvent* event) override;

private:
    void buildAtlas();
    void buildLevel();
    void resetPlayer();
    void loseLife();
    void report();
    void finish();

    JZPixmap m_atlas;             // 8x4 张 32x32 帧的图集
    JZTileset m_tileset;
    JZTileMap m_map;

    JZAnimClip m_playerWalk;
    JZAnimClip m_playerJump;
    JZAnimClip m_coinAnim;
    JZAnimClip m_enemyWalk;

    // 共享给所有精灵的剪辑句柄 (避免每个敌人复制一份帧表)。
    std::shared_ptr<const JZAnimClip> m_walkClip;
    std::shared_ptr<const JZAnimClip> m_jumpClip;
    std::shared_ptr<const JZAnimClip> m_coinClip;
    std::shared_ptr<const JZAnimClip> m_enemyClip;

    JZScene m_coins;
    JZScene m_enemies;
    JZSprite m_player;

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
    std::string m_shotPath;
    bool m_shotDone = false;
};
