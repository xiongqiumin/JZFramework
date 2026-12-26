#ifndef JZ_UI_MCP_TOOLS_H_
#define JZ_UI_MCP_TOOLS_H_
// AI-Native L3 (ai-native-design.md): JZUiMcpBridge —— 组合 JZMcpServer + UI 语义工具。
// 仅当 JZMcpServer 模块参与构建时 (HAS_JZMcpServer, 见 JZWidget.cmake) 才编译本文件。
// 全部工具均由主线程事件循环驱动, run() 在 UI 线程执行, 直接操作控件树安全。
//
// 工具集(每次调用自带 window 参数 —— 不记"当前窗口", 与 Android 无障碍同形):
//   ui_windows          列出所有顶层窗口 (id / index / 标题 / viewId / 可见 / 活跃 / 位置尺寸)
//   ui_activate_window  把某个窗口提到前台并抢焦点 (target = ui_windows 的 id)
//   get_ui_state        导出目标窗口的无障碍语义树
//   ui_screenshot       抓目标窗口的帧 -> jpeg/png base64 (MCP image content, 默认 jpeg)
//   ui_invoke           在目标窗口里驱动控件交互 (经 JZAiDriver 注入事件/直调改值)
//   ui_key              向目标窗口注入键盘事件 (press/release/click)，供游戏快捷键/按键操作
//
// window 参数 (get_ui_state / ui_screenshot / ui_invoke / ui_key, 可选):
//   · 省略或空 = 系统当前活动窗口 (没有则第一个可见已建顶层窗口), 每次现取, 不缓存;
//   · 或 ui_windows 返回的 id (= 窗口对象的十六进制地址, 窗口存活期间稳定)。
// 传了但不认 -> 报错并列出可选 id, **不回落**到活动窗口 (避免打错目标还"成功")。
//
// JZUiMcpBridge 全局唯一, 由 JZDriver 按环境变量启动 (JZ_UI_MCP_PORT)。
// 它只是 MCP server 的壳: 不持有目标窗口, 六个工具全部无状态。

#include "JZMcpServer.h"
#include "JZMcpTool.h"
#include <string>

class JZWindow;
class JZAiDriver;
class JZUiMcpBridge;

// get_ui_state: 导出无障碍语义树 (AccessibilityNodeInfo 风格 JSON)
class JZFRAMEWORK_API JZUiGetStateTool : public JZMcpTool
{
    JZ_OBJECT_DECLARE(JZUiGetStateTool)

public:
    explicit JZUiGetStateTool(JZObject* parent = nullptr);
    void run(const Json::Value& id, const Json::Value& args) override;

private:
};

// ui_screenshot: 经 JZAiDriver 离屏重绘当前目标窗口 -> jpeg/png base64 (不落盘, 默认 jpeg)
class JZFRAMEWORK_API JZUiScreenshotTool : public JZMcpTool
{
    JZ_OBJECT_DECLARE(JZUiScreenshotTool)

public:
    explicit JZUiScreenshotTool(JZObject* parent = nullptr);
    void run(const Json::Value& id, const Json::Value& args) override;

private:
    void screenshot(const Json::Value& id, JZWindow* root, const std::string& format); // UI 线程执行

};

// ui_windows: 列出顶层窗口 (id = 窗口句柄标识, active = 系统活跃窗口)
class JZFRAMEWORK_API JZUiWindowsTool : public JZMcpTool
{
    JZ_OBJECT_DECLARE(JZUiWindowsTool)

public:
    explicit JZUiWindowsTool(JZObject* parent = nullptr);
    void run(const Json::Value& id, const Json::Value& args) override;

private:
};

// ui_activate_window: 把目标窗口提到前台并抢焦点 (target = ui_windows 的 id)。
// 只做"激活", 不改任何全局状态: 其它工具的 window 参数仍然要自己传。
class JZFRAMEWORK_API JZUiActivateWindowTool : public JZMcpTool
{
    JZ_OBJECT_DECLARE(JZUiActivateWindowTool)

public:
    explicit JZUiActivateWindowTool(JZObject* parent = nullptr);
    void run(const Json::Value& id, const Json::Value& args) override;

private:
};

