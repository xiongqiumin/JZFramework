// JZGame 合集: 一个 JZGameView + 一个选择场景 + 多个玩法场景。
//   test_game_mini_games.exe                 主菜单, 点击/Enter 进入, Esc 返回/退出
//   test_game_mini_games.exe --auto mario    直接进对应玩法 (自动验证入口)
#include "JZApplication.h"
#include "JZPlatform.h"   // JZ_GAME_FAST 环境变量
#include "JZWindow.h"
#include "JZGameView.h"
#include "JZGameScene.h"
#include "JZListWidget.h"
#include "JZKeyEvent.h"
#include "JZShowEvent.h"
#include "JZColor.h"
#include "JZFont.h"
#include "JZPen.h"
#include "JZBrush.h"
#include "JZRect.h"

#include "danmaku/danmaku_scene.h"
#include "shooter/shooter_scene.h"
#include "mario/mario_scene.h"
#include "war/war_scene.h"
#include "war/war_loading_scene.h"
#include "fruit/fruit_scene.h"

#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {
int g_autoGame = -1;   // -1 菜单, 0 danmaku, 1 shooter, 2 mario, 3 war, 4 fruit
std::string g_shotPath;   // --shot <png>: 自动模式下抓一帧落盘 (冒烟验证用)
bool g_warEnv = false;    // --war-env [port]: 直接进入 war 并启动 RL WebSocket 服务
int g_warEnvPort = 8765;
int g_warEnvWaitMs = 30000;  // 等 RL 客户端连接的超时时间
}

class GameItem : public JZListWidgetItem
{
public:
    GameItem(const std::string& title, const std::string& desc, const std::string& tag)
        : JZListWidgetItem(title), m_desc(desc), m_tag(tag) {}

    int heightForWidth(int) override { return 76; }

    void paint(JZPainter& p, const JZRect& r, const JZListItemPaintInfo& info) override
    {
        JZColor card = info.selected ? JZColor(58, 84, 132) : JZColor(32, 40, 58);
        JZColor edge = info.selected ? JZColor(130, 200, 255) : JZColor(64, 76, 100);
        p.fillRect(r.x(), r.y(), r.width(), r.height(), card);
        p.setPen(JZPen(edge, info.selected ? 2 : 1));
        p.drawRect(r.x(), r.y(), r.width(), r.height());

        p.fillRect(r.x() + 12, r.y() + 16, 44, 44,
                   info.selected ? JZColor(90, 180, 255) : JZColor(70, 92, 130));
        JZFont num(18);
        p.setFont(num);
        p.setPen(JZPen(JZColor::White));
        p.drawText(r.x() + 24, r.y() + 28, m_tag.c_str());

        JZFont title(18);
        p.setFont(title);
        p.drawText(r.x() + 70, r.y() + 17, text().c_str());
        JZFont sub(13);
        p.setFont(sub);
        p.setPen(JZPen(JZColor(175, 190, 215)));
        p.drawText(r.x() + 70, r.y() + 45, m_desc.c_str());
    }

private:
    std::string m_desc;
    std::string m_tag;
};

// 帮助场景: 纯 painter 绘制, 从菜单激活, Esc 由 CollectionView 统一返回。
class HelpScene : public JZGameScene
{
public:
    void renderBackground(JZPainter* p) override
    {
        const int w = width(), h = height();
        p->fillRect(0, 0, w, h, JZColor(12, 16, 28));
        p->fillRect(60, 40, w - 120, h - 100, JZColor(24, 32, 50));
        p->setPen(JZPen(JZColor(80, 120, 170), 1));
        p->drawRect(60, 40, w - 120, h - 100);

        JZFont title(32);
        p->setFont(title);
        p->setPen(JZPen(JZColor(235, 242, 255)));
        p->drawText(92, 66, "Help / Controls");

        JZFont head(17);
        p->setFont(head);
        p->setPen(JZPen(JZColor(120, 200, 255)));
        const char* sections[] = {
            "Menu        Click / Enter to play, Esc to go back or quit",
            "Danmaku     Arrow/WASD move, Space fire, Shift focus, R restart",
            "Shooter     Arrow/WASD move, Space fire, R restart",
            "Mario       Left/Right move, Space/Up jump, R restart",
            "Tile War     left select/drag, right target, A+left attack-move, Ctrl+1..9 groups",
            "Fruit       Hold left mouse and swipe across fruit, R restart",
            "Auto        --auto danmaku|shooter|mario|war|fruit enters a game directly",
            "Debug       F3 toggles the FPS / scene stats overlay",
        };
        int y = 126;
        for (const char* line : sections) {
            p->drawText(92, y, line);
            y += 52;
        }

        JZFont foot(15);
        p->setFont(foot);
        p->setPen(JZPen(JZColor(170, 190, 220)));
        p->drawText(92, h - 84, "Press Esc to return to the menu");
        p->drawText(92, h - 60, "Scenes own their loop; click a card to push a gameplay scene.");
    }
};

