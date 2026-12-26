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
#include "JZKeyEvent.h"
#include "JZApplication.h"
#include "JZThread.h"
#include "JZImage.h"
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>
#include "json/json.h"

JZ_OBJECT_IMPL(JZUiGetStateTool, JZMcpTool)
JZ_OBJECT_IMPL(JZUiScreenshotTool, JZMcpTool)
JZ_OBJECT_IMPL(JZUiWindowsTool, JZMcpTool)
JZ_OBJECT_IMPL(JZUiActivateWindowTool, JZMcpTool)
JZ_OBJECT_IMPL(JZUiKeyTool, JZMcpTool)
JZ_OBJECT_IMPL(JZUiInvokeTool, JZMcpTool)
JZ_OBJECT_IMPL(JZUiMcpBridge, JZMcpServer)

// ==================== 公共小工具 ====================

// 窗口稳定标识: 窗口对象地址的十六进制 (窗口存活期间不变, 销毁后不复用为同一 id)。
// 与 Android 无障碍的 windowId 同角色: 每次调用自带, 服务端不记"当前窗口"。
static std::string windowIdText(JZWindow* w)
{
    if (!w)
        return std::string();
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)(uintptr_t)w);
    return std::string(buf);
}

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

// MCP 标准 image content: 图片字节的 base64 直接随工具结果回送, 不落盘。
// 同时附一条 text 摘要, 便于只看 text 的客户端知道尺寸/格式。
static Json::Value makeImageResult(const std::string& base64, int w, int h,
                                   const std::string& mimeType)
{
    Json::Value content(Json::arrayValue);
    Json::Value img(Json::objectValue);
    img["type"] = "image";
    img["mimeType"] = mimeType;
    img["data"] = base64;
    content.append(img);

    Json::Value summary(Json::objectValue);
    summary["type"] = "text";
    summary["text"] = "screenshot " + std::to_string(w) + "x" + std::to_string(h) +
                      " (" + mimeType + ", base64)";
    content.append(summary);

    Json::Value result(Json::objectValue);
    result["content"] = content;
    result["isError"] = false;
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

static std::string upper(std::string s)
{
    for (auto& c : s)
        c = (char)toupper((unsigned char)c);
    return s;
}

// 键名 -> JZKey 数值 (与 Win32 VK_* 一致)。支持 Key_ 前缀、常见别名、单字符与数字码。
static bool parseKeyCode(const std::string& in, uint32_t& key)
{
    std::string s = upper(in);
    const std::string prefix = "KEY_";
    if (s.compare(0, prefix.size(), prefix) == 0)
        s.erase(0, prefix.size());

    struct Pair { const char* name; uint32_t code; };
    static const Pair table[] = {
        { "BACKSPACE", Key_Backspace }, { "TAB", Key_Tab }, { "RETURN", Key_Return },
        { "ENTER", Key_Return }, { "SHIFT", Key_Shift }, { "CONTROL", Key_Control },
        { "CTRL", Key_Control }, { "ALT", Key_Alt }, { "ESCAPE", Key_Escape },
        { "ESC", Key_Escape }, { "SPACE", Key_Space }, { "PAGEUP", Key_PageUp },
        { "PAGEDOWN", Key_PageDown }, { "END", Key_End }, { "HOME", Key_Home },
        { "LEFT", Key_Left }, { "UP", Key_Up }, { "RIGHT", Key_Right },
        { "DOWN", Key_Down }, { "INSERT", Key_Insert }, { "DELETE", Key_Delete },
        { "LWIN", Key_LWin }, { "RWIN", Key_RWin },
        { "F1", Key_F1 }, { "F2", Key_F2 }, { "F3", Key_F3 }, { "F4", Key_F4 },
        { "F5", Key_F5 }, { "F6", Key_F6 }, { "F7", Key_F7 }, { "F8", Key_F8 },
        { "F9", Key_F9 }, { "F10", Key_F10 }, { "F11", Key_F11 }, { "F12", Key_F12 },
    };
    for (const auto& p : table) {
        if (s == p.name) { key = p.code; return true; }
    }
    if (s.size() == 1 && isalnum((unsigned char)s[0])) {
        key = (uint32_t)s[0];
        return true;
    }
    if (!s.empty() && (isdigit((unsigned char)s[0]) ||
        (s[0] == '0' && s.size() > 1 && (s[1] == 'X' || s[1] == 'x')))) {
        char* end = nullptr;
        unsigned long v = strtoul(s.c_str(), &end, 0);
        if (end && *end == '\0' && v > 0 && v <= 0xFFFFFFFFu) {
            key = (uint32_t)v;
            return true;
        }
    }
    return false;
}

static uint32_t parseKeyModifiers(const std::string& s)
{
    const std::string l = lower(s);
    uint32_t m = 0;
    if (l.find("shift") != std::string::npos) m |= JZKeyEvent::ShiftModifier;
    if (l.find("ctrl")  != std::string::npos) m |= JZKeyEvent::CtrlModifier;
    if (l.find("alt")   != std::string::npos) m |= JZKeyEvent::AltModifier;
    if (!s.empty() && s.find_first_not_of("0123456789") == std::string::npos)
        m |= (uint32_t)atoi(s.c_str());
    return m;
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

// 顶层窗口清单的简短文本 (错误提示用: 让 AI 能自己修正 window 参数)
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
        out += "#" + std::to_string(i) + " id=" + windowIdText(w)
             + " viewId=\"" + w->objectName() + "\""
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
    setDescription("导出目标窗口的无障碍语义树 (AccessibilityNodeInfo 风格 JSON: "
                   "className/viewId/text/contentDesc/boundsInScreen/能力位/children)。"
                   "window: 可选, ui_windows 的 id; 省略 = 系统当前活动窗口。"
                   "可选 maxDepth 限制深度。");
    setInputSchema(makeSchema({{"window", "string"}, {"maxDepth", "number"}}, {}));
}

void JZUiGetStateTool::run(const Json::Value& id, const Json::Value& args)
{
    // MCP 请求来自 HTTP/WS 线程: 控件树操作必须投递到 UI 线程执行
    int maxDepth = args.get("maxDepth", -1).asInt();
    const std::string windowKey = args.get("window", "").asString();
    runOnThread(jzApp->mainThread(), [this, id, maxDepth, windowKey]() {
        // 目标窗口本次现解析: 窗口可能刚被 JS 关掉
        std::string error;
        JZWindow* root = JZUiMcpBridge::resolveWindow(windowKey, error);
        if (!root) {
            sigFinished.emit(id, makeTextResult(error, true));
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
    setDescription("把目标窗口离屏重绘一帧, 以 base64 返回 (MCP image content), 不落盘。"
                   "window: 可选, ui_windows 的 id; 省略 = 系统当前活动窗口。"
                   "format=jpeg(默认, 快) / png(无损); jpeg 质量固定 90 且丢 alpha。输出按窗口"
                   "**逻辑像素** (与 ui_windows 的 bounds 宽高一致, 不含标题栏/桌面), 不是物理像素"
                   "也不是整屏; 后台/无头模式 (JZ_GAME_BACKGROUND=1) 与屏幕外窗口同样有效; "
                   "不走屏幕抓帧。");
    Json::Value schema = makeSchema({{"window", "string"}, {"format", "string"}}, {});
    Json::Value formats(Json::arrayValue);
    formats.append("jpeg");
    formats.append("png");
    schema["properties"]["format"]["enum"] = formats;
    schema["properties"]["format"]["default"] = "jpeg";
    schema["properties"]["format"]["description"] = "返回格式: jpeg(默认) 或 png";
    setInputSchema(schema);
}

void JZUiScreenshotTool::run(const Json::Value& id, const Json::Value& args)
{
    // format 为可选参数, 缺省/大小写混合都归一; 不合法的值在 UI 线程报错, 不走到截图。
    const std::string format = lower(args.get("format", "jpeg").asString());
    const std::string windowKey = args.get("window", "").asString();
    // GDI+/窗口操作线程亲和: 投递到 UI 线程执行
    runOnThread(jzApp->mainThread(), [this, id, format, windowKey]() {
        std::string error;
        JZWindow* root = JZUiMcpBridge::resolveWindow(windowKey, error);
        if (!root) {
            sigFinished.emit(id, makeTextResult(error, true));
            return;
        }
        screenshot(id, root, format);
    });
}

void JZUiScreenshotTool::screenshot(const Json::Value& id, JZWindow* root,
                                    const std::string& format)
{
    JZImage::Format imageFormat;
    std::string mimeType;
    if (format == "png") {
        imageFormat = JZImage::Format::Png;
        mimeType = "image/png";
    } else if (format == "jpeg" || format == "jpg") {
        imageFormat = JZImage::Format::Jpeg;
        mimeType = "image/jpeg";
    } else {
        sigFinished.emit(id, makeTextResult("format 只支持 jpeg / png", true));
        return;
    }

    // 走 JZAiDriver::render (JZWidget::render 离屏重绘整棵控件树 -> RGBA):
    // 不取"最近一次上屏帧", 因此后台模式(JZ_GAME_BACKGROUND=1 丢脏区/不 ShowWindow)
    // 与屏幕外窗口都能拿到真实内容; grab() 只在确实需要"屏幕上那一帧"时用。
    // scale=1 => 窗口逻辑像素 (960x600 就是 960x600), 与 ui_windows bounds / 语义树
    // boundsInScreen 的宽高同口径; 默认 render() 会按 DPI 放大到物理像素, 不适合做坐标判读。
    JZImage img = root->aiDriver()->render(1.0f);
    if (img.isNull()) {
        sigFinished.emit(id, makeTextResult("截屏失败 (窗口未创建或客户区为空)", true));
        return;
    }
    JZByteArray data = img.encode(imageFormat);
    if (data.isEmpty()) {
        sigFinished.emit(id, makeTextResult("图片编码失败 (" + format + ")", true));
        return;
    }
    JZByteArray b64 = data.toBase64();
    sigFinished.emit(id, makeImageResult(std::string(b64.constData(), b64.size()),
                                         img.width(), img.height(), mimeType));
}

// ==================== ui_windows / ui_activate_window ====================

JZUiWindowsTool::JZUiWindowsTool(JZObject* parent)
    : JZMcpTool(parent)
{
    setName("ui_windows");
    setDescription("列出所有顶层窗口: id(稳定标识, 传给其它工具的 window 参数) / index(仅用于人读, "
                   "建窗关窗后会变, 不要当 id) / viewId(objectName) / title / className / visible / "
                   "native(原生窗口是否已创建) / active(系统当前活跃窗口) / bounds[x,y,w,h](屏幕逻辑坐标)。"
                   "目标窗口不记在服务里: 每次调用自己带 window=id, 省略则用当前活动窗口。");
    setInputSchema(makeSchema({}, {}));
}

void JZUiWindowsTool::run(const Json::Value& id, const Json::Value& args)
{
    (void)args;
    runOnThread(jzApp->mainThread(), [this, id]() {
        JZWindow* active = jzApp->activeWindow();                   // 系统活跃窗口(可能为空)

        std::vector<JZWindow*> list = jzApp->topLevelWindows();      // 拷贝: 遍历期间窗口表可能变
        Json::Value arr(Json::arrayValue);
        for (int i = 0; i < (int)list.size(); i++)
        {
            JZWindow* w = list[i];
            if (!w)
                continue;
            Json::Value e(Json::objectValue);
            e["id"] = windowIdText(w);
            e["index"] = i;
            if (!w->objectName().empty())
                e["viewId"] = w->objectName();
            e["title"] = w->title();
            e["className"] = w->aiRole();
            e["visible"] = w->isVisible();
            e["native"] = (w->nativeHandle() != nullptr);
            e["active"] = (w == active);
            e["bounds"] = windowBounds(w);
            arr.append(e);
        }

        Json::Value out(Json::objectValue);
        out["count"] = (int)arr.size();
        out["windows"] = arr;
        // 顶层字段直接给活跃窗口的 id/名字, 少解析一层 (无名则用标题)
        out["activeId"] = windowIdText(active);
        out["active"] = active ? (active->objectName().empty() ? active->title() : active->objectName())
                               : std::string();
        sigFinished.emit(id, makeTextResult(Json::writeString(Json::StreamWriterBuilder(), out)));
    });
}

JZUiActivateWindowTool::JZUiActivateWindowTool(JZObject* parent)
    : JZMcpTool(parent)
{
    setName("ui_activate_window");
    setDescription("把目标窗口提到前台并抢焦点(前置 + 焦点)。target: ui_windows 的 id; 也兼容 "
                   "'#viewId'(对象名) / 数字(ui_windows 里的 index, 0 基) / 标题子串(不区分大小写)。"
                   "**只激活, 不改其它工具的目标**: get_ui_state / ui_screenshot / ui_invoke / ui_key "
                   "仍需各带 window 参数 (省略才取当前活动窗口)。返回里 active 表示这次是否真的抢到前台 —— "
                   "Win32 前台锁定可能拒绝切换, 这种情况 active=false, 再调一次即可。");
    setInputSchema(makeSchema({{"target", "string"}}, {"target"}));
}

void JZUiActivateWindowTool::run(const Json::Value& id, const Json::Value& args)
{
    std::string target = args.get("target", "").asString();
    runOnThread(jzApp->mainThread(), [this, id, target]() {
        // id 优先; 认不出再按选择器 (#viewId / index / 标题子串) 兜一次
        JZWindow* w = JZUiMcpBridge::resolveWindow(target);
        if (!w)
            w = JZUiMcpBridge::findWindow(target);
        if (!w) {
            sigFinished.emit(id, makeTextResult("未找到顶层窗口: \"" + target +
                                                "\"; 可选: " + windowListText(), true));
            return;
        }

        w->activateWindow();

        Json::Value out(Json::objectValue);
        out["ok"] = true;
        out["id"] = windowIdText(w);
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
        // active=false 说明系统前台锁定拒绝了这次切换 (Win32 规则)
        out["active"] = w->isActiveWindow();
        out["bounds"] = windowBounds(w);
        sigFinished.emit(id, makeTextResult(Json::writeString(Json::StreamWriterBuilder(), out)));
    });
}

// ==================== ui_key ====================

JZUiKeyTool::JZUiKeyTool(JZObject* parent)
    : JZMcpTool(parent)
{
    setName("ui_key");
    setDescription("向目标窗口注入键盘事件 (走焦点链, 与真实按键同路径)。"
                   "window: 可选, ui_windows 的 id; 省略 = 系统当前活动窗口。"
                   "key: Space/Enter/Escape/Left/Up/Right/Down/R/A/F1 等键名(可带 Key_ 前缀), "
                   "或单字符 / 数字键码; type: press|release|click(默认 click=按下+抬起); "
                   "modifiers: 可选 shift/ctrl/alt; text: 可选可打印文本。"
                   "适合游戏按键(开火/重开)与快捷键。");
    setInputSchema(makeSchema({{"window", "string"}, {"key", "string"}, {"type", "string"},
                               {"modifiers", "string"}, {"text", "string"}},
                              {"key"}));
}

void JZUiKeyTool::run(const Json::Value& id, const Json::Value& args)
{
    runOnThread(jzApp->mainThread(), [this, id, args]() {
        keyOnUi(id, args);
    });
}

void JZUiKeyTool::keyOnUi(const Json::Value& id, const Json::Value& args)
{
    uint32_t key = 0;
    if (!parseKeyCode(args.get("key", "").asString(), key)) {
        sigFinished.emit(id, makeTextResult(
            "无法识别 key: " + args.get("key", "").asString() +
            "; 可用 Space/Enter/Escape/Left/Up/R/F1/A 等键名、单字符或数字键码", true));
        return;
    }

    std::string type = lower(args.get("type", "click").asString());
    if (type.empty())
        type = "click";
    if (type != "press" && type != "release" && type != "click") {
        sigFinished.emit(id, makeTextResult("type 只能是 press/release/click", true));
        return;
    }

    const std::string windowKey = args.get("window", "").asString();
    std::string error;
    JZWindow* root = JZUiMcpBridge::resolveWindow(windowKey, error);
    if (!root) {
        sigFinished.emit(id, makeTextResult(error, true));
        return;
    }
    const uint32_t modifiers = parseKeyModifiers(args.get("modifiers", "").asString());
    std::string text = args.get("text", "").asString();
    if (text.empty() && key >= 0x20 && key <= 0x7E)
        text = std::string(1, (char)key);

    JZAiDriver* driver = root->aiDriver();
    auto post = [&](bool press) {
        JZKeyEvent* ev = new JZKeyEvent(key, modifiers, text);
        ev->setPress(press);
        driver->postEvent(ev);   // 交给窗口线程按焦点链分发
    };
    if (type == "press")
        post(true);
    else if (type == "release")
        post(false);
    else {
        post(true);
        post(false);
    }
    sigFinished.emit(id, makeTextResult("ok: " + type + " key=" + std::to_string(key)));
}

// ==================== ui_invoke ====================

JZUiInvokeTool::JZUiInvokeTool(JZObject* parent)
    : JZMcpTool(parent)
{
    setName("ui_invoke");
    setDescription("驱动目标窗口里的控件交互。window: 可选, ui_windows 的 id; 省略 = 系统当前活动窗口。"
                   "target: 控件, '#viewId' 按对象名, 或 className(role) 如 'button'/'slider'; "
                   "action: click|toggle|setValue|setText|select; value: setValue/setText/select 的参数。"
                   "控件目标与动作清单都取自该窗口的 JZAiDriver; 无动画/蒙版。");
    setInputSchema(makeSchema({{"window", "string"}, {"target", "string"}, {"action", "string"},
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
    const std::string windowKey = args.get("window", "").asString();
    const Json::Value& value = args.get("value", Json::Value());

    if (target.empty() || action.empty()) {
        sigFinished.emit(id, makeTextResult("target 与 action 必填", true));
        return;
    }
    // 目标窗口本次现解析: 窗口可能刚被 JS 关掉
    std::string error;
    JZWindow* root = JZUiMcpBridge::resolveWindow(windowKey, error);
    if (!root) {
        sigFinished.emit(id, makeTextResult(error, true));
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
        "运行中的控件树自动化工具。**目标窗口不由服务记住**: 每次调用的 window 参数自己给 "
        "（= ui_windows 的 id）, 省略则用系统当前活动窗口。多窗口工程按这个顺序用: "
        "① ui_windows 看有哪些顶层窗口（id / active=系统活跃窗口）; "
        "② 需要把某个窗口提到前台再操作时 ui_activate_window(target=id) —— 它只激活, 不改其它工具的目标; "
        "③ get_ui_state(window=id) 看语义树"
        "（className/viewId/text/contentDesc/boundsInScreen/能力位/children）; "
        "④ ui_invoke(window=id, target=控件) 驱动控件 / ui_key 注入按键（Space/R/方向键等游戏操作）; "
        "⑤ ui_screenshot(window=id) 截图核对。");
    // 先"看局面"再"动控件": 窗口类工具排在最前
    core()->registerTool(new JZUiWindowsTool(core()));
    core()->registerTool(new JZUiActivateWindowTool(core()));
    core()->registerTool(new JZUiGetStateTool(core()));
    core()->registerTool(new JZUiScreenshotTool(core()));
    core()->registerTool(new JZUiKeyTool(core()));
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

bool JZUiMcpBridge::initialize(int port)
{
    if (port <= 0 || port > 65535)
        return false;
    if (s_instance)
        shutdown();   // 命令行端口覆盖环境变量/上一次监听
    JZUiMcpBridge* s = instance();
    if (!s)
        return false;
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

// ==================== 窗口寻址 (纯函数, 无状态) ====================

std::string JZUiMcpBridge::windowId(JZWindow* w)
{
    return windowIdText(w);
}

JZWindow* JZUiMcpBridge::resolveWindow(const std::string& windowKey)
{
    if (!jzApp)
        return nullptr;
    const std::vector<JZWindow*> list = jzApp->topLevelWindows();

    // 1) 带 id: 只在顶层窗口表里按 id 比对 (不按地址解引用 -> 已销毁窗口的 id 只会"查不到")
    if (!windowKey.empty()) {
        for (JZWindow* w : list) {
            if (w && windowIdText(w) == windowKey)
                return w;
        }
        return nullptr;
    }
    // 2) 没带: 系统当前活动窗口
    if (JZWindow* a = jzApp->activeWindow())
        return a;
    // 3) 再退: 第一个可见且已建原生窗口的顶层窗口
    for (JZWindow* w : list) {
        if (w && w->isVisible() && w->nativeHandle())
            return w;
    }
    return nullptr;
}

JZWindow* JZUiMcpBridge::resolveWindow(const std::string& windowKey, std::string& error)
{
    if (JZWindow* w = resolveWindow(windowKey))
        return w;

    if (windowKey.empty())
        error = "没有可用的目标窗口 (尚未创建或已关闭): 先 ui_windows 查看, 再用 window=id 指定";
    else
        error = "未找到窗口 id: \"" + windowKey + "\" (可能已关闭); 可选: " + windowListText();
    return nullptr;
}

JZWindow* JZUiMcpBridge::findWindow(const std::string& selector)
{
    if (selector.empty() || !jzApp)
        return nullptr;

    std::vector<JZWindow*> list = jzApp->topLevelWindows();

    // 0) 先当 id 认 (ui_activate_window 的 target 允许直接带 ui_windows 的 id)
    for (JZWindow* w : list) {
        if (w && windowIdText(w) == selector)
            return w;
    }

    // 1) '#viewId' —— 按对象名精确匹配
    if (selector[0] == '#')
    {
        std::string name = selector.substr(1);
        for (JZWindow* w : list)
        {
            if (w && w->objectName() == name)
                return w;
        }
        return nullptr;
    }

    // 2) 纯数字 —— 按 ui_windows 的 index (0 基)
    if (selector.find_first_not_of("0123456789") == std::string::npos)
    {
        int idx = std::stoi(selector);
        if (idx >= 0 && idx < (int)list.size())
            return list[idx];
        return nullptr;
    }

    // 3) 其余 —— 标题子串 (不区分大小写); 可见者优先
    std::string want = lower(selector);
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
