#include "JZApplication.h"
#include "JZWindow.h"
#include "JZDebug.h"
#include "JZCrashReport.h"
#include "mario_game.h"

#include <cstring>
#include <string>

// 横版平台跳跃 demo (test/game/mario)
//   test_game_mario.exe           正常窗口: ←/→ 移动, Space/↑ 跳, R 重开
//   test_game_mario.exe --auto   自动右跑+跳过缺口, 打印 [mario] 状态行, 到终点退出
int app_main(int argc, char* argv[])
{
    bool autoMode = false;
    std::string shotPath;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--auto") == 0)
            autoMode = true;
        else if (std::strcmp(argv[i], "--shot") == 0 && i + 1 < argc)
            shotPath = argv[++i];
    }

    JZCrashReportManager::instance()->init(nullptr);

    JZApplication app;

    JZWindow window(MarioGame::kViewW, MarioGame::kViewH, "JZGame Mario - TileMap + Sprite Anim");
    window.setFixedSize(window.width(), window.height());

    MarioGame game(&window);
    game.setGeometry(0, 0, window.width(), window.height());
    game.setAutoMode(autoMode);
    game.setShotPath(shotPath);
    game.show();
    if (autoMode)
        game.enterAutoPlay();   // show 之后 view 才有尺寸, 相机/关卡按真实视口初始化

    window.show();
    return app.exec();
}

int main(int argc, char* argv[])
{
    return app_main(argc, argv);
}
