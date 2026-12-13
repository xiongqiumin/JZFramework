// ---------------------------------------------------------------------------
// agent_cli 桌面版(Win32 子系统)。
//
// 托盘常驻的壳, 并且 **agent 就跑在它的进程里**(见 CliThread): 配好
// server.host/port/token/agentId 点「保存并启动」= 在本进程的一个 JZThread 上起
// JZAgentCli, 不再 exec agent_cli.exe。窗口与 agent 各跑各的事件循环, 所以互相压不住。
// ---------------------------------------------------------------------------
#include "JZApplication.h"
#include "DesktopCliWindow.h"

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    JZApplication app;
    // 托盘常驻: 窗口 hide 之后程序还得活着(默认"最后一个窗口关掉就退"会让收进托盘直接退出)
    app.setQuitOnLastWindowClosed(false);

    DesktopCliWindow window;
    window.resize(580, 440);
    window.show();              // 先有原生窗口, 托盘才拿得到 HWND
    window.installTray();
    window.autoStartIfConfigured();

    return app.exec();
}
