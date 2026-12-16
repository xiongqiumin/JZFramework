#include "JZUiMcpTools.h"
#include "JZMcpCore.h"
#include "JZWindow.h"
#include "JZAiDriver.h"
#include "JZPushButton.h"
#include "JZSlider.h"
#include "JZSwitch.h"
#include "JZCheckbox.h"
#include "JZRadioButton.h"
#include "JZComboBox.h"
#include "JZListWidget.h"
#include "JZLineEdit.h"
#include "JZTextEdit.h"
#include "JZScrollBar.h"
#include "JZSpinBox.h"
#include "JZTabWidget.h"
#include "JZMouseEvent.h"
#include "JZApplication.h"
#include "JZThread.h"
#include "JZImage.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>
#include "json/json.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>

JZ_OBJECT_IMPL(JZUiGetStateTool, JZMcpTool)
JZ_OBJECT_IMPL(JZUiScreenshotTool, JZMcpTool)
JZ_OBJECT_IMPL(JZUiWindowsTool, JZMcpTool)
JZ_OBJECT_IMPL(JZUiActivateWindowTool, JZMcpTool)
JZ_OBJECT_IMPL(JZUiInvokeTool, JZMcpTool)
JZ_OBJECT_IMPL(JZUiMcpBridge, JZMcpServer)

// ==================== 公共小工具 ====================

static Json::Value makeTextResult(const std::string& text, bool isError = false)
{
    Json::Value content(Json::arrayValue);
    Json::Value item(Json::objectValue);
    item["type"] = "text";
    item["text"] = text;
    content.append(item);
    Json::Value result(Json::objectValue);
    result["content"] = content;
    result["isError"] = isError;
    return result;
}

static Json::Value makeSchema(
    std::initializer_list<std::pair<const char*, const char*>> props,
    std::initializer_list<const char*> required)
{
    Json::Value schema(Json::objectValue);
    schema["type"] = "object";
    Json::Value p(Json::objectValue);
    for (const auto& kv : props) {
        Json::Value t(Json::objectValue);
        t["type"] = kv.second;
        p[kv.first] = t;
    }
    schema["properties"] = p;
    Json::Value req(Json::arrayValue);
    for (const char* r : required)
        req.append(r);
    schema["required"] = req;
    return schema;
}

static std::string lower(std::string s)
{
    for (auto& c : s)
        c = (char)tolower((unsigned char)c);
    return s;
}

static std::string wideToUtf8(const std::wstring& ws)
{
    if (ws.empty())
        return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(),
                                nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(),
                        &out[0], n, nullptr, nullptr);
    return out;
}

// 窗口位置尺寸: 屏幕逻辑坐标 [x, y, w, h]
static Json::Value windowBounds(JZWindow* w)
{
    JZPoint sp = w->mapToGlobal(JZPoint(0, 0));
    Json::Value b(Json::arrayValue);
    b.append(sp.x());
    b.append(sp.y());
    b.append(w->width());
    b.append(w->height());
    return b;
}

// 顶层窗口清单的简短文本 (错误提示用: 让 AI 能自己修正 target)
static std::string windowListText()
{
    std::string out;
    int i = 0;
    for (JZWindow* w : jzApp->topLevelWindows())
    {
        if (!w)
            continue;
        if (!out.empty())
            out += "; ";
        out += "#" + std::to_string(i) + " viewId=\"" + w->objectName() + "\""
             + " title=\"" + w->title() + "\""
             + (w->isVisible() ? " visible" : " hidden");
        ++i;
    }
    if (out.empty())
        out = "(当前没有顶层窗口)";
    return out;
}

// ==================== get_ui_state ====================

JZUiGetStateTool::JZUiGetStateTool(JZObject* parent)
    : JZMcpTool(parent)
{
    setName("get_ui_state");
    setDescription("导出**当前目标窗口**的无障碍语义树 (AccessibilityNodeInfo 风格 JSON: "
                   "className/viewId/text/contentDesc/boundsInScreen/能力位/children)。"
                   "目标窗口用 ui_windows 查看、ui_activate_window 切换。可选 maxDepth 限制深度。");
    setInputSchema(makeSchema({{"maxDepth", "number"}}, {}));
}

