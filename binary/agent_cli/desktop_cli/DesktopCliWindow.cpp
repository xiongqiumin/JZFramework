#include "DesktopCliWindow.h"

#include <cstdio>
#include <fstream>
#include <sstream>

#include "JZApplication.h"
#include "JZJson.h"
#include "JZLabel.h"
#include "JZLayout.h"
#include "JZLineEdit.h"
#include "JZPlatform.h"
#include "JZPushButton.h"
#include "JZTextEdit.h"
#include "JZTimer.h"

using namespace std;

// ===========================================================================
// 托盘
//   JZWidget 没有托盘组件(QSystemTrayIcon 等价物), 这里直接用 Shell_NotifyIcon:
//   · 回调消息发给主窗口 HWND, 由子类化后的过程处理;
//   · 系统最小化(SC_MINIMIZE) 也在这个过程里拦掉, 改成 hide (JZWidget 层收不到
//     WM_SIZE(SIZE_MINIMIZED) —— 后端明确忽略它, 所以只能从平台消息这一层拦)。
// ===========================================================================
static const UINT WM_JZ_TRAY = WM_APP + 101;
static const LPCWSTR kTrayProp = L"JZDesktopCliWindow";
static WNDPROC g_oldWndProc = nullptr;   // 单实例: 桌面壳只会有一个窗口

static wstring utf8ToWide(const string &s)
{
    if (s.empty())
        return wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0)
        return wstring();
    wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