class SelectScene : public JZGameScene
{
public:
    void onShow() override
    {
        if (m_list)
            return;                    // onShow 每次显示都会调, 控件只建一次
        m_list = new JZListWidget(this);
        m_list->setBackgroundColor(JZColor(24, 30, 44));
        m_list->setDynamicItemHeight(true);
        m_list->setSpacing(10);
        m_list->setContentPadding(10, 10, 10, 10);
        m_list->appendItem(new GameItem("Danmaku", "弹幕 / 序列动画 / AABB 碰撞", "01"));
        m_list->appendItem(new GameItem("Shooter", "纵版射击 / 道具 / 矩阵变换", "02"));
        m_list->appendItem(new GameItem("Mario", "平台跳跃 / TileMap / 序列动画", "03"));
        m_list->appendItem(new GameItem("Tile War", "方格战棋 / 随机地图 / 双城堡 / 自动出兵战斗", "04"));
        m_list->appendItem(new GameItem("Fruit", "切水果 / 抛物运动学 / 刀线胶囊判定 / 半圆切口", "05"));
        m_list->appendItem(new GameItem("Help", "按键说明 / 本示例结构", "06"));
        m_list->appendItem(new GameItem("Exit", "退出小游戏合集", "x"));
        m_list->setCurrentIndex(0);
        connect(&m_list->sigActivated, this, [this](int index) {
            JZGameView* v = view();
            if (!v)
                return;
            if (index == 5) {
                v->pushScene(new HelpScene());
            } else if (index == 6) {
                if (JZWindow* w = v->window())
                    w->close();
            } else {
                // 菜单点进去时, 菜单自己的循环正跑着: 先把它停表, 免得创建场景
                // 的那几百 ms 被当成"逻辑落后" (固定定时器容差只有 ~480ms)。
                JZGameScene* cur = v->currentScene();
                if (cur)
                    cur->pause();
                JZGameScene* next = createGame(index, false);
                if (!next && cur)
                    cur->resume();
                v->pushScene(next);      // pushScene 内部会 hideScene(cur), 幂等
            }
        });
        relayout();
        m_list->setFocus();
    }

    void resizeEvent(JZResizeEvent* event) override
    {
        JZGameScene::resizeEvent(event);
        relayout();
    }

    void renderBackground(JZPainter* p) override
    {
        const int w = width(), h = height();
        p->fillRect(0, 0, w, h, JZColor(14, 18, 30));
        for (int y = 0; y < h; y += 4) {
            int a = (int)(18 * (1.0 - (double)y / h));
            p->fillRect(0, y, w, 2, JZColor(40, 70, 120, (uint8_t)a));
        }
        JZFont title(38);
        p->setFont(title);
        p->setPen(JZPen(JZColor(235, 242, 255)));
        p->drawText(48, 36, "JZGame Mini Games");
        JZFont sub(15);
        p->setFont(sub);
        p->setPen(JZPen(JZColor(150, 170, 205)));
        p->drawText(50, 84, "Click or Enter to play    Esc to go back / quit");
    }

    static JZGameScene* createGame(int index, bool autoMode)
    {
        // 场景构造要轻量: war 素材改由 WarLoadingScene 分步加载, 构造本身不再读盘。
        // 若构造耗时落在别的场景循环里, 固定定时器会把它算成"逻辑落后" -> 报错页。
        const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        JZGameScene* scene = createGameInner(index, autoMode);
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        std::printf("[mini] scene %d created in %.0fms\n", index, ms);
        // JZ_GAME_FAST=1: 逻辑快跑 (定时器全力跑, dt 仍按 16ms) —— 后台验证用。
        // 必须 startLoop 前设: start() 时读 fast 标志决定是否自排第一拍。
        if (scene && JZPlatform::getEnv("JZ_GAME_FAST") == "1") {
            scene->setLogicFastMode(true);
            std::printf("[mini] logic fast mode ON\n");
            std::fflush(stdout);
        }
        return scene;
    }

