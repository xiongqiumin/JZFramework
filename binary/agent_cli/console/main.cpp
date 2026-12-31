// agent_cli_console —— agent_cli 的**本地命令行控制台**（不连 server）
//
// 为什么单独一个 exe:
//   agent_cli 现在是"被 server 调度、只认控制面下发任务"的执行代理，本地想直接跑一条
//   任务(或交互式试试)时不该起 server；这里复用同一套 agent_cli_core(配置解析 +
//   JZAgentCli + JZAgentCliTask)，把宿主换成"命令行": 进程内 submitTaskForHost，
//   接 JZAgent 的信号实时打印过程。
//
// 与 agent_cli / agent_cli_test 的关系:
//   * agent_cli:        managed 模式，连 server hub 收任务(不提供本地输入)；
//   * agent_cli_test:   评测 harness，读用例集批量跑并打分；
//   * agent_cli_console: 本地直接跑 —— --prompt 单条，或默认交互式逐条输入。
//
// 能力边界(没有 hub):
//   * 可用: 终端/文件/联网搜索抓取/MCP/记忆/verify(脚本或 LLM 评审)/程序映射/权限档位；
//   * 不可用: 群工具(group_info/call_bot/...)、远端节点 remote_ssh、file_sync、
//            事件上报、上下文增量缓存(这些依赖 server)。
//   配置里的 server.host/port/token 会被忽略(本程序不连控制面)。
//
// 模型配置: 本地不走 server 下发，必须从配置文件的 llm.models[] 读
//   (name / url / contextWindow 必填, token 可空)；命令行不提供模型覆盖选项。
// Goal 评审模型 / 最大验证轮次同样读配置(verify.model / verify.maxRounds)。
//
// 模式(互斥关系):
//   -i                       交互控制台(默认；逐条输入任务, /exit 退出)
//   --prompt "..." [--verify "<cmd>"]   跑完退出；--verify 为脚本验证命令(退出码判定),
//                            与 --goal 互斥(不能同时给)
//   --goal "..."             跑完退出；Goal 模式(独立评审 sub-agent 按目标逐轮验收),
//                            不给 --prompt 时把 --goal 文本本身当作任务描述
//
// 用法:
//   agent_cli_console -c cli_console.json                       # 交互控制台(默认)
//   agent_cli_console -c cli_console.json -i                    # 显式交互
//   agent_cli_console -c cli_console.json -p "任务内容"          # 单条执行后退出
//   agent_cli_console -c cli_console.json -p "任务内容" --verify "pytest -q"
//   agent_cli_console -c cli_console.json -p "任务内容" --goal "验收标准/目标"
//   agent_cli_console -c cli_console.json --goal "验收标准/目标"
//   agent_cli_console -c cli_console.json --check               # 只校验/打印配置

#include <stdio.h>
#include <stdlib.h>

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "JZAgentCli.h"
#include "JZApplication.h"
#include "JZCommandLineParser.h"
#include "JZDir.h"
#include "JZEventLoop.h"
#include "JZFileInfo.h"
#include "JZGlobal.h"
#include "JZJson.h"
#include "JZLog.h"
#include "JZPlatform.h"
#include "JZDebug.h"
#include "JZCliConfigIO.h"
#include "JZConsoleConfig.h"   // console 自己的配置文件类型(cli_console.json)
#include "JZStd.h"

using namespace std;

static const char *kAgentCliConsoleVersion = "1.0.0";

static string pathJoin(const string &dir, const string &name)
{
    if (dir.empty())
        return name;
    char last = dir.back();
    if (last == '/' || last == '\\')
        return dir + name;
    return dir + "/" + name;
}

// 单行过程输出: 折叠换行、截断长度, 免得长文本把控制台刷爆
static string consoleOneLine(const string &text, int maxLen)
{
    string t = text;
    for (char &c : t)
        if (c == '\r' || c == '\n')
            c = ' ';
    if ((int)t.size() > maxLen)
        t = t.substr(0, maxLen) + "…";
    return t;
}