static string wideToUtf8(const wstring &w)
{
    if (w.empty())
        return string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return string();
    string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

static bool fileExists(const string &path)
{
    DWORD attr = GetFileAttributesW(utf8ToWide(path).c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

static string joinPath(const string &dir, const char *name)
{
    if (dir.empty())
        return string(name);
    char last = dir[dir.size() - 1];
    if (last == '\\' || last == '/')
        return dir + name;
    return dir + "\\" + name;
}

static bool readJsonFile(const string &path, Json::Value &out)
{
    ifstream ifs(path.c_str(), ios::binary);
    if (!ifs)
        return false;
    stringstream ss;
    ss << ifs.rdbuf();
    Json::Reader reader;
    return reader.parse(ss.str(), out) && out.isObject();
}

static bool writeJsonFile(const string &path, const Json::Value &v)
{
    Json::StreamWriterBuilder builder;
    builder["indentation"] = "    ";
    const string text = Json::writeString(builder, v);
    ofstream ofs(path.c_str(), ios::binary | ios::trunc);
    if (!ofs)
        return false;
    ofs << text;
    return true;
}

// "host:port" / "host" -> host + port(缺省 7777)
static bool splitAddress(const string &text, string &host, int &port, string &error)
{
    host.clear();
    port = 7777;
    string s = text;
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    if (s.empty())
    {
        error = "服务器地址不能为空";
        return false;
    }
    const size_t colon = s.rfind(':');
    if (colon != string::npos)
    {
        host = s.substr(0, colon);
        const string portText = s.substr(colon + 1);
        if (!portText.empty())
        {
            int p = atoi(portText.c_str());
            if (p <= 0 || p > 65535)
            {
                error = "端口必须是 1~65535: " + portText;
                return false;
            }
            port = p;
        }
    }
    else
    {
        host = s;
    }
    if (host.empty())
    {
        error = "服务器地址缺少主机名";
        return false;
    }
    return true;
}

// ===========================================================================

DesktopCliWindow::DesktopCliWindow(JZWidget *parent)
    : JZWindow(parent)
{
    m_exeDir = JZPlatform::applicationDirPath();
    m_cfgPath = joinPath(m_exeDir, "config.json");
    setupUi();

    m_tick = new JZTimer(this);
    connect(&m_tick->sigTimeout, this, [this]()
    {
        // 子进程自己退出(崩溃 / 用户在其他地方 kill)时状态要跟上
        const bool running = cliRunning();
        (void)running;
        refreshState();
    });
    m_tick->start(1000);

    ensureConfig();
    reloadSettings();
    refreshState();
}

DesktopCliWindow::~DesktopCliWindow()
{
    if (m_process)
    {
        TerminateProcess((HANDLE)m_process, 0);
        WaitForSingleObject((HANDLE)m_process, 3000);
        CloseHandle((HANDLE)m_process);
        m_process = nullptr;
    }
}

// ==================== UI ====================

void DesktopCliWindow::setupUi()
{
    setTitle("JZ Agent CLI");

    JZVBoxLayout *root = new JZVBoxLayout(0, 8);
    root->setContentsMargins(14, 14, 14, 14);

    const int kRowH = 28;
    const int kLabelW = 78;

    // 服务器地址
    {
        JZWidget *row = new JZWidget(this);
        JZHBoxLayout *h = new JZHBoxLayout(0, 8);
        JZLabel *lab = new JZLabel("服务器地址", row);
        lab->setFixedSize(kLabelW, kRowH);
        m_addrEdit = new JZLineEdit(row);
        m_addrEdit->setPlaceholderText("例如 120.77.183.99:7777");
        h->addWidget(lab, 0);
        h->addWidget(m_addrEdit, 1);
        row->setLayout(h);
        root->addWidget(row, 0);
    }

    // Agent ID
    {
        JZWidget *row = new JZWidget(this);
        JZHBoxLayout *h = new JZHBoxLayout(0, 8);
        JZLabel *lab = new JZLabel("Agent ID", row);
        lab->setFixedSize(kLabelW, kRowH);
        m_agentEdit = new JZLineEdit(row);
        m_agentEdit->setPlaceholderText("服务端「CLI」页注册的身份, 例如 tencent-1");
        h->addWidget(lab, 0);
        h->addWidget(m_agentEdit, 1);
        row->setLayout(h);
        root->addWidget(row, 0);
    }

    // 接入 Token
    {
        JZWidget *row = new JZWidget(this);
        JZHBoxLayout *h = new JZHBoxLayout(0, 8);
        JZLabel *lab = new JZLabel("接入 Token", row);
        lab->setFixedSize(kLabelW, kRowH);
        m_tokenEdit = new JZLineEdit(row);
        m_tokenEdit->setPassword(true);
        m_tokenEdit->setPlaceholderText("管理台「CLI」页注册这台机器时发的一次性 token");
        h->addWidget(lab, 0);
        h->addWidget(m_tokenEdit, 1);
        row->setLayout(h);
        root->addWidget(row, 0);
    }

    // 状态 + 按钮
    {
        JZWidget *row = new JZWidget(this);
        JZHBoxLayout *h = new JZHBoxLayout(0, 8);
        m_statusLabel = new JZLabel("● 已停止", row);
        m_statusLabel->setFixedSize(190, kRowH);

        m_startBtn = new JZPushButton("保存并启动", row);
        m_startBtn->setFixedSize(104, kRowH);
        connect(&m_startBtn->sigClicked, this, [this]()
        {
            string error;
            if (!applySettings(error))
            {
                log("配置保存失败: " + error);
                return;
            }
            startCli();
        });

        m_stopBtn = new JZPushButton("停止", row);
        m_stopBtn->setFixedSize(72, kRowH);
        connect(&m_stopBtn->sigClicked, this, [this]() { stopCli(); });

        m_trayBtn = new JZPushButton("收进托盘", row);
        m_trayBtn->setFixedSize(92, kRowH);
        connect(&m_trayBtn->sigClicked, this, [this]() { hideToTray(); });

        h->addWidget(m_statusLabel, 0);
        h->addStretch(1);
        h->addWidget(m_startBtn, 0);
        h->addWidget(m_stopBtn, 0);
        h->addWidget(m_trayBtn, 0);
        row->setLayout(h);
        root->addWidget(row, 0);
    }

    // 日志
    m_logView = new JZTextEdit(this);
    m_logView->setReadOnly(true);
    root->addWidget(m_logView, 1);

    setLayout(root);
}

void DesktopCliWindow::log(const string &line)
{
    m_logText += line + "\n";
    // 只留最近 200 行, 免得越跑越长
    int lines = 0;
    for (size_t i = m_logText.size(); i > 0; --i)
    {
        if (m_logText[i - 1] == '\n' && ++lines > 200)
        {
            m_logText.erase(0, i);
            break;
        }
    }
    if (m_logView)
        m_logView->setText(m_logText);
}

// ==================== 配置 ====================

void DesktopCliWindow::ensureConfig()
{
    if (fileExists(m_cfgPath))
        return;

    const string cliExe = joinPath(m_exeDir, "agent_cli.exe");
    if (!fileExists(cliExe))
    {
        log("找不到 agent_cli.exe: " + cliExe);
        log("桌面版必须和 agent_cli.exe 放在同一目录。");
        return;
    }

    // 默认配置的真源在 agent_cli.exe --init, 这里不重复维护一份模板
    wstring cmd = L"\"" + utf8ToWide(cliExe) + L"\" --init";
    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, utf8ToWide(m_exeDir).c_str(), &si, &pi))
    {
        log("生成默认配置失败: " + to_string((long long)GetLastError()));
        return;
    }
    WaitForSingleObject(pi.hProcess, 10000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    log(fileExists(m_cfgPath) ? "已生成默认配置: " + m_cfgPath : "默认配置没生成出来");
}

void DesktopCliWindow::reloadSettings()
{
    Json::Value root;
    if (!readJsonFile(m_cfgPath, root))
        return;

    const Json::Value &srv = root["server"];
    const string host = srv.get("host", "").asString();
    const int port = srv.get("port", 7777).asInt();
    m_addrEdit->setText(host.empty() ? string() : (host + ":" + to_string(port)));
    m_agentEdit->setText(srv.get("agentId", "").asString());
    m_tokenEdit->setText(srv.get("token", "").asString());
}

bool DesktopCliWindow::applySettings(string &error)
{
    error.clear();
    string host;
    int port = 7777;
    if (!splitAddress(m_addrEdit->text(), host, port, error))
        return false;

    const string agentId = m_agentEdit->text();
    const string token = m_tokenEdit->text();
    if (agentId.empty())
    {
        error = "Agent ID 不能为空(要和 server 注册表里的 id 一致)";
        return false;
    }
    if (token.empty())
    {
        error = "接入 Token 不能为空(在管理台「CLI」页注册后拿)";
        return false;
    }

    Json::Value root;
    if (!readJsonFile(m_cfgPath, root))
    {
        error = "读不到配置: " + m_cfgPath;
        return false;
    }

    Json::Value &srv = root["server"];
    srv["host"] = host;
    srv["port"] = port;
    srv["token"] = token;
    srv["agentId"] = agentId;

    if (!writeJsonFile(m_cfgPath, root))
    {
        error = "写不进配置: " + m_cfgPath;
        return false;
    }
    log("已保存配置: " + host + ":" + to_string(port) + "  agentId=" + agentId);
    return true;
}

// ==================== 进程 ====================

bool DesktopCliWindow::cliRunning()
{
    if (!m_process)
        return false;
    DWORD code = 0;
    if (!GetExitCodeProcess((HANDLE)m_process, &code))
    {
        CloseHandle((HANDLE)m_process);
        m_process = nullptr;
        m_pid = 0;
        return false;
    }
    if (code != STILL_ACTIVE)
    {
        // 自己退出了(崩溃/被外部结束): 收掉句柄, 状态由 refreshState 更新
        CloseHandle((HANDLE)m_process);
        m_process = nullptr;
        m_pid = 0;
        return false;
    }
    return true;
}

void DesktopCliWindow::startCli()
{
    if (cliRunning())
    {
        log("agent_cli 已经在运行 (PID " + to_string((long long)m_pid) + ")");
        return;
    }

    const string cliExe = joinPath(m_exeDir, "agent_cli.exe");
    if (!fileExists(cliExe))
    {
        log("找不到 agent_cli.exe: " + cliExe);
        return;
    }

    wstring cmd = L"\"" + utf8ToWide(cliExe) + L"\" -c \"" + utf8ToWide(m_cfgPath) + L"\"";

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;          // agent_cli 是控制台程序: 不起黑框

    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, utf8ToWide(m_exeDir).c_str(), &si, &pi))
    {
        log("启动失败: CreateProcess 错误 " + to_string((long long)GetLastError()));
        return;
    }
    CloseHandle(pi.hThread);
    m_process = pi.hProcess;
    m_pid = pi.dwProcessId;

    log("已启动 agent_cli (PID " + to_string((long long)m_pid) + ")");
    refreshState();
}

