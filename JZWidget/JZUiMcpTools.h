#ifndef JZ_UI_MCP_TOOLS_H_
#define JZ_UI_MCP_TOOLS_H_
// AI-Native L3 (ai-native-design.md): JZUiMcpBridge —— 组合 JZMcpServer + UI 语义工具。
// 仅当 JZMcpServer 模块参与构建时 (HAS_JZMcpServer, 见 JZWidget.cmake) 才编译本文件。
// 全部工具均由主线程事件循环驱动, run() 在 UI 线程执行, 直接操作控件树安全。
//
// 工具集(都以"当前目标窗口"为操作对象, 可随时切换):
//   ui_windows          列出所有顶层窗口 (标题/viewId/可见/原生句柄/活跃/当前目标/位置尺寸)
//   ui_activate_window  切换并激活目标窗口 (target: '#viewId' / 标题子串 / 序号)
//   get_ui_state        导出当前目标窗口的无障碍语义树
//   ui_screenshot       抓当前目标窗口的帧 -> jpeg/png base64 (MCP image content, 默认 jpeg)
//   ui_invoke           在当前目标窗口里驱动控件交互 (经 JZAiDriver 注入事件/直调改值)
//   ui_key              向当前目标窗口注入键盘事件 (press/release/click)，供游戏快捷键/按键操作
//
// JZUiMcpBridge 全局唯一, 由 JZDriver 按环境变量启动 (JZ_UI_MCP_PORT / JZ_UI_MCP_WINDOW)。
// 不固定目标时每次取系统当前活动窗口 (没有则第一个可见顶层窗口); ui_activate_window
// 可固定目标。多窗口工程先 ui_windows 看清局面再切目标。工具本身无状态。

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

// ui_windows: 列出顶层窗口 (含 active=系统活跃窗口 / current=本服务的当前目标窗口)
class JZFRAMEWORK_API JZUiWindowsTool : public JZMcpTool
{
    JZ_OBJECT_DECLARE(JZUiWindowsTool)

public:
    explicit JZUiWindowsTool(JZObject* parent = nullptr);
    void run(const Json::Value& id, const Json::Value& args) override;

private:
};

// ui_activate_window: 切换并激活目标窗口 (之后 get_ui_state/ui_screenshot/ui_invoke 都作用于它)
class JZFRAMEWORK_API JZUiActivateWindowTool : public JZMcpTool
{
    JZ_OBJECT_DECLARE(JZUiActivateWindowTool)

public:
    explicit JZUiActivateWindowTool(JZObject* parent = nullptr);
    void run(const Json::Value& id, const Json::Value& args) override;

private:
};

// ui_key: 向当前目标窗口注入 JZKeyEvent (走窗口焦点链)。
//   key: 键名 (Space/Enter/Escape/Left/Up/R/F1/A...，可带 Key_ 前缀) 或数字键码;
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

// JZUiMcpBridge: 全局唯一的 JZMcpServer + 五个无状态 UI 工具。
// 由 JZDriver 按环境变量启动:
//   JZ_UI_MCP_PORT    >0 才监听 127.0.0.1:<port>/mcp; 未设或 0 = 不启动
//   JZ_UI_MCP_WINDOW  可选目标选择器 (#viewId / 序号 / 标题子串);
//                     缺省不固定, 每次取系统当前活动窗口(没有则第一个可见顶层窗口)
class JZFRAMEWORK_API JZUiMcpBridge : public JZMcpServer
{
    JZ_OBJECT_DECLARE(JZUiMcpBridge)

public:
    static JZUiMcpBridge* instance();                       // 懒建全局唯一实例 (parent=jzApp)
    static bool isInitialized();                           // 是否已初始化 (命令行可据此不覆盖环境变量)
    // 重新初始化会先关掉已有实例 (命令行 --ui-mcp-port 覆盖 JZDriver 按 env 起的实例)
    static bool initialize(int port, const std::string& windowSelector = std::string());
    static void shutdown();                                // 与 JZDriver::deinit 对称

    // 当前目标: 显式固定目标(ui_activate_window / 环境变量)优先, 否则系统活动窗口,
    // 再否则第一个可见已建顶层窗口。每次现取, 不缓存可失效的窗口指针。
    JZWindow* currentWindow() const;
    JZAiDriver* aiDriver() const;

    // 固定目标 (nullptr = 回到"跟随活动窗口"); 不激活窗口
    void setTarget(JZWindow* w);
    bool setTargetSelector(const std::string& selector);

    // 解析窗口: "#viewId" 按对象名 / 全数字按序号(0 基) / 其余按标题子串(不区分大小写)
    JZWindow* findWindow(const std::string& target) const;

private:
    JZUiMcpBridge(JZObject* parent = nullptr);

    static JZUiMcpBridge* s_instance;
    JZWindow* m_target = nullptr;   // 裸指针, 只在仍位于顶层窗口表时才认
};

#endif // JZ_UI_MCP_TOOLS_H_
