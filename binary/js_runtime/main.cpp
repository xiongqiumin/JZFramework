// code_runtime - 运行"已编译好的 TS 工程产物"的隔离进程（无 GUI）。
//
// 用法:
//   code_runtime --entry <file.js>   入口 = 那一份 JS；以它**所在的目录**为运行根
//                                    （同时切成进程工作目录，脚本里的相对路径都以它为基准）
//   code_runtime --entry <file.js> -- <arg>...
//                                    `--` 之后的一切原样交给**脚本**：脚本里 process.argv =
//                                    [本 exe, 入口模块, ...这些]（同 `node app.js a b` 的约定）
//   code_runtime                      （不带参数，旧用法）
//     运行根 = 当前工作目录（jzApp->workingDirPath()，等价 Qt 的 QDir::currentPath()），
//     即 main.js 所在的产物目录（如 <工程根>/build）。双击 exe / run.bat 时 cwd 就是
//     包所在目录；要以别的目录为运行根，由调用方设置子进程工作目录。
//
// 行为:
//   1) rt.init(root, entry) 一步完成：设运行根 -> 以主入口那份 js 跑起来
//      （不指定入口时仍按老规矩取运行根下的 main.js；运行根下可读到 project.json 时，
//      里面的"原路径地址/编译时间"等补充信息会用于解析与展示）
//      -> 新建干净引擎会话 -> 以 ESM 模块方式加载并执行 main.js（引擎自动解析
//      import 依赖，扩展名可省略，自动补 .js / index.js；入口具名导出绑定到全局）。
//      找不到 main.js（工程尚未打包/发布）直接报错退出，不回退默认入口。
//   2) 模块 console.* 输出转发到本进程 stdout。
//   3) 出错时，JZEngineRuntime 内部把 JS 栈按 source map 翻译回 TS 源码位置，
//      打印后退出码返回 1；成功返回 0。
//
// 调试模式（--debug / 自身调试开关资源）下额外开两个 HTTP/MCP 服务：
//   --debug-port   （默认 9222）JZRuntimeDebugger：控制 JS 的调试原语（js_eval/断点…，目前 reserved）
//   --ui-mcp-port  （显式给才开，调试模式不默认开）JZUiMcpBridge：控件树语义工具
//                  get_ui_state / ui_screenshot / ui_invoke（事件注入 + 控件直调，
//                  真实驱动 JS 侧控件回调），不固定根窗口，跟随当前活动窗口。
// 没有命令行接口的程序由 JZDriver 按环境变量启动 UI MCP:
//   JZ_UI_MCP_PORT (>0 监听) / JZ_UI_MCP_WINDOW (可选固定目标); 命令行优先。
//
// JZJSEngine 的初始化/调用/栈翻译都封装在 JZEngineRuntime 里，这里只是命令行
// 外壳 + 输出。供 code_agent 及其测试以子进程方式"调用运行时"。
//
// 命令行解析走 JZCommandLineParser（本仓库标准工具，带 usage/help）。
//
// 注意: 本文件尽量不主动 include <windows.h>；但崩溃弹窗用到 JZWidget（JZDialog 间接
// 引入 windows.h），且本文件已通过 JZExeResource.h 引入过 windows.h，属既有情况。

#define _CRT_SECURE_NO_WARNINGS

#include <cstdio>
#include <string>

#include "JZApplication.h"
#include "JZCommandLineParser.h"
#include "JZDir.h"
#include "JZEngineRuntime.h"
#include "JZExeResource.h"
#include "JZFileInfo.h"
#include "JZPlatform.h"
#include "JZRuntimeDebugger.h"
#include "JZTimer.h"

// (JZCrashReport 不再用于 JS 异常: 见 onUnhandledException 处的说明)
#include "JZDialog.h"
#include "JZLabel.h"
#include "JZPushButton.h"
#include "JZMessageBox.h"
#include "JZDebug.h"

// 调试模式下的 UI MCP 服务（控件语义树 / 截图 / 驱动交互）。
// 仅当 JZMcpServer 模块参与构建时可用（JZWidget.cmake 里同一开关编译 JZUiMcpTools.cpp）。
#ifdef HAS_JZMcpServer
#include "JZMcpCore.h"
#include "JZUiMcpTools.h"
#include "JZWindow.h"
#endif