void DesktopCliWindow::stopCli()
{
    if (!m_process)
    {
        log("agent_cli 没在运行");
        return;
    }
    const unsigned long pid = m_pid;
    TerminateProcess((HANDLE)m_process, 0);
    WaitForSingleObject((HANDLE)m_process, 5000);
    CloseHandle((HANDLE)m_process);
    m_process = nullptr;
    m_pid = 0;
    log("已停止 agent_cli (PID " + to_string((long long)pid) + ")");
    refreshState();
}

void DesktopCliWindow::refreshState()
{
    const bool running = cliRunning();
    m_statusLabel->setText(running
                               ? ("● 运行中  PID " + to_string((long long)m_pid))
                               : string("● 已停止"));
    m_startBtn->setEnabled(!running);
    m_stopBtn->setEnabled(running);
    updateTrayTip();
}

void DesktopCliWindow::autoStartIfConfigured()
{
    Json::Value root;
    if (!readJsonFile(m_cfgPath, root))
        return;
    const Json::Value &srv = root["server"];
    if (srv.get("host", "").asString().empty() || srv.get("token", "").asString().empty())
    {
        log("配置里还没有服务器地址/token: 填好后点「保存并启动」");
        return;
    }
    if (!cliRunning())
        startCli();
}

// ==================== 托盘 ====================

NOTIFYICONDATAW DesktopCliWindow::trayData() const
{
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = (HWND)nativeHandle();
    nid.uID = 1;
    return nid;
}