    static JZGameScene* createGameInner(int index, bool autoMode)
    {
        if (index == 0) return new DanmakuScene();
        if (index == 1) return new ShooterScene();
        if (index == 2) {
            MarioScene* mario = new MarioScene();
            mario->setAutoMode(autoMode);
            if (!g_shotPath.empty())
                mario->setShotPath(g_shotPath);
            return mario;
        }
        if (index == 3) {
            // war 素材改为加载画面分步读; 这里只返回加载场景, WarScene 的构造/配置延后。
            return new WarLoadingScene([autoMode]() {
                WarScene* war = new WarScene();
                war->setAutoMode(autoMode);   // --auto: 蓝方一起交给托管
                if (g_warEnv)
                    war->setEnvServer(true, g_warEnvPort, g_warEnvWaitMs);  // RL: 等客户端连上才开局
                if (!g_shotPath.empty())
                    war->setShotPath(g_shotPath);
                return war;
            });
        }
        FruitScene* fruit = new FruitScene();
        fruit->setAutoMode(autoMode);
        if (!g_shotPath.empty())
            fruit->setShotPath(g_shotPath);
        return fruit;
    }

private:
    void relayout()
    {
        if (!m_list)
            return;
        m_list->setGeometry(width() / 2 - 250, 120, 500, 450);
    }

    JZListWidget* m_list = nullptr;
};

class CollectionView : public JZGameView
{
public:
    explicit CollectionView(JZWidget* parent = nullptr) : JZGameView(parent) {}

    // 先把要进场的场景构造好再 pushScene, 避免构造耗时落在已有场景的循环里
    // 被固定定时器判成"逻辑落后"。war 的重活已经交给加载画面分步做。
    void showEvent(JZShowEvent* event) override
    {
        JZGameView::showEvent(event);
        if (m_started)
            return;
        m_started = true;

        JZGameScene* menu = new SelectScene();
        JZGameScene* autoGame = (g_autoGame >= 0)
            ? SelectScene::createGame(g_autoGame, !g_warEnv) : nullptr;

        addScene(menu);                       // 只注册, 不显示 (此时没有任何循环)
        if (autoGame)
            addScene(autoGame);
        pushScene(menu);                      // 这里才开始跑第一个逻辑循环
        if (autoGame)
            pushScene(autoGame);
    }

protected:
    void keyPressEvent(JZKeyEvent* event) override
    {
        if (event->key() == JZKey::Key_F3) {
            setDebugOverlayEnabled(!debugOverlayEnabled());
            event->accept();
            return;
        }
        if (event->key() == JZKey::Key_Escape) {
            if (canPopScene())
                popScene();
            else if (JZWindow* w = window())
                w->close();
            event->accept();
            return;
        }
        JZGameView::keyPressEvent(event);
    }

private:
    bool m_started = false;
};

int app_main(int argc, char* argv[])
{
    const std::string waitEnv = JZPlatform::getEnv("WAR_RL_WAIT_MS");
    if (!waitEnv.empty())
        g_warEnvWaitMs = (int)std::strtol(waitEnv.c_str(), nullptr, 10);

    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--war-env")) {
            g_warEnv = true;
            g_autoGame = 3;
            if (i + 1 < argc && std::isdigit((unsigned char)argv[i + 1][0]))
                g_warEnvPort = (int)std::strtol(argv[++i], nullptr, 10);
        } else if (!std::strcmp(argv[i], "--rl-timeout") && i + 1 < argc) {
            g_warEnvWaitMs = (int)std::strtol(argv[++i], nullptr, 10);
        } else if (!std::strcmp(argv[i], "--auto") && i + 1 < argc) {
            const std::string name = argv[++i];
            if (name == "danmaku") g_autoGame = 0;
            else if (name == "shooter") g_autoGame = 1;
            else if (name == "mario") g_autoGame = 2;
            else if (name == "war") g_autoGame = 3;
            else if (name == "fruit") g_autoGame = 4;
        } else if (!std::strcmp(argv[i], "--shot") && i + 1 < argc) {
            g_shotPath = argv[++i];
        }
    }
    if (g_warEnvWaitMs <= 0)
        g_warEnvWaitMs = 30000;

    JZApplication app;
    JZWindow window(960, 600, "JZGame Mini Games");
    window.setFixedSize(window.width(), window.height());
    CollectionView view(&window);
    view.setGeometry(0, 0, window.width(), window.height());
    window.show();
    view.show();
    return app.exec();
}

int main(int argc, char* argv[])
{
    return app_main(argc, argv);
}
