#ifndef JZ_APP_MAIN_H_
#define JZ_APP_MAIN_H_

// Windows GUI 子系统入口适配: 提供 app_main 声明, 由 JZAppMain.lib 的 WinMain 调用。
// 各 exe 仍保留自己的 main/app_main, 不需要改主入口写法。
int app_main(int argc, char* argv[]);

#endif
