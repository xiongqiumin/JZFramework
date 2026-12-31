#include "JZApplication.h"
#include "JZWindow.h"
#include "main_window.h"
#ifdef HAS_JZMcpServer
#include "JZUiMcpTools.h"
#include "JZMcpCore.h"
#endif

#include <cstring>

extern int runWindowTimerBench(int argc, char** argv);
extern int runSleepBench(int argc, char** argv);
extern int runGestureCheck();     // gesture_check.cpp: 手势分发自检(不需要平台识别器)
extern int runPixmapCheck();      // pixmap_check.cpp: JZPixmap 往返自检(只走公开 API)

int runGuiApp(int argc, char* argv[])
{
    JZApplication app;

    MainWindow window;            // JZWindow subclass: the window itself
    window.resize(800, 600);
    window.setTitle("JZWidget Widgets");
    window.show();   // not shown = not displayed

#ifdef HAS_JZMcpServer
    // AI-Native: 全局唯一 MCP server — 读(get_ui_state/ui_screenshot) + 写(ui_invoke)
    // 目标窗口不记在服务里: 调用时带 window=id (ui_windows 给出), 省略就是当前活动窗口。
    JZUiMcpBridge* mcp = JZUiMcpBridge::instance();
    mcp->core()->setInstructions(
        "JZWidget 控件演示窗口的自动化工具。先 get_ui_state 看语义树 "
        "(className/viewId/text/boundsInScreen/能力位), 再 ui_invoke 驱动交互, "
        "ui_screenshot 截图核对结果。");
    if (!mcp->listenHttp("127.0.0.1",9602))
        return 1;
#endif

    return app.exec();
}

int main(int argc, char* argv[])
{
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--window-bench") == 0)
            return runWindowTimerBench(argc, argv);
        if (std::strcmp(argv[i], "--sleep-bench") == 0)
            return runSleepBench(argc, argv);
        if (std::strcmp(argv[i], "--gesture-check") == 0)
            return runGestureCheck();
        if (std::strcmp(argv[i], "--pixmap-check") == 0)
            return runPixmapCheck();
    }
    return runGuiApp(argc, argv);
}