using namespace std;

int main(int argc, char *argv[])
{
    JZApplication app;

    JZCommandLineParser parser;
    parser.setDescription(
        "code_runtime - 运行一份 JS（隔离进程）\n"
        "--entry <file.js> 指定入口，以该文件所在目录为运行根；\n"
        "不给 --entry 时按老规矩：以当前工作目录为运行根，跑下面的 main.js；\n"
        "`--` 之后的一切原样交给脚本（脚本里读 process.argv，见下）；\n"
        "入口缺失时报错退出；存在可见顶层窗口时不自动退出");

    JZCommandLineArgument arg;

    // 调试：--debug / -d 强制开启调试器；否则读自身"调试开关"资源（导出时写入，缺省 true）。
    // --debug-port 指定 HTTP 监听端口（默认 9222）。
    bool cmdDebug = false;
    parser.addOption("--debug,-d", &cmdDebug);
    int debugPort = 9222;
    parser.addOption("--debug-port", &debugPort);
    int uiMcpPort = 0;   // UI MCP 端口; 0 = 不开(除非环境变量已让 JZDriver 启动)
    parser.addOption("--ui-mcp-port", &uiMcpPort);

    // 入口脚本：--entry <file.js>；缺省即运行根下的 main.js（老用法）。
    string cmdEntry;
    parser.addOption("--entry", &cmdEntry);

    // ---- 脚本自己的参数：`--` 之后的一切 ----
    // 约定同 `node app.js a b` / `cargo run -- a b`: 分隔符之后是**被跑的东西**的参数, 不是宿主的。
    // 好处: 脚本要什么形状的参数由脚本定(可能带 -x 这种), 宿主不必替它声明一堆 --xxx。
    // ⚠ JZCommandLineParser 不认 "--"(会被当成未识别选项直接报错) ⇒ 先找到分隔符, 只用它**前面**
    //   那一段去 parse(parse 就是按 argc 从 argv[1] 起扫, 少传一截即等于"看不见后面")。
    // ⚠ 脚本侧拿到的是 [本 exe, 入口模块, ...这里收的] (见 JZJSEngine::setArgs / 全局 process.argv)。
    std::vector<std::string> scriptArgs;
    int hostArgc = argc;
    for (int i = 1; i < argc; ++i)
    {
        if (std::string(argv[i]) != "--")
            continue;
        hostArgc = i;                       // "--" 自己不参与 host 参数解析
        for (int j = i + 1; j < argc; ++j)
            scriptArgs.push_back(argv[j]);
        break;
    }

    if (!parser.parse(hostArgc, argv))
        return 1;   // 防御：真走到这里说明用法不合法

    // 运行根 + 入口：
    //   * 给了 --entry -> 那份 js 所在的目录就是运行根（并切成进程工作目录）；
    //   * 没给        -> 运行根 = 当前工作目录，入口 = 运行根下的 main.js。
    // ⚠ 顺序要紧：先用**原来的** cwd 把 --entry 解析成绝对路径，再切目录 —— 这样 --entry 传
    // 相对路径也照样按启动时的 cwd 解析（切完目录后它就等于运行根了）。
    // 切目录的意义：脚本里所有相对路径（读配置 / 写日志 / sqlite 文件 ...）都以运行根为准，
    // 而不是"启动它的人当时在哪个目录"。
    string absRoot = jzApp->workingDirPath();
    string absEntry;

    if (!cmdEntry.empty())
    {
        absEntry = JZDir(cmdEntry).absolutePath();
        JZFileInfo fi(absEntry);
        if (!fi.exists() || !fi.isFile())
        {
            printf("[code_runtime] entry not found: %s\n", absEntry.c_str());
            fflush(stdout);
            return 1;
        }
        absRoot = fi.path();     // 入口所在的目录（不带文件名）

        if (!JZDir::setCurrentPath(absRoot))
        {
            printf("[code_runtime] setCurrentPath failed: %s\n", absRoot.c_str());
            fflush(stdout);
        }
    }

    // 是否开启调试器：命令行 --debug 优先；否则读自身资源（导出时由 JZExeResource 写入）。
    bool debugMode = cmdDebug;
    if (!debugMode)
    {
        string derr;
        JZExeResource::getDebugFlag(JZPlatform::applicationFilePath(), debugMode, derr);
    }

#ifdef HAS_JZMcpServer
    // UI MCP: 只有命令行显式给端口才起/重建 (覆盖 JZDriver 按 env 起的实例)。
    // 调试模式不默认开; 没给端口时保留 env 的选择(可能已由 JZDriver 启动)。
    if (uiMcpPort > 0)
    {
        if (!JZUiMcpBridge::initialize(uiMcpPort))
            printf("[code_runtime] failed to start ui MCP server (port %d)\n", uiMcpPort);
        else
            printf("[code_runtime] ui MCP listening: http://127.0.0.1:%d/mcp (follows active window)\n",
                   uiMcpPort);
        fflush(stdout);
    }
#endif

    // 调试模式下启动 JZRuntimeDebugger（基于 JZMcpServer 的 HTTP 监听，端点 /mcp）。
    // 用堆对象使其生命周期覆盖整个进程（main 在 app.exec() 返回前不析构）。
    JZRuntimeDebugger* debugger = nullptr;
    if (debugMode)
    {
        debugger = new JZRuntimeDebugger();
        debugger->setEngine(nullptr); // 预留：控制 JS 用，暂未接入引擎
        if (debugger->start(debugPort))
        {
            // ⚠ 这句要说清"它是什么": 调试模式启的是**常驻** HTTP/MCP 服务(不是"跑程序"的开关) ——
            //   实测有人(模型)看到 --debug 就在前台跑它, 命令不退出 ⇒ 撞 timeout。
            printf("[code_runtime] debug HTTP listening: http://127.0.0.1:%d/mcp"
                   "  (常驻调试服务器: 与\"跑程序\"无关, 前台会一直运行)\n", debugPort);
            fflush(stdout);
        }
        else
        {
            printf("[code_runtime] failed to start debug HTTP server"
                   " (端口 %d 可能已被占用; 用 --debug-port 换一个)\n", debugPort);
            fflush(stdout);
            delete debugger;
            debugger = nullptr;
        }
    }

    JZEngineRuntime rt;
    // ⚠ 结尾**不要**再加 "\n": 引擎只发内容(console.log 在 node 里是自己补换行的, 到了我们
    //   这套引擎里那个换行由宿主负责), 而 jzDebug/JZLog 输出时会在结尾补一个 —— 这里再加就
    //   变成"每条日志多一个空行"(2026-09-10 从 printf 换成 jzDebug 时留下的)。
    rt.setLogHandler([](const string &text) {
        jzDebug("%s", text.c_str());
        fflush(stdout);
    });

    // ---- 未处理 JS 异常：打 JS Exception 头 + 弹窗；debug 版可"开始调试"启动服务 ----
    // ⚠ 这里**不能**走 JZCrashReport: 它输出 "Crash Report / Signal: 0 / Backtrace:",
    //   那是"原生崩溃"的形状。agent 见到它会去追 mongoose/socket 的原生 bug, 而实际
    //   往往只是 ReferenceError / TypeError —— 一个纯 JS 层的错。所以只陈述事实。
    bool exceptionReported = false;   // 保证未处理异常只处理一次
    bool crashExit = false;           // 用户选择退出
    bool keepAlive = (debugger != nullptr);   // 异常流程置 true 时保持进程存活（供调试）

    auto reportJsException = [&](const string &tsError) -> string {
        string text = "==================== JS Exception ====================\n";
        text += tsError;
        if (text.back() != '\n')
            text += '\n';
        text += "======================================================\n";
        jzDebug("%s", text.c_str());
        fflush(stdout);
        return text;
    };

    auto onUnhandledException = [&](const string &tsError) {
        if (exceptionReported)
            return;
        exceptionReported = true;

        string shown = tsError;
        if (shown.size() > 1500)
            shown = shown.substr(0, 1500) + "\n...(已截断)";
        reportJsException(tsError);

        if (debugMode)
        {
            // 调试版：提示错误，可"开始调试"启动服务（若尚未启动），随后保持进程存活
            JZDialog dlg(nullptr);
            JZLabel *label = new JZLabel(&dlg);
            label->setText("[运行时错误]\n" + shown);
            label->move(20, 20);
            label->resize(440, 200);
            JZPushButton *startBtn = new JZPushButton(&dlg);
            startBtn->setText("开始调试");
            startBtn->move(70, 240);
            startBtn->resize(120, 34);
            JZPushButton *exitBtn = new JZPushButton(&dlg);
            exitBtn->setText("退出");
            exitBtn->move(270, 240);
            exitBtn->resize(120, 34);
            connect(&startBtn->sigClicked, &dlg, &JZDialog::accept);
            connect(&exitBtn->sigClicked, &dlg, &JZDialog::reject);
            if (dlg.exec() == JZDialog::Accepted)
            {
                if (!debugger)
                {
                    debugger = new JZRuntimeDebugger();
                    debugger->setEngine(nullptr);
                    if (debugger->start(debugPort))
                        printf("[code_runtime] debug HTTP listening: http://127.0.0.1:%d/mcp\n", debugPort);
                    else
                        printf("[code_runtime] failed to start debug HTTP server\n");
                    fflush(stdout);
                }
                keepAlive = true;
            }
            else
            {
                crashExit = true;
                app.exit(1);
            }
        }
        else
        {
            // 非调试版：弹窗提示后退出
            if(jzApp->activeWindow())
            {
                JZMessageBox::information(jzApp->activeWindow(), "JS Exception", shown)->exec();
                crashExit = true;
                app.exit(1);
            }
            else
            {
                // 上面 reportJsException 已经把完整内容打到 stdout 了, 这里不再重复一遍
                // (以前这里再来一次 jzError, 内容是同一份栈, 只是被转义成 \n 的一行)。
                crashExit = true;
                app.exit(1);
            }
        }
    };
    rt.setUnhandledExceptionHandler(onUnhandledException);

    // 脚本自己的参数(`--` 之后收的那些): 交给引擎 ⇒ 脚本里 process.argv = [本 exe, 入口, ...这些]。
    // ⚠ 必须在 init 之前: 引擎是建会话时把它交给 JS 的(oninit 之后也能"就地补齐", 但那是补丁路径)。
    rt.setArgs(scriptArgs);

    bool ok = absEntry.empty() ? rt.init(absRoot) : rt.init(absRoot, absEntry);
    if (!ok)
    {
        jzDebug() << rt.lastError().c_str();
        return 1;
    }

    // 存在可见顶层窗口（如 JS 建的五子棋画布窗口）时也要留在事件循环里，等用户关窗。
    auto hasVisibleTopWindow = []() -> bool {
        for (auto* w : jzApp->topLevelWindows())
            if (w->isVisible() && w->nativeHandle())
                return true;
        return false;
    };

    // 无待执行任务且没有可见窗口 -> 直接结束。退出码取脚本声明的 process.exitCode(没设过 = 0):
    // 这里覆盖"脚本在顶层 process.exitCode = n 之后自然结束"的场景(process.exit(n) 走 app.exit, 见下)。
    if (!keepAlive && !rt.hasPendingJob() && !hasVisibleTopWindow())
        return rt.processExitCodeSet() ? rt.processExitCode() : 0;

    JZTimer check_timer;
    connect(&check_timer.sigTimeout, [&]() {
        // keepAlive 被异常流程置 true 时（调试器已/将启动）不自动退出
        if (keepAlive)
            return;
        // 有可见顶层窗口（如 JS 建的五子棋画布窗口）时保持运行，等用户关窗再退出
        if (hasVisibleTopWindow())
            return;
        if (!rt.hasPendingJob())
            app.quit();
    });
    check_timer.start(100);

    int rc = app.exec();
    // 进程退出码(对齐 Node):
    //   * process.exit(n) 走的是 jzApp->exit(n) ⇒ app.exec() 直接返回 n(与这里一致, 不用额外处理);
    //   * process.exitCode = n 只是**记录**, 自然结束时由这里生效;
    //   * rc != 0 说明宿主自己报过错(未处理 JS 异常 -> app.exit(1)) ⇒ 那种情况优先, 不被脚本的
    //     exitCode 覆盖。
    if (rc == 0 && rt.processExitCodeSet())
        rc = rt.processExitCode();
    return rc;
}
