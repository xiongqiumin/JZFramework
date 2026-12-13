#include "DesktopCliWindow.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <sstream>

#include "CliThread.h"
#include "JZApplication.h"
#include "JZCliConfigIO.h"   // jzCliWriteDefaultConfig(默认配置真源)
#include "JZJson.h"
#include "JZLabel.h"
#include "JZLayout.h"
#include "JZLineEdit.h"
#include "JZLog.h"          // 日志观察者: JZLogEvent / addObserver
#include "JZPlatform.h"
#include "JZPushButton.h"
#include "JZTextEdit.h"
#include "JZTimer.h"

using namespace std;

// ===========================================================================
// 托盘
//   JZWidget 没有托盘组件(QSystemTrayIcon 等价物), 这里直接用 Shell_NotifyIcon:
//   · 回调消息发给主窗口 HWND, 由 nativeEvent() 接 —— 不再 SetWindowLongPtrW 子类化
//     窗口过程 (那会绕过框架自己的消息处理: 模态泵/尺寸约束/DPI/IME/关闭语义);
//   · 系统最小化(SC_MINIMIZE) 也在 nativeEvent() 里拦掉, 改成 hide (JZWidget 层收不到
//     WM_SIZE(SIZE_MINIMIZED) —— 后端明确忽略它, 所以只能从平台消息这一层拦)。
// ===========================================================================
static const UINT WM_JZ_TRAY = WM_APP + 101;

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
// 日志观察者
//   JZLogManager::log() 是把 JZLogEvent **postEvent** 给观察者的 —— 派发到观察者
//   **所在线程**。这个对象建在 UI 线程上, 所以"cli 线程打日志 -> 日志框"天然安全
//   (跨线程走框架队列, 不需要自己加锁)。
// ===========================================================================
class CliLogObserver : public JZObject
{
public:
    explicit CliLogObserver(std::function<void(const std::string &)> sink)
        : m_sink(std::move(sink))
    {
    }

    bool event(JZEvent *e) override
    {
        if (e->type() == JZEvent_log)
        {
            JZLogEvent *logEvent = static_cast<JZLogEvent *>(e);
            if (logEvent->log && m_sink)
                m_sink(logEvent->log->message);
        }
        return JZObject::event(e);
    }

private:
    std::function<void(const std::string &)> m_sink;
};

// ===========================================================================

DesktopCliWindow::DesktopCliWindow(JZWidget *parent)
    : JZWindow(parent)
{
    m_exeDir = JZPlatform::applicationDirPath();
    m_cfgPath = joinPath(m_exeDir, "config.json");
    setupUi();

    // 进程内的 cli(线程)。CliThread 构造时登记好 Agent 日志模块, 之后才能挂观察者。
    m_cli = new CliThread();
    m_logObserver = new CliLogObserver([this](const std::string &line) { log(line); });
    JZLogManager::instance()->addObserver(LogModule_General, m_logObserver);
    JZLogManager::instance()->addObserver(LogModule_Agent, m_logObserver);

    m_tick = new JZTimer(this);
    connect(&m_tick->sigTimeout, this, [this]() { refreshState(); });
    m_tick->start(1000);

    ensureConfig();
    reloadSettings();
    refreshState();
}

