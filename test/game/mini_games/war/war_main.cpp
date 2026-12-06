// Tile War 独立窗口: 只启动 war, 默认最大化。
//   test_game_war.exe                  手动对战
//   test_game_war.exe --auto           自动验证 (蓝方托管)
//   test_game_war.exe --war-env <port> RL 服务, 等策略连上后开局
//   test_game_war.exe --shot <png>     自动抓一帧
//   test_game_war.exe --map <json>     固定地图 (不传则随机地图)
//   test_game_war.exe --test           跑 check/ 下的寻路用例, 跑完重启地图继续
//   test_game_war.exe --test --case 'straight,pass_*'  只跑匹配的用例 (* ? 通配)
#include "JZAppMain.h"
#include "JZApplication.h"
#include "JZCommandLineParser.h"
#include "JZGameView.h"
#include "JZKeyEvent.h"
#include "JZPlatform.h"
#include "JZResizeEvent.h"
#include "JZShowEvent.h"
#include "JZWindow.h"

#include "war_loading_scene.h"
#include "war_scene.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {
bool g_auto = false;
bool g_test = false;
std::string g_caseFilter;
bool g_warEnv = false;
int g_warEnvPort = 8765;
int g_warEnvWaitMs = 30000;
std::string g_shotPath;
std::string g_mapPath;

bool logicFastMode()
{
    return JZPlatform::getEnv("JZ_GAME_FAST") == "1";
}
}

class WarWindow : public JZWindow
{
public:
    explicit WarWindow(JZWidget* parent = nullptr)
        : JZWindow(960, 600, "Tile War", parent)
    {
    }

    void setView(JZGameView* view) { m_view = view; }

protected:
    void resizeEvent(JZResizeEvent* event) override
    {
        JZWindow::resizeEvent(event);
        if (m_view)
            m_view->setGeometry(0, 0, width(), height());
    }

private:
    JZGameView* m_view = nullptr;
};

class WarView : public JZGameView
{
public:
    explicit WarView(JZWidget* parent = nullptr) : JZGameView(parent) {}

protected:
    void showEvent(JZShowEvent* event) override
    {
        JZGameView::showEvent(event);
        if (m_started)
            return;
        m_started = true;

        WarLoadingScene* loading = new WarLoadingScene([]() {
            WarScene* war = new WarScene();
            war->setAutoMode(g_auto && !g_warEnv && !g_test);
            war->setCheckMode(g_test, g_caseFilter);
            if (g_warEnv)
                war->setEnvServer(true, g_warEnvPort, g_warEnvWaitMs);
            if (!g_shotPath.empty())
                war->setShotPath(g_shotPath);
            if (!g_mapPath.empty())
                war->setMapConfigPath(g_mapPath);
            if (JZPlatform::getEnv("JZ_GAME_FAST") == "1")
                war->setLogicFastMode(true);
            return war;
        });
        if (logicFastMode())
            loading->setLogicFastMode(true);
        addScene(loading);
        pushScene(loading);
        setFocus();
    }

    void keyPressEvent(JZKeyEvent* event) override
    {
        if (event->key() == JZKey::Key_F3) {
            setDebugOverlayEnabled(!debugOverlayEnabled());
            event->accept();
            return;
        }
        if (event->key() == JZKey::Key_Escape) {
            if (JZWindow* w = window())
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

    JZCommandLineParser parser;
    parser.setDescription("Tile War - JZGame standalone");
    parser.addOption("--auto,-a", &g_auto);
    parser.addOption("--test,-t", &g_test);
    parser.addOption("--case,-c", &g_caseFilter);
    parser.addOption("--war-env", &g_warEnvPort);
    parser.addOption("--rl-timeout", &g_warEnvWaitMs);
    parser.addOption("--shot", &g_shotPath);
    parser.addOption("--map,-m", &g_mapPath);
    if (!parser.parse(argc, argv)) {
        std::fprintf(stderr, "%s\n", parser.errorString().c_str());
        return 1;
    }
    g_warEnv = parser.isOptionProvided("--war-env");
    if (g_warEnvWaitMs <= 0)
        g_warEnvWaitMs = 30000;

    JZApplication app;
    WarWindow window;
    WarView view(&window);
    window.setView(&view);
    view.setGeometry(0, 0, window.width(), window.height());

    window.show();
    window.showMaximized();   // 原生窗口已建好, 此时最大化才生效
    view.show();
    return app.exec();
}

int main(int argc, char* argv[])
{
    return app_main(argc, argv);
}
