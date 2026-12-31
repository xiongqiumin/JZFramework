#include "CliThread.h"

#include "JZAgentCli.h"
#include "JZCliConfigIO.h"
#include "JZDebug.h"
#include "JZDir.h"
#include "JZLog.h"
#include "JZPlatform.h"
#include "JZTimer.h"

// 按配置打开日志落盘(与 agent_cli 的 main.cpp 同一套口径):
//   logFile 非空 -> Agent 模块写文件(目录口径见 jzLogDirOf, 文件名固定 Agent.log)
//   logFile 为空 -> 不落盘; 桌面壳的日志一律进窗口里的日志框(见 DesktopCliWindow 的观察者)
// ⚠ 模块必须先 addModule —— setModuleConfig 对不存在的模块是 assert。
static void applyLogConfig(const JZCliTaskConfig &config)
{
    JZLogManager *logs = JZLogManager::instance();

    JZLogModuleConfig agent;
    agent.name = "Agent";            // 每轮 LLM 回合诊断
    agent.type = JZLogModuleConfig::None;

    if (!config.logFile.empty())
    {
        const std::string logDir = jzLogDirOf(config.logFile,
                                              JZPlatform::applicationDirPath() + "/data/logs");
        JZDir().mkpath(logDir);

        JZLogConfig lc;
        lc.shouldPrintTime = true;
        lc.logPath = logDir;
        lc.rotateDaily = config.logRotateDaily;
        logs->setConfig(lc);
        agent.type = JZLogModuleConfig::File;
    }
    logs->setModuleConfig(LogModule_Agent, agent);
}

CliThread::CliThread()
{
    // Agent 模块只在构造时登记一次(addModule 是"新建"语义, 重复调会漏掉旧模块)
    JZLogModuleConfig agent;
    agent.name = "Agent";
    agent.type = JZLogModuleConfig::None;
    JZLogManager::instance()->addModule(LogModule_Agent, agent);
}

CliThread::~CliThread()
{
    // 析构时还活着就先停下来: 线程里持有 JZAgentCli, 不能让它继续跑
    stop();
}

bool CliThread::start(const std::string &configPath, std::string &error)
{
    if (isRunning())
    {
        error = "agent_cli 已经在运行";
        return false;
    }

    // 配置解析放在调用线程: 只是读文件 + 填结构体, 不碰 JZ 对象, 出错能同步报出来
    JZCliConfig fileConfig;
    if (!JZCliConfig::load(configPath, fileConfig, error))
        return false;
    JZCliTaskConfig config = fileConfig.taskConfig;
    if (config.server.host.empty())
    {
        // 没有 server.host 就没有任务来源, 起来也是空转
        error = "配置里没有 server.host: 现在只支持连接 server 接收任务, "
                "去管理台「CLI」页注册这台机器再填 host/token";
        return false;
    }

    m_configPath = configPath;
    m_config = config;
    applyLogConfig(m_config);

    setLastError(std::string());
    m_online.store(false, std::memory_order_relaxed);
    JZThread::start();
    return true;
}

void CliThread::stop()
{
    if (!isRunning())
        return;
    quit();       // m_running = false + 唤醒事件循环
    wait();       // 线程函数返回后才算收干净(JZAgentCli 已在 run() 末尾析构)
}

std::string CliThread::lastError()
{
    JZMutexLocker lock(&m_errorMutex);
    return m_error;
}

void CliThread::setLastError(const std::string &error)
{
    JZMutexLocker lock(&m_errorMutex);
    m_error = error;
}

void CliThread::run()
{
    // ===== 已经在本线程上: 从这里开始建的 JZ 对象都归属这个线程 =====
    JZAgentCli *cli = new JZAgentCli();
    std::string error;
    if (!cli->init(m_config, error))
    {
        setLastError("初始化失败: " + error);
        jzError("agent_cli 初始化失败: %s", error.c_str());
        delete cli;
        return;   // 直接返回: 事件循环根本没起来, 界面侧会看到"没在运行 + lastError"
    }
    m_cli = cli;

    // 与独立 exe 的启动顺序保持一致: MCP 尽早发起(远端工具只能在首个任务之前挂进 agent),
    // 远端节点由控制面下发, 最后才是控制面连接。
    cli->startMcp();
    cli->startServerLink();

    // 连接状态采样: hubOnline() 只能在 cli 线程上问, 采样进原子量给界面看。
    // 接收者给 probe 自己 —— 它在**本线程**上, 槽函数才会在本线程执行(给界面对象
    // 就会排回 UI 线程, 那是在 UI 线程上碰 cli 的对象)。
    JZTimer *probe = new JZTimer();
    connect(&probe->sigTimeout, probe, [this, cli]()
    {
        m_online.store(cli->hubOnline(), std::memory_order_relaxed);
    });
    probe->start(1000);

    JZThread::run();   // 进本线程的事件循环, 直到 stop() -> quit()

    // 事件循环已退出: 在本线程析构(定时器 / 网络连接 / agent 都在这个线程上)
    m_online.store(false, std::memory_order_relaxed);
    probe->stop();
    delete probe;
    m_cli = nullptr;
    delete cli;
}
