#pragma once

#include "JZGameScene.h"

class MarioGame;
class JZPushButton;

// 启动场景: 进入游戏 / 退出游戏
class MenuScene : public JZGameScene
{
public:
    explicit MenuScene(MarioGame* game) : m_game(game) {}

    void enter(JZGameView* view) override;
    void exit() override;
    void renderBackground(JZPainter* p) override;
    void renderHud(JZPainter* p) override;

private:
    void layoutButtons();

    MarioGame* m_game = nullptr;
    JZPushButton* m_playButton = nullptr;
    JZPushButton* m_exitButton = nullptr;
};

// 关卡场景: 把玩法钩子转给 MarioGame
class PlayScene : public JZGameScene
{
public:
    explicit PlayScene(MarioGame* game) : m_game(game) {}

    void enter(JZGameView* view) override;
    void exit() override;
    void step(double dt) override;
    void renderBackground(JZPainter* p) override;
    void renderWorld(JZPainter* p) override;
    void renderHud(JZPainter* p) override;

private:
    MarioGame* m_game = nullptr;
};