void JZUiGetStateTool::run(const Json::Value& id, const Json::Value& args)
{
    // MCP 请求来自 HTTP/WS 线程: 控件树操作必须投递到 UI 线程执行
    int maxDepth = args.get("maxDepth", -1).asInt();
    runOnThread(jzApp->mainThread(), [this, id, maxDepth]() {
        // 目标窗口每次现取: 期间可能被 ui_activate_window 换掉 / 被 JS 关掉
        JZUiMcpBridge* bridge = JZUiMcpBridge::instance();
        JZWindow* root = bridge ? bridge->currentWindow() : nullptr;
        if (!root) {
            sigFinished.emit(id, makeTextResult("没有可用的目标窗口 (尚未创建或已关闭): "
                                                "先 ui_windows 查看, 再 ui_activate_window 切换", true));
            return;
        }
        Json::Value tree = root->aiDriver()->semanticTree(maxDepth);
        sigFinished.emit(id, makeTextResult(tree.toStyledString()));
    });
}

// ==================== ui_screenshot ====================

JZUiScreenshotTool::JZUiScreenshotTool(JZObject* parent)
    : JZMcpTool(parent)
{
    setName("ui_screenshot");
    setDescription("抓取**当前目标窗口**当前帧保存为 PNG, 返回文件路径 (exe 目录下)。"
                   "目标窗口用 ui_windows 查看、ui_activate_window 切换。");
    setInputSchema(makeSchema({}, {}));
}

void JZUiScreenshotTool::run(const Json::Value& id, const Json::Value& args)
{
    (void)args;
    // GDI+/窗口操作线程亲和: 投递到 UI 线程执行
    runOnThread(jzApp->mainThread(), [this, id]() {
        JZUiMcpBridge* bridge = JZUiMcpBridge::instance();
        JZWindow* root = bridge ? bridge->currentWindow() : nullptr;
        if (!root) {
            sigFinished.emit(id, makeTextResult("没有可用的目标窗口 (尚未创建或已关闭)", true));
            return;
        }
        screenshot(id, root);
    });
}

void JZUiScreenshotTool::screenshot(const Json::Value& id, JZWindow* root)
{
    // 抓图统一走窗口的 JZAiDriver::grab (JZWidget::grab + DPI 缩放 -> RGBA),
    // 编码保存交给 JZImage
    JZImage img = root->aiDriver()->grab();
    if (img.isNull()) {
        sigFinished.emit(id, makeTextResult("截屏失败 (窗口未创建或客户区为空)", true));
        return;
    }

    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe);
    dir = dir.substr(0, dir.find_last_of(L'\\') + 1);

    static int seq = 0;
    wchar_t name[64];
    swprintf(name, 64, L"ui_shot_%03d.png", ++seq);
    std::wstring full = dir + name;

    if (!img.save(wideToUtf8(full))) {
        sigFinished.emit(id, makeTextResult("PNG 保存失败", true));
        return;
    }
    sigFinished.emit(id, makeTextResult("screenshot saved: " + wideToUtf8(full) +
                                        " (" + std::to_string(img.width()) + "x" +
                                        std::to_string(img.height()) + " px)"));
}

// ==================== ui_windows / ui_activate_window ====================

JZUiWindowsTool::JZUiWindowsTool(JZObject* parent)
    : JZMcpTool(parent)
{
    setName("ui_windows");
    setDescription("列出所有顶层窗口: index / viewId(objectName) / title / className / visible / "
                   "native(原生窗口是否已创建) / active(系统当前活跃窗口) / current(本服务当前目标窗口) / "
                   "bounds[x,y,w,h](屏幕逻辑坐标)。配合 ui_activate_window 切换目标窗口。");
    setInputSchema(makeSchema({}, {}));
}

void JZUiWindowsTool::run(const Json::Value& id, const Json::Value& args)
{
    (void)args;
    runOnThread(jzApp->mainThread(), [this, id]() {
        JZWindow* active = jzApp->activeWindow();                   // 系统活跃窗口(可能为空)
        JZUiMcpBridge* bridge = JZUiMcpBridge::instance();
        JZWindow* cur = bridge ? bridge->currentWindow() : nullptr; // 本服务当前目标窗口

        std::vector<JZWindow*> list = jzApp->topLevelWindows();      // 拷贝: 遍历期间窗口表可能变
        Json::Value arr(Json::arrayValue);
        for (int i = 0; i < (int)list.size(); i++)
        {
            JZWindow* w = list[i];
            if (!w)
                continue;
            Json::Value e(Json::objectValue);
            e["index"] = i;
            if (!w->objectName().empty())
                e["viewId"] = w->objectName();
            e["title"] = w->title();
            e["className"] = w->aiRole();
            e["visible"] = w->isVisible();
            e["native"] = (w->nativeHandle() != nullptr);
            e["active"] = (w == active);
            e["current"] = (w == cur);
            e["bounds"] = windowBounds(w);
            arr.append(e);
        }

        Json::Value out(Json::objectValue);
        out["count"] = (int)arr.size();
        out["windows"] = arr;
        // 顶层字段直接给"活跃/当前"的名字, 少解析一层 (无名则用标题)
        out["active"] = active ? (active->objectName().empty() ? active->title() : active->objectName())
                               : std::string();
        out["current"] = cur ? (cur->objectName().empty() ? cur->title() : cur->objectName())
                             : std::string();
        sigFinished.emit(id, makeTextResult(Json::writeString(Json::StreamWriterBuilder(), out)));
    });
}

