// ---------------------------------------------------------------------------
// agent_cli 桌面版(Win32 子系统)。
//
// 就是个托盘常驻的壳: 配 server.host/port/token/agentId, 拉起/结束同目录的
// agent_cli.exe。真正的 agent 逻辑仍在那一个 exe 里(见 JZAgentCli), 这样
// UI 崩溃/卡住都不会带走正在跑的任务。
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