static void printCheck(const string &configPath, const JZCliTaskConfig &config,
                       const string &goal, const string &verifyCmd)
{
    printf("配置文件: %s\n", configPath.c_str());
    printf("  代理名      %s v%s\n", config.agentName.c_str(), config.version.c_str());
    const JZCliModelEntry *m = config.model.find(config.selectedModel);
    printf("  模型        %s @ %s\n",
           config.selectedModel.empty() ? "(未配置)" : config.selectedModel.c_str(),
           (m && !m->url.empty()) ? m->url.c_str() : "(未配置)");
    printf("  上下文窗口  %d\n", m ? m->contextWindow : 0);
    printf("  工作区      %s\n",
           (config.rootDir.empty() ? string(JZDir::currentPath() + " (取进程目录)") : config.rootDir).c_str());
    printf("  权限档位    %s\n",
           config.profile == PermissionProfile::Strict ? "strict" :
           config.profile == PermissionProfile::Loose ? "loose" : "standard");
    printf("  验证        mode=%s  maxRounds=%d%s\n",
           config.verifyMode == JZVerifyMode::Llm ? "llm" : "script",
           config.verifyMaxRounds,
           config.verifyModel.empty() ? "" : ("  model=" + config.verifyModel).c_str());
    printf("  运行模式    本地控制台(不连接 server%s)\n",
           config.managed() ? "; 配置里的 server.* 被忽略" : "");
    if (!goal.empty())
        printf("  Goal        %s\n", consoleOneLine(goal, 160).c_str());
    if (!verifyCmd.empty())
        printf("  Verify命令  %s\n", consoleOneLine(verifyCmd, 160).c_str());
    printf("  日志        %s\n",
           config.logFile.empty() ? "(不落盘, 只有控制台)" : config.logFile.c_str());
}

// ---------------------------------------------------------------------------
// 控制台驱动: 进程内提交任务, 打印思考/回复/工具调用/结果。
//   (驱动方式同 test/agent_cli_test.cpp 的 submitTaskForHost + JZAgent 信号监控)
// ---------------------------------------------------------------------------
class LocalConsole : public JZObject
{
public:
    LocalConsole(JZAgentCli *cli, const JZCliTaskConfig &config,
                 const string &goal = string(), const string &verifyCmd = string())
        : m_cli(cli), m_config(config), m_goal(goal), m_verifyCmd(verifyCmd)
    {
    }

    int run(const string &oneShot, bool interactive)
    {
        if (interactive)
        {
            printf("agent_cli 本地控制台（不连 server）\n");
            printf("  代理  %s  模型  %s  工作区  %s\n",
                   m_config.agentName.c_str(),
                   m_config.selectedModel.empty() ? "(无)" : m_config.selectedModel.c_str(),
                   m_config.rootDir.c_str());
            if (!m_goal.empty())
                printf("  Goal  %s\n", consoleOneLine(m_goal, 160).c_str());
            printf("  输入任务内容回车执行；/exit 退出\n");
            fflush(stdout);
        }
        while (true)
        {
            string prompt;
            if (interactive)
            {
                printf("> ");
                fflush(stdout);
                if (!std::getline(std::cin, prompt))
                    break;
                prompt = str_trimmed(prompt);
                if (prompt.empty())
                    continue;
                if (prompt == "/exit" || prompt == "/quit")
                    break;
            }
            else
            {
                prompt = oneShot;
            }

            const int rc = runTask(prompt);
            if (!interactive)
                return rc;
        }
        return 0;
    }

private:
    void printTag(const char *tag, const string &text, int maxLen)
    {
        const string t = consoleOneLine(text, maxLen);
        if (t.empty())
            printf("%s\n", tag);
        else
            printf("%s %s\n", tag, t.c_str());
        fflush(stdout);
    }

    void flushStream()
    {
        if (!m_think.empty())
        {
            printTag("[思考]", m_think, 240);
            m_think.clear();
        }
        if (!m_say.empty())
        {
            printTag("[回复]", m_say, 300);
            m_say.clear();
        }
    }

    void attachAgent(JZAgent *agent)
    {
        if (!agent)
            return;
        connect(&agent->sigThinking, this, [this](const string &s) { m_think += s; });
        connect(&agent->sigReply, this, [this](const string &s) { m_say += s; });
        connect(&agent->sigToolCall, this, [this](const ToolCall &c) {
            flushStream();
            printTag("[工具]", c.function_name + " " + c.function_args, 240);
        });
        connect(&agent->sigToolResult, this, [this](const ToolCallResult &r) {
            flushStream();
            printTag(r.isOk ? "[结果]" : "[结果-失败]", r.result, 240);
        });
        connect(&agent->sigError, this, [this](const string &e) {
            flushStream();
            printTag("[错误]", e, 300);
        });
    }