JZUiActivateWindowTool::JZUiActivateWindowTool(JZObject* parent)
    : JZMcpTool(parent)
{
    setName("ui_activate_window");
    setDescription("切换本服务的**当前目标窗口**并激活它(前置 + 焦点): 之后 get_ui_state / ui_screenshot / "
                   "ui_invoke 都作用于该窗口。target: '#viewId'(对象名) / 数字(ui_windows 里的 index, 0 基) / "
                   "标题子串(不区分大小写)。返回里 active 表示这次是否真的抢到前台 —— "
                   "Win32 前台锁定可能拒绝切换(目标窗口已切成功, 只是没抢到焦点), 这种情况再调一次即可。");
    setInputSchema(makeSchema({{"target", "string"}}, {"target"}));
}

void JZUiActivateWindowTool::run(const Json::Value& id, const Json::Value& args)
{
    std::string target = args.get("target", "").asString();
    runOnThread(jzApp->mainThread(), [this, id, target]() {
        JZUiMcpBridge* bridge = JZUiMcpBridge::instance();
        if (!bridge) {
            sigFinished.emit(id, makeTextResult("UI MCP bridge 尚未初始化", true));
            return;
        }

        JZWindow* w = bridge->findWindow(target);
        if (!w) {
            sigFinished.emit(id, makeTextResult("未找到顶层窗口: \"" + target +
                                                "\"; 可选: " + windowListText(), true));
            return;
        }

        w->activateWindow();    // 系统前台锁定可能拒绝, 但目标已固定
        bridge->setTarget(w);

        Json::Value out(Json::objectValue);
        out["ok"] = true;
        out["index"] = -1;
        std::vector<JZWindow*> list = jzApp->topLevelWindows();
        for (int i = 0; i < (int)list.size(); i++)
        {
            if (list[i] == w) {
                out["index"] = i;
                break;
            }
        }
        if (!w->objectName().empty())
            out["viewId"] = w->objectName();
        out["title"] = w->title();
        out["visible"] = w->isVisible();
        // active=false 说明系统前台锁定拒绝了这次切换 (Win32 规则), 目标窗口仍是本服务的 current
        out["active"] = w->isActiveWindow();
        out["bounds"] = windowBounds(w);
        sigFinished.emit(id, makeTextResult(Json::writeString(Json::StreamWriterBuilder(), out)));
    });
}

// ==================== ui_invoke ====================

JZUiInvokeTool::JZUiInvokeTool(JZObject* parent)
    : JZMcpTool(parent)
{
    setName("ui_invoke");
    setDescription("驱动**当前目标窗口**里的控件交互。target: '#viewId' 按对象名, "
                   "或 className(role) 如 'button'/'slider'; "
                   "action: click|toggle|setValue|setText|select; value: setValue/setText/select 的参数。"
                   "目标与动作清单都取自窗口的 JZAiDriver; 无动画/蒙版。"
                   "目标窗口用 ui_windows 查看、ui_activate_window 切换。");
    setInputSchema(makeSchema({{"target", "string"}, {"action", "string"},
                               {"value", "string"}},
                              {"target", "action"}));
}

void JZUiInvokeTool::run(const Json::Value& id, const Json::Value& args)
{
    // 解析/驱动全部在 UI 线程执行; 序列完成/取消后经 onAiDone 回送
    Json::Value capturedArgs = args;
    runOnThread(jzApp->mainThread(), [this, id, capturedArgs]() {
        invokeOnUi(id, capturedArgs);
    });
}

