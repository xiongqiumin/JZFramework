// wasm(浏览器) 版入口: 与 main.cpp 的区别只有"谁来跑主循环"。
//   · Windows: app.exec() 自己转消息循环, 阻塞到退出;
//   · 浏览器 : 主线程不能阻塞 —— exec() 立刻返回, 逻辑由宿主每帧驱动
//     (emscripten_set_main_loop -> JZWebThread::processAndPaint, 见 JZWebThread::run 的注释)。
//
// 构建要点(不在 CMake 里, 见 shоoter 的链接脚本):
//   · 必须与库用**同一组模块宏**(-DHAS_JZWidget/-DHAS_JZCore/...), 否则
//     JZApplication/JZWidget 等类里由宏包住的成员会让两边的布局不一致,
//     new JZApplication() 会分配偏小的对象 → 构造时越界写 → 之后随机踩内存。
#include <emscripten.h>

#include "JZApplication.h"
#include "JZWebThread.h"
#include "main_window.h"

static JZApplication *g_app = nullptr;

static void frame()
{
    if (auto *web = dynamic_cast<JZWebThread *>(g_app->mainThread()))
        web->processAndPaint();   // 事件 + 定时器 + 脏区重绘(Canvas2D 后端)
}

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    g_app = new JZApplication();

    MainWindow *window = new MainWindow();
    window->show();

    emscripten_set_main_loop(frame, 0, 0);
    return 0;
}