DesktopCliWindow::~DesktopCliWindow()
{
    // 先停 cli: 线程里持有 JZAgentCli, 它的定时器/网络连接都归那个线程,
    // 必须在自己析构前收干净(否则线程还在跑而我们已经在拆日志观察者/窗口)。
    if (m_cli)
    {
        m_cli->stop();
        delete m_cli;
        m_cli = nullptr;
    }

    if (m_logObserver)
    {
        JZLogManager *logs = JZLogManager::instance();
        logs->removeObserver(LogModule_General, m_logObserver);
        logs->removeObserver(LogModule_Agent, m_logObserver);
        delete m_logObserver;
        m_logObserver = nullptr;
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

    // 传输口令(server 的 hub.token)
    {
        JZWidget *row = new JZWidget(this);
        JZHBoxLayout *h = new JZHBoxLayout(0, 8);
        JZLabel *lab = new JZLabel("传输口令", row);
        lab->setFixedSize(kLabelW, kRowH);
        m_hubTokenEdit = new JZLineEdit(row);
        m_hubTokenEdit->setPassword(true);
        m_hubTokenEdit->setPlaceholderText("server config 的 hub.token(只加密通道, 不认身份)");
        h->addWidget(lab, 0);
        h->addWidget(m_hubTokenEdit, 1);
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

    // 默认配置的真源在 JZCliConfigIO(jzCliDefaultConfigText): 独立 exe 的 --init 与
    // 这里共用同一份文本, 所以不再需要 agent_cli.exe 在旁边。
    string error;
    if (!jzCliWriteDefaultConfig(m_cfgPath, error))
    {
        log("生成默认配置失败: " + error);
        return;
    }
    log("已生成默认配置: " + m_cfgPath);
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
    m_hubTokenEdit->setText(srv.get("hubToken", "").asString());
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
    const string hubToken = m_hubTokenEdit->text();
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
    srv["hubToken"] = hubToken;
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

// ==================== 进程内的 cli ====================

bool DesktopCliWindow::cliRunning()
{
    return m_cli && m_cli->isRunning();
}

void DesktopCliWindow::startCli()
{
    if (cliRunning())
    {
        log("agent_cli 已经在运行");
        return;
    }

    // 配置解析在 start() 里同步做, 所以"host 没填 / JSON 坏"这类问题这里就能报出来;
    // 初始化(JZAgentCli::init)在 cli 线程上做, 失败由 1s 轮询从 lastError() 捡回来。
    string error;
    if (!m_cli->start(m_cfgPath, error))
    {
        log("启动失败: " + error);
        return;
    }
    log("已启动 agent_cli (进程内线程), 连接中...");
    refreshState();
}

void DesktopCliWindow::stopCli()
{
    if (!cliRunning())
    {
        log("agent_cli 没在运行");
        return;
    }
    log("正在停止 agent_cli(等手上那轮事件处理完)...");
    m_cli->stop();
    log("已停止 agent_cli");
    refreshState();
}

void DesktopCliWindow::refreshState()
{
    const bool running = cliRunning();

    // 线程起来了但 init 失败(配置里有 server.host, 但模型/MCP 之类有问题):
    // 线程会直接返回, 这里把原因捞出来报一次。
    if (!running)
    {
        const string error = m_cli->lastError();
        if (!error.empty() && error != m_reportedError)
        {
            m_reportedError = error;
            log("agent_cli 启动失败: " + error);
        }
    }
    else
    {
        m_reportedError.clear();
    }

    m_statusLabel->setText(running
                               ? (m_cli->online() ? string("● 运行中 已连接 server")
                                                  : string("● 运行中 连接中..."))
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
    // 进程内: 退出前必须把手上的 cli 收干净(它在这个进程里跑, 不是 kill 一个子进程)
    if (m_cli && m_cli->isRunning())
        m_cli->stop();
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

bool DesktopCliWindow::nativeEvent(const char *eventType, void *message, intptr_t *result)
{
    // 这个壳只跑在 Windows 上, eventType 恒为 "windows_generic_MSG"; 其余交给基类。
    if (!message || !result || strcmp(eventType, "windows_generic_MSG") != 0)
        return JZWindow::nativeEvent(eventType, message, result);

    const MSG *msg = (const MSG *)message;

    // 托盘图标回调 (Shell_NotifyIcon 的 uCallbackMessage)
    if (msg->message == WM_JZ_TRAY)
    {
        if (msg->lParam == WM_LBUTTONUP || msg->lParam == WM_LBUTTONDBLCLK)
            showFromTray();
        else if (msg->lParam == WM_RBUTTONUP)
            showTrayMenu();
        *result = 0;
        return true;
    }

    // 系统最小化 -> 收进托盘(后端会忽略 SIZE_MINIMIZED, 只能在平台消息这层拦)
    if (msg->message == WM_SYSCOMMAND && (msg->wParam & 0xFFF0) == SC_MINIMIZE)
    {
        hideToTray();
        *result = 0;
        return true;
    }

    return JZWindow::nativeEvent(eventType, message, result);
}
