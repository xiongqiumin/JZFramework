#ifndef JZ_DESKTOP_CLI_THREAD_H_
#define JZ_DESKTOP_CLI_THREAD_H_

#include <atomic>
#include <string>

#include "JZAgentCliTask.h"   // JZCliConfig
#include "JZMutex.h"
#include "JZThread.h"

class JZAgentCli;

// ---------------------------------------------------------------------------
// CliThread —— 把 agent_cli 跑在**本进程的一个线程**里(不再 exec agent_cli.exe)
//
// 为什么在进程内:
//   进程外那份要自己看护子进程(父死子活的孤儿、跨进程收日志、杀进程=丢现场),
//   而 JZAgentCli 本身就是 JZObject + 事件循环, 直接跑在宿主进程里即可 ——
//   agent_cli_core 存在的意义就是这个(agent_cli_server 的 JZInprocCli 也这么用)。
//
// 为什么在线程而不是 UI 线程:
//   agent 任务长跑、还可能卡在某个工具里; 放 UI 线程上界面会跟着僵。放线程里之后
//   窗口/托盘照常响应, "停止"就是 quit() + wait()。
//
// 与 JZInprocCli 的区别(所以没有复用它):
//   · 它把 server.host/port 强行改成**本机** hub, 还去 server 注册表现取 token;
//     桌面壳连的是配置里那台远端服务器, token 也来自配置, 一个字都不能覆盖。
//   · 它没有"连接状态给界面看"的需求, 这里多一个 online() 采样。
//
// 线程模型(同 JZInprocCli): JZAgentCli 在 run() 里创建 / 在 run() 末尾析构, 于是它和
// 它内部的定时器、网络连接都归属这个线程; 界面侧只读线程安全的 online()/isRunning()。
// ---------------------------------------------------------------------------
class CliThread : public JZThread
{
public:
    CliThread();
    ~CliThread() override;

    // 解析配置(**在调用线程上做**, 出错同步返回)后起线程。
    // 配置里的 server.host 为空 = managed 模式不可用, 直接失败(独立 HTTP 入口已下线)。
    bool start(const std::string &configPath, std::string &error);
    // 退出事件循环并等线程结束(可重复调用)。会阻塞到手上那轮事件处理完 —— 也就是
    // 界面在"停止"上最多僵住一个事件处理周期(以前是 TerminateProcess + 等 5s)。
    void stop();

    // 控制面是否在线(最近一次采样; 线程没跑时恒为 false)
    bool online() const { return m_online.load(std::memory_order_relaxed); }

    // 线程内初始化失败的原因(空 = 没问题)
    std::string lastError();

protected:
    void run() override;

private:
    void setLastError(const std::string &error);

    std::string m_configPath;
    JZCliConfig m_config;          // start() 里解析好, run() 直接用(纯数据, 无 JZ 对象)
    std::atomic<bool> m_online{ false };

    JZAgentCli *m_cli = nullptr;   // 只在 cli 线程上创建 / 析构

    JZMutex m_errorMutex;
    std::string m_error;
};

#endif
