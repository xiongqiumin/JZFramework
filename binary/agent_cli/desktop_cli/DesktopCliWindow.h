#ifndef JZ_DESKTOP_CLI_WINDOW_H_
#define JZ_DESKTOP_CLI_WINDOW_H_

#include <string>

#include "JZWindow.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

class JZLabel;
class JZLineEdit;
class JZPushButton;
class JZTextEdit;
class JZTimer;
class CliThread;
class CliLogObserver;

// ---------------------------------------------------------------------------
// agent_cli 的 Windows 桌面壳(托盘常驻)。
//
// JZAgentCli **跑在本进程的另一个线程里**(见 CliThread): 不再 exec agent_cli.exe ——
// 那个子进程方案要自己看护孤儿、跨进程收日志, 杀掉还等于丢现场。
//
// 职责只有三件:
//   · 编辑 exe 同目录 config.json 的 server.host/port/hubToken/token/agentId;
//   · 启动 / 停止那个 cli 线程, 状态栏显示"运行中(在线/未连接)";
//   · 关窗或系统最小化 -> 收进托盘, 托盘菜单: 显示 / 启动 / 停止 / 退出。
//
// 日志: 框架的 JZLog 会 postEvent 到观察者所在线程, 所以这里挂一个观察者把
// General / Agent 两个模块的日志搬进窗口里的日志框(见 .cpp 的 CliLogObserver)。
// ---------------------------------------------------------------------------
class DesktopCliWindow : public JZWindow
{
public:
    explicit DesktopCliWindow(JZWidget *parent = nullptr);
    ~DesktopCliWindow() override;

    // 必须在 show() 之后调: 托盘要用原生窗口句柄。
    void installTray();
    // 配置里 host 与 token 都齐了就直接启动(双击即工作)。
    void autoStartIfConfigured();

protected:
    void closeEvent(JZCloseEvent *event) override;

    // 本地(平台)消息: 托盘图标回调 + 系统最小化拦截。走框架的 JZWidget::nativeEvent,
    // 不再 SetWindowLongPtrW(GWLP_WNDPROC) 子类化窗口过程 (那会绕过框架自己的消息处理,
    // 且 GWLP_WNDPROC 是进程级单点)。见 JZWidget.h 的接口说明。
    bool nativeEvent(const char *eventType, void *message, intptr_t *result) override;

private:
    void setupUi();
    void ensureConfig();
    void reloadSettings();
    bool applySettings(std::string &error);
    void startCli();
    void stopCli();
    bool cliRunning();
    void refreshState();
    void log(const std::string &line);

    void hideToTray();
    void showFromTray();
    void showTrayMenu();
    void quitApp();
    void updateTrayTip();
    NOTIFYICONDATAW trayData() const;

    JZLabel *m_statusLabel = nullptr;
    JZLineEdit *m_addrEdit = nullptr;
    JZLineEdit *m_agentEdit = nullptr;
    JZLineEdit *m_hubTokenEdit = nullptr;   // 传输口令(server 的 hub.token)
    JZLineEdit *m_tokenEdit = nullptr;      // 这台 cli 自己的接入 token
    JZPushButton *m_startBtn = nullptr;
    JZPushButton *m_stopBtn = nullptr;
    JZPushButton *m_trayBtn = nullptr;
    JZTextEdit *m_logView = nullptr;
    JZTimer *m_tick = nullptr;

    std::string m_logText;
    std::string m_exeDir;
    std::string m_cfgPath;

    CliThread *m_cli = nullptr;            // 进程内的 cli(线程); 本对象所有
    CliLogObserver *m_logObserver = nullptr;   // JZLog -> 日志框(UI 线程上的观察者)
    std::string m_reportedError;           // 已报过的启动失败原因(1s 轮询里避免刷屏)

    bool m_trayAdded = false;
    bool m_trayHinted = false;
    bool m_quitting = false;
};

#endif