void DesktopCliWindow::installTray()
{
    HWND hwnd = (HWND)nativeHandle();
    if (!hwnd)
        return;

    SetPropW(hwnd, kTrayProp, this);
    g_oldWndProc = (WNDPROC)SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                                              (LONG_PTR)&DesktopCliWindow::trayProc);

    NOTIFYICONDATAW nid = trayData();
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_JZ_TRAY;
    // 工程没开 UNICODE 宏, IDI_APPLICATION 是 LPSTR: 显式转成宽字符串资源 id
    nid.hIcon = LoadIconW(nullptr, (LPCWSTR)IDI_APPLICATION);
    const wstring tip = L"JZ Agent CLI";
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    m_trayAdded = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    if (m_trayAdded)
        log("托盘已就绪: 双击图标恢复窗口, 右键有菜单");
}

void DesktopCliWindow::updateTrayTip()
{
    if (!m_trayAdded)
        return;
    NOTIFYICONDATAW nid = trayData();
    nid.uFlags = NIF_TIP;
    const bool running = cliRunning();
    wstring tip = L"JZ Agent CLI - ";
    tip += running ? L"运行中" : L"已停止";
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void DesktopCliWindow::hideToTray()
{
    hide();
    // 平台侧兜底: 托盘常驻程序的可见性只认窗口本身, 别和框架的 m_visible 状态机赌
    if (HWND hwnd = (HWND)nativeHandle())
        ShowWindow(hwnd, SW_HIDE);
    if (m_trayAdded && !m_trayHinted)
    {
        m_trayHinted = true;
        NOTIFYICONDATAW nid = trayData();
        nid.uFlags = NIF_INFO;
        nid.dwInfoFlags = NIIF_INFO;
        wcsncpy_s(nid.szInfoTitle, L"JZ Agent CLI", _TRUNCATE);
        wcsncpy_s(nid.szInfo, L"程序已收进托盘, 双击图标可恢复", _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
}

void DesktopCliWindow::showFromTray()
{
    show();
    showNormal();
    HWND hwnd = (HWND)nativeHandle();
    if (!hwnd)
        return;
    // 同上, 兜一手平台侧显示: 只靠框架的 show() 在某些状态组合下没落地(实测)
    ShowWindow(hwnd, SW_SHOW);
    ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
}

void DesktopCliWindow::showTrayMenu()
{
    HWND hwnd = (HWND)nativeHandle();
    if (!hwnd)
        return;

    const bool running = cliRunning();
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, L"显示主界面");
    AppendMenuW(menu, MF_STRING, 2, running ? L"停止 agent_cli" : L"启动 agent_cli");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 3, L"退出");

    POINT pt;
    GetCursorPos(&pt);
    // 不 SetForegroundWindow 的话菜单在别处点击不会消失(Shell 通知图标的老规矩)
    SetForegroundWindow(hwnd);
    const int cmd = (int)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY,
                                        pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);

    if (cmd == 1)
        showFromTray();
    else if (cmd == 2)
    {
        if (cliRunning())
            stopCli();
        else
        {
            string error;
            if (applySettings(error))
                startCli();
            else
                log("配置保存失败: " + error);
        }
    }
    else if (cmd == 3)
        quitApp();
}

void DesktopCliWindow::quitApp()
{
    m_quitting = true;
    if (m_process)
    {
        TerminateProcess((HANDLE)m_process, 0);
        WaitForSingleObject((HANDLE)m_process, 3000);
        CloseHandle((HANDLE)m_process);
        m_process = nullptr;
    }
    if (m_trayAdded)
    {
        NOTIFYICONDATAW nid = trayData();
        Shell_NotifyIconW(NIM_DELETE, &nid);
        m_trayAdded = false;
    }
    if (JZApplication *app = JZApplication::instance())
        app->quit();
}

void DesktopCliWindow::closeEvent(JZCloseEvent *event)
{
    // 点 X 不退出: 收进托盘, 退出走托盘菜单(agent_cli 还在跑, 不能顺手把窗口销毁掉)
    if (!m_quitting)
    {
        event->ignore();
        hideToTray();
        return;
    }
    JZWindow::closeEvent(event);
}

LRESULT CALLBACK DesktopCliWindow::trayProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    DesktopCliWindow *self = (DesktopCliWindow *)GetPropW(hwnd, kTrayProp);

    if (self && msg == WM_JZ_TRAY)
    {
        if (lparam == WM_LBUTTONUP || lparam == WM_LBUTTONDBLCLK)
            self->showFromTray();
        else if (lparam == WM_RBUTTONUP)
            self->showTrayMenu();
        return 0;
    }
    // 系统最小化 -> 收进托盘(后端会忽略 SIZE_MINIMIZED, 只能在平台消息这层拦)
    if (self && msg == WM_SYSCOMMAND && (wparam & 0xFFF0) == SC_MINIMIZE)
    {
        self->hideToTray();
        return 0;
    }

    if (g_oldWndProc)
        return CallWindowProcW(g_oldWndProc, hwnd, msg, wparam, lparam);
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}
