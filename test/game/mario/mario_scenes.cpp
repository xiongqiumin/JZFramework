#include "mario_scenes.h"

#include "mario_game.h"

#include "JZApplication.h"
#include "JZColor.h"
#include "JZGameView2D.h"
#include "JZPainter.h"
#include "JZPen.h"
#include "JZPushButton.h"
#include "JZWindow.h"

void MenuScene::enter(JZGameView* view)
{
    JZGameScene::enter(view);
    if (auto* v2 = dynamic_cast<JZGameView2D*>(view))
        v2->setCameraEnabled(false);   // 菜单用屏幕坐标

    if (!m_playButton) {
        m_playButton = new JZPushButton("进入游戏", view);
        connect(&m_playButton->sigClicked, view, [this]() {
            this->view()->pushScene(std::make_shared<PlayScene>(m_game));
        });
    }
    if (!m_exitButton) {
        m_exitButton = new JZPushButton("退出游戏", view);
        connect(&m_exitButton->sigClicked, view, [this]() {
            if (JZWindow* w = this->view()->window())
                w->close();
            else if (jzApp)
                jzApp->quit();
        });
    }
    layoutButtons();
    m_playButton->show();
    m_exitButton->show();
}

void MenuScene::exit()
{
    if (m_playButton) m_playButton->hide();
    if (m_exitButton) m_exitButton->hide();
}

void MenuScene::layoutButtons()
{
    if (!m_playButton || !m_exitButton || !view())
        return;
    const int w = 220, h = 48;
    const int cx = (view()->width() - w) / 2;
    const int cy = view()->height() / 2 - h / 2;
    m_playButton->setGeometry(cx, cy - 40, w, h);
    m_exitButton->setGeometry(cx, cy + 40, w, h);
}

void MenuScene::renderBackground(JZPainter* p)
{
    layoutButtons();   // 首帧时 view 才有真实尺寸, 每帧对齐很便宜
    p->fillRect(0, 0, view()->width(), view()->height(), JZColor(16, 28, 48));
}

void MenuScene::renderHud(JZPainter* p)
{
    p->setPen(JZPen(JZColor(240, 220, 130)));
    p->drawText(view()->width() / 2 - 100, view()->height() / 2 - 110,
                "JZGame Scene Demo");
}

void PlayScene::enter(JZGameView* view)
{
    JZGameScene::enter(view);
    if (auto* v2 = dynamic_cast<JZGameView2D*>(view))
        v2->setCameraEnabled(true);
    m_game->startPlay();
}

void PlayScene::exit()
{
    if (auto* v2 = dynamic_cast<JZGameView2D*>(view()))
        v2->setCameraEnabled(false);
}

void PlayScene::step(double dt)
{
    m_game->stepPlay(dt);
}

void PlayScene::renderBackground(JZPainter* p)
{
    m_game->renderPlayBackground(p);
}

void PlayScene::renderWorld(JZPainter* p)
{
    m_game->renderPlayWorld(p);
}

void PlayScene::renderHud(JZPainter* p)
{
    m_game->renderPlayHud(p);
}