    int runTask(const string &prompt)
    {
        m_think.clear();
        m_say.clear();
        m_finished = false;
        m_status.clear();
        m_error.clear();
        m_verifyOut.clear();
        m_rounds = 0;

        JZEventLoop loop;
        jz_hub::TaskSubmitBody req;
        req.prompt = prompt;

        // 验证方式(与 --goal 互斥, 由 main 校验):
        //   Goal 模式: 任务级只覆盖评审提示词(verify_mode=llm); 评审模型与最大轮次
        //              从配置读(verify.model / verify.maxRounds), 不在命令行覆盖。
        //   --verify : 脚本验证命令(强制 script 模式); 超时/轮次取配置 verify.*。
        if (!m_goal.empty())
        {
            req.verify_mode = JZOptional<string>::Some("llm");
            req.verify_prompt = JZOptional<string>::Some(m_goal);
        }
        else if (!m_verifyCmd.empty())
        {
            req.verify_mode = JZOptional<string>::Some("script");
            req.verify_cmd = m_verifyCmd;
        }

        string submitErr;
        m_cli->submitTaskForHost(
            req,
            [this, &loop](const jz_hub::TaskEndResult &r) { onTaskDone(r, loop); },
            [this](JZAgentCliTask *t) { attachAgent(t ? t->agent() : nullptr); },
            submitErr);

        if (!m_finished)
            loop.exec();

        flushStream();
        if (!m_finished)
        {
            printf("[失败] 任务提交失败: %s\n", submitErr.c_str());
            fflush(stdout);
            return 1;
        }
        if (m_status == "success")
        {
            printf("[完成] status=%s  verify轮次=%d\n", m_status.c_str(), m_rounds);
            fflush(stdout);
            return 0;
        }
        printf("[失败] status=%s  error=%s\n",
               m_status.empty() ? "(none)" : m_status.c_str(),
               m_error.empty() ? "(无)" : m_error.c_str());
        if (!m_verifyOut.empty())
            printf("       verify: %s\n", consoleOneLine(m_verifyOut, 300).c_str());
        fflush(stdout);
        return 1;
    }

    void onTaskDone(const jz_hub::TaskEndResult &r, JZEventLoop &loop)
    {
        flushStream();
        m_finished = true;
        m_status = r.status;
        m_error = r.error;
        m_verifyOut = r.last_verify_output;
        m_rounds = r.verify_rounds;
        if (loop.isRunning())
            loop.quit();
    }

    JZAgentCli *m_cli = nullptr;
    JZCliTaskConfig m_config;
    string m_goal;          // 非空 = Goal 模式(verify_mode=llm + 该提示词; 评审模型/轮次读配置)
    string m_verifyCmd;     // 非空 = 脚本验证命令(--verify; 与 m_goal 互斥)
    string m_think;
    string m_say;
    string m_status;
    string m_error;
    string m_verifyOut;
    int m_rounds = 0;
    bool m_finished = false;
};