void JZUiInvokeTool::invokeOnUi(const Json::Value& id, const Json::Value& args)
{
    std::string target = args.get("target", "").asString();
    std::string action = args.get("action", "").asString();
    const Json::Value& value = args.get("value", Json::Value());

    if (target.empty() || action.empty()) {
        sigFinished.emit(id, makeTextResult("target 与 action 必填", true));
        return;
    }
    // 目标窗口每次现取: 期间可能被 ui_activate_window 换掉 / 被 JS 关掉
    JZUiMcpBridge* bridge = JZUiMcpBridge::instance();
    JZWindow* root = bridge ? bridge->currentWindow() : nullptr;
    if (!root) {
        sigFinished.emit(id, makeTextResult("没有可用的目标窗口 (尚未创建或已关闭): "
                                            "先 ui_windows 查看, 再 ui_activate_window 切换", true));
        return;
    }
    JZAiDriver* driver = root->aiDriver();

    // 目标解析 / 动作清单 / 描述统一经窗口的 JZAiDriver
    JZWidget* w = driver->resolve(target);
    if (!w) {
        sigFinished.emit(id, makeTextResult("未找到目标: " + target +
                                            "; 可先 get_ui_state 查看控件树", true));
        return;
    }
    std::string desc = driver->widgetInfo(w)["contentDesc"].asString();
    if (desc.empty())
        desc = w->aiRole();

    // 点击类: 目标中心 -> 屏幕逻辑坐标, 经 driver 注入 Press/Release
    // (走 JZWindow::event 的命中分发, 与真实点击同一条路径; 无蒙版/动画)
    if (action == "click" || action == "toggle") {
        const JZPoint center(w->width() / 2, w->height() / 2);
        const JZPoint global = root->mapToGlobal(w->mapTo(root, center));
        driver->postEvent(new JZMouseEvent(JZMouseEvent::Press, JZMouseEvent::LeftButton,
                                           global, JZPoint()));
        driver->postEvent(new JZMouseEvent(JZMouseEvent::Release, JZMouseEvent::LeftButton,
                                           global, JZPoint()));
        sigFinished.emit(id, makeTextResult("ok: " + action + " " + desc));
        return;
    }

    // 其余动作: 先按控件声明的 AI 能力校验, 再在 UI 线程直调
    if (!driver->supports(w, action)) {
        sigFinished.emit(id, makeTextResult(
            "目标 (" + w->aiRole() + ") 不支持 " + action + "; 可用动作: " +
            Json::writeString(Json::StreamWriterBuilder(), driver->actionsJson(w)), true));
        return;
    }

    if (action == "setValue" || action == "setText") {
        if (auto* s = jzobject_cast<JZSlider*>(w)) {
            if (!value.isNumeric()) {
                sigFinished.emit(id, makeTextResult("setValue 需要 number 参数", true));
                return;
            }
            int v = value.asInt();
            s->setValue(v);
            s->sigValueChanged.emit(s->value());
        } else if (auto* sb = jzobject_cast<JZScrollBar*>(w)) {
            if (!value.isNumeric()) {
                sigFinished.emit(id, makeTextResult("setValue 需要 number 参数", true));
                return;
            }
            sb->setValue(value.asInt());   // setValue 内部已 emit sigValueChanged
        } else if (auto* spin = jzobject_cast<JZSpinBox*>(w)) {
            if (!value.isNumeric()) {
                sigFinished.emit(id, makeTextResult("setValue 需要 number 参数", true));
                return;
            }
            spin->setValue(value.asInt());
        } else if (auto* le = jzobject_cast<JZLineEdit*>(w)) {
            le->setText(value.asString());
        } else if (auto* te = jzobject_cast<JZTextEdit*>(w)) {
            te->setText(value.asString());
        } else {
            sigFinished.emit(id, makeTextResult(
                "目标 (" + w->aiRole() + ") 不支持 " + action, true));
            return;
        }
    } else if (action == "select") {
        if (!value.isNumeric()) {
            sigFinished.emit(id, makeTextResult("select 需要 number 参数", true));
            return;
        }
        int idx = value.asInt();
        if (auto* cb = jzobject_cast<JZComboBox*>(w)) {
            cb->setCurrentIndex(idx);
            cb->update();
            cb->currentIndexChanged.emit(cb->currentIndex());
            cb->currentTextChanged.emit(cb->currentText());
        } else if (auto* lw = jzobject_cast<JZListWidget*>(w)) {
            lw->setCurrentIndex(idx);
        } else if (auto* tw = jzobject_cast<JZTabWidget*>(w)) {
            tw->setCurrentIndex(idx);
        } else {
            sigFinished.emit(id, makeTextResult(
                "目标 (" + w->aiRole() + ") 不支持 select", true));
            return;
        }
    } else {
        sigFinished.emit(id, makeTextResult("未知动作: " + action, true));
        return;
    }
    sigFinished.emit(id, makeTextResult("ok: " + action + " " + desc));
}

// ==================== JZUiMcpBridge ====================

JZUiMcpBridge* JZUiMcpBridge::s_instance = nullptr;