// ui_key: 向目标窗口注入 JZKeyEvent (走窗口焦点链)。
//   window: 可选, 见文件头; key: 键名 (Space/Enter/Escape/Left/Up/R/F1/A...，可带 Key_ 前缀) 或数字键码;
//   type: press/release/click(默认 = press+release);
//   modifiers: 可选 "shift"/"ctrl"/"alt" 组合; text: 可选可打印文本。
class JZFRAMEWORK_API JZUiKeyTool : public JZMcpTool
{
    JZ_OBJECT_DECLARE(JZUiKeyTool)

public:
    explicit JZUiKeyTool(JZObject* parent = nullptr);
    void run(const Json::Value& id, const Json::Value& args) override;

private:
    void keyOnUi(const Json::Value& id, const Json::Value& args);   // UI 线程执行
};

// ui_invoke: 目标解析与动作清单都经 JZAiDriver:
//   click/toggle -> 构造 JZMouseEvent 经 driver->postEvent() 注入窗口;
//   setValue/setText/select -> UI 线程直调控件。
// 无动画/蒙版/异步序列, sigFinished 当场回送。
class JZFRAMEWORK_API JZUiInvokeTool : public JZMcpTool
{
    JZ_OBJECT_DECLARE(JZUiInvokeTool)

public:
    explicit JZUiInvokeTool(JZObject* parent = nullptr);
    void run(const Json::Value& id, const Json::Value& args) override;

private:
    void invokeOnUi(const Json::Value& id, const Json::Value& args);   // UI 线程执行

private:
};

// JZUiMcpBridge: 全局唯一的 JZMcpServer + 六个无状态 UI 工具。
// 由 JZDriver 按环境变量启动:
//   JZ_UI_MCP_PORT    >0 才监听 127.0.0.1:<port>/mcp; 未设或 0 = 不启动
// 桥本身不记目标窗口 (没有 m_target): 目标只在每次调用时由 window 参数决定,
// 省略则取系统当前活动窗口。求值统一走 resolveWindow()。
class JZFRAMEWORK_API JZUiMcpBridge : public JZMcpServer
{
    JZ_OBJECT_DECLARE(JZUiMcpBridge)

public:
    static JZUiMcpBridge* instance();                       // 懒建全局唯一实例 (parent=jzApp)
    static bool isInitialized();                           // 是否已初始化 (命令行可据此不覆盖环境变量)
    // 重新初始化会先关掉已有实例 (命令行 --ui-mcp-port 覆盖 JZDriver 按 env 起的实例)
    static bool initialize(int port);
    static void shutdown();                                // 与 JZDriver::deinit 对称

    // ---- 窗口寻址 (纯函数, 不写任何成员) ----
    // 窗口的稳定标识: 窗口对象地址的十六进制 (如 "0x1a2b3c4d"), 窗口存活期间不变。
    static std::string windowId(JZWindow* w);
    // 解析 window 参数。windowKey 空 -> 系统活动窗口(再退第一个可见已建顶层窗口);
    // 非空 -> 按 id 精确匹配, 认不出返回 nullptr (不回落活跃窗口)。
    static JZWindow* resolveWindow(const std::string& windowKey);
    // 同上, 但认不出时给出可读错误 (带可选 id 清单), 供工具直接回给模型。
    static JZWindow* resolveWindow(const std::string& windowKey, std::string& error);
    // 按选择器找窗口: "#viewId" / 全数字(index, 0 基, ui_windows 的 index) / 标题子串。
    // ⚠ 只服务 ui_activate_window 的 target 参数 (等价 Android 无障碍"切窗口");
    //   其它工具一律只认 id (resolveWindow), 不走这套宽松匹配。
    static JZWindow* findWindow(const std::string& selector);

private:
    JZUiMcpBridge(JZObject* parent = nullptr);

    static JZUiMcpBridge* s_instance;
};

#endif // JZ_UI_MCP_TOOLS_H_