int main(int argc, char *argv[])
{
    JZCommandLineParser parser;
    parser.setDescription("agent_cli 的本地命令行控制台(不连 server)\n"
                          "                    模型等参数都从配置文件读(cli_console.json)\n");

    string cmdConfig;
    parser.addOption(JZCommandLineOption("--config", "-c",
        "配置文件路径(默认 exe 同目录 cli_console.json)"), &cmdConfig);

    bool cmdInit = false;
    parser.addOption(JZCommandLineOption("--init", "",
        "生成默认 cli_console.json 后退出(不启动)"), &cmdInit);

    bool cmdCheck = false;
    parser.addOption(JZCommandLineOption("--check", "",
        "校验配置并打印生效配置后退出(不启动)"), &cmdCheck);

    bool cmdConsole = false;
    parser.addOption(JZCommandLineOption("--console", "-i",
        "交互式控制台(默认；给了 --prompt / --goal 时跑完退出)"), &cmdConsole);

    string cmdPrompt;
    parser.addOption(JZCommandLineOption("--prompt", "-p",
        "执行一条任务后退出(非交互, 可配 --verify)"), &cmdPrompt);

    // ---- Goal 模式: 独立评审 sub-agent 按目标/验收标准逐轮验收(verify.mode=llm) ----
    //      评审模型 / 最大轮次从配置读(verify.model / verify.maxRounds), 不再提供命令行覆盖。
    string optGoal;
    parser.addOption(JZCommandLineOption("--goal", "",
        "Goal 模式: 评审 sub-agent 按该目标/验收标准判定, 未通过则把理由喂回继续下一轮;"
        " 跑完退出(与 --verify 互斥)"), &optGoal);

    // ---- 脚本验证命令(退出码判定): 配合 --prompt 使用, 跑完退出; 与 --goal 互斥 ----
    string optVerify;
    parser.addOption(JZCommandLineOption("--verify", "",
        "--prompt 任务的脚本验证命令(退出码判定, 跑完退出; 与 --goal 互斥)"), &optVerify);

    bool cmdVersion = false;
    parser.addOption(JZCommandLineOption("--version", "-v",
        "打印版本与构建信息后退出(不需要配置文件)"), &cmdVersion);

    if (!parser.parse(argc, argv))
        return 2;

    if (cmdVersion)
    {
        printf("agent_cli_console %s\n  %s\n", kAgentCliConsoleVersion, jzBuildInfo());
        return 0;
    }

    // 验证方式互斥: --verify(脚本命令) 与 --goal(LLM 评审) 只能选一种。
    if (!optVerify.empty() && !optGoal.empty())
    {
        printf("--verify 与 --goal 互斥: 只能选一种验证方式\n");
        return 2;
    }
    if (!optVerify.empty() && cmdPrompt.empty())
    {
        printf("--verify 需要配合 --prompt 使用(--verify 是 --prompt 任务的脚本验证命令)\n");
        return 2;
    }
    // 一次性模式: --prompt / --goal 都是跑完退出(交互模式只在两者都没给时进入)。
    //   --goal 不给 --prompt 时, 把 goal 文本本身当作任务描述。
    string runPrompt = cmdPrompt;
    if (!optGoal.empty() && runPrompt.empty())
        runPrompt = optGoal;
    const bool oneShot = !cmdPrompt.empty() || !optGoal.empty();

    // 早于所有 jzStdout/jzStderr: JZLogManager 继承 JZObject, 首次构造需要 jzApp 已就绪
    JZApplication app;

    string configPath = cmdConfig.empty()
        ? pathJoin(JZPlatform::applicationDirPath(), "cli_console.json")
        : cmdConfig;

    if (cmdInit)
    {
        string err;
        if (!JZConsoleConfig::writeDefault(configPath, err))
        {
            jzStdout("%s\n", err.c_str());
            return 2;
        }
        jzStdout("已生成默认配置文件: %s\n", configPath.c_str());
        return 0;
    }

    // agent_cli_console 的配置文件(cli_console.json) → 运行时统一配置
    JZConsoleConfig fileConfig;
    string err;
    if (!JZConsoleConfig::load(configPath, fileConfig, err))
    {
        jzStdout("%s\n", err.c_str());
        return 2;
    }
    JZCliTaskConfig config = fileConfig.taskConfig;

    if (cmdCheck)
    {
        printCheck(configPath, config, optGoal, optVerify);
        return 0;
    }

    // 本地运行: 必须在配置里有可用模型(server 不下发)
    const JZCliModelEntry *model = config.model.find(config.selectedModel);
    if (config.selectedModel.empty() || !model || model->url.empty())
    {
        jzStdout("本地运行需要模型: 在配置文件的 llm.models[] 写 name/url/contextWindow\n");
        return 2;
    }

    // 日志: 与 agent_cli 同口径(General 走控制台; Agent 回合诊断只在配了 logFile 时落盘)
    {
        JZLogModuleConfig general;
        general.name = "General";
        general.type = JZLogModuleConfig::Console;
        JZLogManager::instance()->setModuleConfig(LogModule_General, general);

        JZLogModuleConfig agent;
        agent.name = "Agent";
        JZLogManager::instance()->addModule(LogModule_Agent, agent);
        if (!config.logFile.empty())
        {
            const string logDir = jzLogDirOf(config.logFile,
                                             JZPlatform::applicationDirPath() + "/data/logs");
            JZDir().mkpath(logDir);

            JZLogConfig lc;
            lc.shouldPrintTime = true;
            lc.logPath = logDir;
            lc.rotateDaily = config.logRotateDaily;
            JZLogManager::instance()->setConfig(lc);
            agent.type = JZLogModuleConfig::File;
            JZLogManager::instance()->setModuleConfig(LogModule_Agent, agent);
        }
    }

    // 本程序不连控制面: 即使配置里写了 server.host 也不启动 hub 连接
    JZAgentCli cli;
    if (!cli.init(config, err))
    {
        jzStdout("%s\n", err.c_str());
        return 2;
    }

    // MCP 要在首个任务之前发起(见 JZAgentCli::startMcp)
    cli.startMcp();

    LocalConsole console(&cli, config, optGoal, optVerify);
    return console.run(runPrompt, !oneShot);
}