JZUiMcpBridge::JZUiMcpBridge(JZObject* parent)
    : JZMcpServer(parent)
{
    core()->setServerInfo("JZUi", "0.1.0");
    core()->setInstructions(
        "运行中的控件树自动化工具。多窗口工程按这个顺序用: "
        "① ui_windows 看有哪些顶层窗口（active=系统活跃窗口, current=本服务当前目标窗口）; "
        "② ui_activate_window 切换目标窗口（target: '#viewId' / 标题子串 / 序号）; "
        "③ get_ui_state 看当前目标窗口的语义树"
        "（className/viewId/text/contentDesc/boundsInScreen/能力位/children）; "
        "④ ui_invoke 驱动交互（target: '#viewId' 按对象名, 或 className 如 'button'/'slider'）; "
        "⑤ ui_screenshot 截图核对。");
    // 先"看局面"再"动控件": 窗口类工具排在最前
    core()->registerTool(new JZUiWindowsTool(core()));
    core()->registerTool(new JZUiActivateWindowTool(core()));
    core()->registerTool(new JZUiGetStateTool(core()));
    core()->registerTool(new JZUiScreenshotTool(core()));
    core()->registerTool(new JZUiInvokeTool(core()));
}

JZUiMcpBridge* JZUiMcpBridge::instance()
{
    if (!s_instance)
        s_instance = new JZUiMcpBridge(jzApp);
    return s_instance;
}

bool JZUiMcpBridge::isInitialized()
{
    return s_instance != nullptr;
}

bool JZUiMcpBridge::initialize(int port, const std::string& windowSelector)
{
    if (port <= 0 || port > 65535)
        return false;
    if (s_instance)
        shutdown();   // 命令行端口覆盖环境变量/上一次监听
    JZUiMcpBridge* s = instance();
    if (!s)
        return false;
    if (!windowSelector.empty())
        s->setTargetSelector(windowSelector);   // 解析不到就回落活动窗口
    return s->listenHttp("127.0.0.1", port);
}

void JZUiMcpBridge::shutdown()
{
    if (!s_instance)
        return;
    s_instance->close();
    JZUiMcpBridge* old = s_instance;
    s_instance = nullptr;
    delete old;   // parent=jzApp, 析构里会从父对象摘掉
}

JZWindow* JZUiMcpBridge::currentWindow() const
{
    if (!jzApp)
        return nullptr;
    const auto list = jzApp->topLevelWindows();

    // 1) 显式固定目标 (环境变量 / ui_activate_window): 只在顶层窗口表里比指针,
    //    绝不访问可能已析构的对象
    for (JZWindow* w : list) {
        if (w && w == m_target)
            return w;
    }
    // 2) 系统当前活动窗口
    if (JZWindow* a = jzApp->activeWindow())
        return a;
    // 3) 第一个可见且已建原生窗口的顶层窗口
    for (JZWindow* w : list) {
        if (w && w->isVisible() && w->nativeHandle())
            return w;
    }
    return nullptr;
}

JZAiDriver* JZUiMcpBridge::aiDriver() const
{
    JZWindow* w = currentWindow();
    return w ? w->aiDriver() : nullptr;
}

void JZUiMcpBridge::setTarget(JZWindow* w)
{
    m_target = w;   // nullptr = 回到"跟随活动窗口"
}

bool JZUiMcpBridge::setTargetSelector(const std::string& selector)
{
    JZWindow* w = findWindow(selector);
    if (!w)
        return false;
    m_target = w;
    return true;
}

JZWindow* JZUiMcpBridge::findWindow(const std::string& target) const
{
    if (target.empty() || !jzApp)
        return nullptr;

    std::vector<JZWindow*> list = jzApp->topLevelWindows();

    // 1) '#viewId' —— 按对象名精确匹配
    if (target[0] == '#')
    {
        std::string name = target.substr(1);
        for (JZWindow* w : list)
        {
            if (w && w->objectName() == name)
                return w;
        }
        return nullptr;
    }

    // 2) 纯数字 —— 按 ui_windows 的 index (0 基)
    if (target.find_first_not_of("0123456789") == std::string::npos)
    {
        int idx = std::stoi(target);
        if (idx >= 0 && idx < (int)list.size())
            return list[idx];
        return nullptr;
    }

    // 3) 其余 —— 标题子串 (不区分大小写); 可见者优先
    std::string want = lower(target);
    for (JZWindow* w : list)
    {
        if (w && w->isVisible() && lower(w->title()).find(want) != std::string::npos)
            return w;
    }
    for (JZWindow* w : list)
    {
        if (w && lower(w->title()).find(want) != std::string::npos)
            return w;
    }
    return nullptr;
}
