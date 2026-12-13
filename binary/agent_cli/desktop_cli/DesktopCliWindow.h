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

// ---------------------------------------------------------------------------
// agent_cli 的 Windows 桌面壳(托盘常驻)。
//
// 它**不**在本进程里跑 JZAgentCli: 启动 = 拉起同目录的 agent_cli.exe -c config.json
// (独立进程, UI 卡住/崩溃都不影响 agent 继续干活), 停止 = 结束那个进程。
//
// 职责只有三件:
//   · 编辑 exe 同目录 config.json 的 server.host/port/token/agentId;
//   · 启动 / 停止 agent_cli.exe, 状态栏显示 PID;
//   · 关窗或系统最小化 -> 收进托盘, 托盘菜单: 显示 / 启动 / 停止 / 退出。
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

    // 托盘/最小化拦截: SetWindowLongPtr 子类化主窗口(只有这一个桌面壳, 用文件级 static 保存旧过程)
    static LRESULT CALLBACK trayProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    JZLabel *m_statusLabel = nullptr;
    JZLineEdit *m_addrEdit = nullptr;
    JZLineEdit *m_agentEdit = nullptr;
    JZLineEdit *m_tokenEdit = nullptr;
    JZPushButton *m_startBtn = nullptr;
    JZPushButton *m_stopBtn = nullptr;
    JZPushButton *m_trayBtn = nullptr;
    JZTextEdit *m_logView = nullptr;
    JZTimer *m_tick = nullptr;

    std::string m_logText;
    std::string m_exeDir;
    std::string m_cfgPath;

    void *m_process = nullptr;      // HANDLE(PROCESS_INFORMATION.hProcess)
    unsigned long m_pid = 0;
    bool m_trayAdded = false;
    bool m_trayHinted = false;
    bool m_quitting = false;
};

#endif
