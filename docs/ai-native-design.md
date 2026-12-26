# JZFramework 原生 AI 交互设计 (AI-Native UI Framework)

> 2026-09-01 起稿。目标: 让 AI 成为框架的一等公民 ——
> AI 可以**看**(语义树)、**动**(驱动 API)、**听**(事件流)、**说**(流式控件)、**建**(声明式 UI)。

---

## 0. 现状盘点 (设计依据)

已有能力 (直接复用, 不重复造):

| 模块 | 已有能力 | 在本设计中的角色 |
|---|---|---|
| JZAgent | OpenAI 兼容 LLM 客户端 + SSE 流式 + 完整 tool-calling 循环 (maxRounds/护栏) | **AI 大脑**, 无需再写 LLM 客户端 |
| JZMcpServer | MCP tools 子集 (JSON-RPC, HTTP + WebSocket 传输, 异步 tool + 信号回送) | AI 与 UI 之间的**标准协议出口** |
| JZJSEngine | QuickJS + jsbind + Promise/异步 + fetch | 胶水层 / 用户脚本 agent |
| JZNet | WebSocket client/server、HTTP client (keep-alive/TLS, Agent 的底座) | 事件流推送通道 |
| JZObject | 信号槽 (跨线程 Auto→Queued 投递事件队列) + JZVariant | **线程桥的现成机制** |
| JZWidget | 保留模式控件树 + paintEvent + postEvent 失效重绘 (JZWin32Thread 单线程 UI) | 被观测/被驱动的目标 |
| JZJson | jsoncpp DOM + 流式序列化 | 所有接口的数据格式 |

核心缺口 (全部在 UI 侧):
1. 控件没有语义信息 (role/name/value/actions) → AI 只能看像素, 无法理解界面;
2. 没有程序化驱动 API → AI 无法读状态/调动作;
3. 没有声明式 UI → AI 无法生成界面 (LLM 输出 C++ 不可行);
4. 没有流式内容控件 → LLM token 流无处安放;
5. JZObject 无按名反射 → 工具导出全手工 (McpTool/AgentTool/jsbind 三套各写一遍);
6. JZMcpServer 缺 initialize 握手 / resources / prompts / stdio → 主流 MCP 客户端连不上。

---

## 1. 定位与三个角色

```
┌─────────────────────────────────────────────────────┐
│                    AI (任何线程)                      │
│   JZAgent(LLM) / 外部 MCP 客户端 / QuickJS 脚本       │
└──────┬──────────────┬──────────────┬────────────────┘
       │ MCP tools     │ WebSocket     │ C++ API
       ▼               ▼ (事件流推送)   ▼
┌─────────────────────────────────────────────────────┐
│  L3 协议层: JZUiMcpBridge (tools+resources) / WS 推送 │
├─────────────────────────────────────────────────────┤
│  L2 驱动层: JZUiDriver                               │
│    find(selector) / read / act / observe             │
│    (全部经 postEvent 投递到 UI 线程执行, 结果信号回送)  │
├─────────────────────────────────────────────────────┤
│  L1 语义层: JZWidget::aiRole/aiName/aiValue/aiActions│
│             dumpSemanticTree()  ← AI 的"眼睛"        │
├─────────────────────────────────────────────────────┤
│  JZWidget 控件树 (UI 线程: JZWin32Thread 消息循环)     │
│   + L4 生成层: JZUiBuilder::fromJson (声明式 UI)      │
│   + L5 会话层: JZChatPanel / JZMarkdownView (流式)    │
└─────────────────────────────────────────────────────┘
```

**AI 的三个角色** (决定三组 API):

1. **AI as Driver (AI 操作 UI)** — 界面是 agent 的 tool。
   agent 读语义树 → 推理 → 调动作 → 观察变化。典型: 自动化测试、无障碍代理、运维 agent。
2. **AI as Builder (AI 生成 UI)** — 界面是 agent 的输出。
   LLM 输出声明式 JSON → JZUiBuilder 构建控件树 → 热替换。LLM 擅长 JSON, 不擅长 C++。
3. **AI as Companion (UI 内嵌 AI)** — AI 是界面的内容/功能。
   聊天面板、流式 markdown、语义搜索。JZAgent 已有闭环, 缺的只是 UI 控件。

---

## 2. 分层设计

### L1 语义层 — AI 的眼睛 (地基, 最优先)

JZWidget 增加四个虚函数 + 一个导出方法:

```cpp
class JZWidget {
public:
    // 语义接口 (默认实现给出合理值, 各控件按需重写)
    virtual std::string aiRole() const;      // "window"/"button"/"slider"/"list"/"text"...
    virtual std::string aiName() const;      // 人类可读名 (默认: objectName 或文本内容)
    virtual JZVariant aiValue() const;       // 当前值: 文本/选中/进度值...
    virtual std::vector<JZAiAction> aiActions() const;  // 支持的动作清单

    // 整棵语义树导出 (带几何: scale 后的逻辑 rect, 供多模态模型对准像素)
    Json::Value dumpSemanticTree(int maxDepth = -1) const;

    void setObjectName(const std::string&);  // 已有? 若无则补 — selector 的锚点
};

struct JZAiAction {
    std::string name;      // "click" / "setValue" / "select" / "scroll"
    Json::Value paramsSchema;  // JSON Schema (直接喂 MCP tool schema)
};
```

各控件的重写要点 (量小, 每个控件 5~10 行):
- JZPushButton: role=button, actions=[click];
- JZSlider: role=slider, value=当前值, actions=[setValue];
- JZCheckbox/JZSwitch/JZRadioButton: role=checkbox/switch/radio, value=checked, actions=[toggle];
- JZComboBox: role=combo, value=当前项, actions=[select(index|text)];
- JZTextEdit/JZLabel: role=textbox/label, value=text, actions=[setText];
- JZListWidget: role=list, value=children 摘要, actions=[selectItem, scroll];
- JZTableWidget: role=table, value=可见区摘要, actions=[selectCell, scroll];

语义树 JSON 形态:
```json
{ "role": "window", "name": "JZWidget Widgets", "rect": [0,0,800,600],
  "children": [
    { "role": "list", "name": "widget-list", "value": {"current": 0, "items": ["Label", ...]},
      "children": [...] },
    { "role": "button", "name": "Update", "actions": [{"name":"click"}] } ] }
```

### L2 驱动层 — 每窗口一个 JZAiDriver

`JZWindow::aiDriver()` 懒建一个 `JZAiDriver`（parent=窗口，随窗口销毁）。它是无状态门面，
不做蒙版/光标动画/动作路由；AI 与 MCP 统一从它取三样东西：

```cpp
class JZAiDriver : public JZObject {
public:
    // 控件树与每个控件的 AI 操作 (在窗口线程读)
    Json::Value semanticTree(int maxDepth = -1) const;      // = JZWidget::dumpSemanticTree
    Json::Value widgetInfo(JZWidget* w) const;              // 单节点(不含子树)
    JZWidget*   resolve(const std::string& selector) const; // "#viewId" / role
    std::vector<JZAiAction> actions(JZWidget* w) const;
    bool        supports(JZWidget* w, const std::string& action) const;
    Json::Value actionsJson(JZWidget* w) const;

    // 取帧
    JZImage grab() const;                  // 最近上屏帧
    JZImage render(float scale = 0) const; // 当场重绘帧

    // 任意 JZEvent 注入: post 异步接管所有权(任意线程), send 同步不接管(返回 accepted)
    void postEvent(JZEvent* ev);
    bool sendEvent(JZEvent* ev);
};
```

控件自身的 `aiRole/aiText/aiName/aiActions/aiRangeValue/aiItems` 是唯一真源，
`dumpSemanticTree` 负责序列化；MCP 的 `get_ui_state`/`ui_invoke`/`ui_screenshot` 全部经
driver 取树、解析目标、查动作清单、取帧与投递事件，不再各自实现一套路由。

线程模型:
- 取帧/控件树/`aiDriver()` 首次调用须在窗口线程（`JZObject` 构造绑定当前线程）；
- `postEvent` 走 `JZApplication::postEvent(window, ev)`，任意线程可调，窗口线程按类型
  分发（mouse 命中测试 / key 焦点链 / close / 自定义事件落到重写的 `event()`）；
- `sendEvent` 同步派发，宜在窗口线程；跨线程会等待窗口线程处理完。

### L3 协议层 — 标准出口

1. **MCP tools** (全局唯一的 `JZUiMcpBridge`, 组合 JZMcpServer + 各窗口的 `JZAiDriver`):
   由 `JZDriver::init()` 按环境变量启动 (`JZ_UI_MCP_PORT`);
   **目标窗口无状态**: 每个工具自带可选 `window` 参数 (= `ui_windows` 的 `id`, 窗口对象地址),
   省略则取系统当前活动窗口 (再退第一个可见已建顶层窗口)。服务端不记"当前窗口";
   `ui_activate_window(target)` 只做前置+抢焦点, 不改别的工具的目标 (只按 id 认, 认不出再按
   `#viewId`/index/标题子串兜一次);
   - `ui_windows` — 顶层窗口表 (`id` / index / viewId / title / visible / native / active / bounds);
   - `get_ui_state(window?, maxDepth?)` — 无障碍语义树 (AccessibilityNodeInfo 风格);
   - `ui_invoke(window?, target, action, value?)` — 驱动控件 (target 是**控件**选择器);
   - `ui_screenshot(window?, format?)` — 离屏重绘 → jpeg/png base64 (逻辑像素/窗口口径, 不落盘),
     给多模态模型;
   - `ui_key(window?, key, type, modifiers?, text?)` — 注入键盘事件 (press/release/click);
   - 事件流: WS 传输的 `notifications/ui_changed` (sigSemanticChanged → 推送) — **尚未实现**。
2. **MCP 补全** (与主流客户端互通的前提, 独立小任务):
   - initialize/initialized 握手 + capabilities;
   - `resources/`: 语义树作为 `ui://tree` 资源;
   - stdio 传输 (本地 CLI agent 用)。
3. **WebSocket 事件流**: JZNet 已有 WS server, 直接桥 sigSemanticChanged。

### L4 生成层 — AI 建 UI

**两种等价序列化: JSON schema (程序友好) 与 HTML 标签 (LLM 最熟)。**
命名原则: **一份名字三处用 —— C++ 类名 = HTML 标签名 = CSS 类型选择器** (大小写敏感, 无第二套映射表)。

声明式 schema (与语义树同源, agent 可读也可写):

```json
{ "type": "vbox", "margin": 8, "spacing": 4, "children": [
    { "type": "label",   "id": "title", "text": "设备控制" },
    { "type": "slider",  "id": "volume", "min": 0, "max": 100, "value": 30 },
    { "type": "checkbox","id": "mute",   "text": "静音", "checked": false },
    { "type": "hbox", "children": [
        { "type": "push", "id": "ok", "text": "确定", "onClick": "apply" },
        { "type": "stretch" } ] } ] }
```

```cpp
class JZUiBuilder {
public:
    // schema -> 控件树; id 控件自动 setObjectName (selector/绑定的锚点)
    static JZWidget* fromJson(const Json::Value& schema, JZWidget* parent);
    // 事件接线: 把 schema 里的 "onClick": "apply" 绑到 handler
    //   handler 可以是: JZAgentTool / JS 回调 (JZJSEngine) / C++ std::function
    static void bindActions(JZWidget* root, JZObject* handler);
    // 热更新: diff 两份 schema, 最小改动控件树 (后期; 先做整树重建)
};
```

要点:
- 控件工厂注册表 `map<string, factoryFn>`, 新控件一行注册;
- schema 即 agent 的输出协议 —— JZAgent 配一个 `build_ui` tool, 参数就是 schema;
- 校验: 用 JZAgentTool 的 ParamSchema 机制约束 LLM 输出, 非法字段拒绝;
- 布局直接复用现有 JZBoxLayout/JZGridLayout (margin/spacing/stretch 语义已就绪)。

#### L4.1 HTML 标签格式 (与 JSON 等价)

- 标签 = 类名 (`<JZComboBox>`); 属性 → 控件 API (`id`→objectName, `class`→styleClass 多类,
  `style`→内联样式, `value`→数据 API); `on-xxx` → 信号接线 (bindActions);
- 数据项用子标签 (`<option value="mcp">规则引擎</option>` → m_items, 不产生子控件);
- 布局走容器属性 (`layout="vbox" spacing="4" margin="8"`, 子项 `stretch="1"`);
- `<jz-ui>` 根 + `<style>` 块 = Vue SFC 等价物 (结构+样式+接线, LLM 单次输出整套界面)。

```html
<jz-ui>
  <style>
    JZComboBox { border: 1px solid var(--border); border-radius: 4px; }
    .config-select:focus { border-color: var(--accent); }
  </style>
  <JZComboBox id="llmRole" class="config-select" value="mcp">
      <option value="mcp">规则引擎</option>
      <option value="llm">云端LLM</option>
  </JZComboBox>
</jz-ui>
```

全家族映射 (标签=类名): `<JZWindow title layout>` / `<JZLabel text align>` / `<JZPushButton
text onClick>` / `<JZComboBox><option>` / `<JZTextEdit text password>` / `<JZSlider min max
value>` / `<JZSwitch|JZCheckbox|JZRadioButton checked text>` / `<JZListWidget><item>` /
`<JZTableWidget><column>` / `<JZImageLabel src>` / `<JZWidget layout>`。

HTML 与 JSON 由 JZUiBuilder 归一到同一中间模型 (控件树+属性表), AI 爱用哪个用哪个。

### L5 会话层 — UI 内嵌 AI

```cpp
// 流式聊天面板: JZAgent 的 sigReply(增量) -> append, 线程安全 (内部 postEvent)
class JZChatPanel : public JZWidget {
public:
    void attachAgent(JZAgent* agent);
    void sendUserText(const std::string& text);   // -> agent->ask()
    // 渲染: 气泡列表 (user/assistant), token 流 append, 打字指示
};

class JZMarkdownView : public JZWidget {   // 先支持: 标题/列表/代码块/粗体
};
```

JZAgent 需要的小改造: 流式增量信号 (processResponseDelta 已有, 确认 sigReply 是增量粒度)
+ `runTool` 时把 UI 动作工具挂进去。

---

## 3. 安全与权限

- **默认只读**: 语义树/取帧只读开放; 写操作经 MCP `ui_invoke` 显式调用;
- **危险动作确认**: schema 里标 `"confirm": true` 的动作 → 自动弹 JZMessageBox (UI 线程天然能弹);
- **审计**: 每次 act 落一条日志 (时间/selector/action/args/结果), 复用 JZDebug;
- **作用域**: 每个 JZAiDriver 绑定一个 JZWindow; 跨窗口由各工具自己的 `window` 参数决定
  (省略 = 当前活动窗口), 服务端不存"当前窗口", 所以并发/多客户端不会互相改目标。

---

## 4. 路线图 (每步都有可演示的产物)

| 里程碑 | 内容 | 演示 |
|---|---|---|
| **M1 看得见** | L1 语义接口 + dumpSemanticTree + selector resolve; 各控件重写 ai* | 命令行工具连上 WS, dump 出主窗口语义树 |
| **M2 动得了** | L2 JZUiDriver (act 走 postEvent) + JZUiMcpBridge 4 个 tools; JZMcpServer 补 initialize/resources | 外部 MCP 客户端 (如 Claude Desktop) "点击 Slider 页并读值" |
| **M3 说得上** | L5 JZChatPanel + JZMarkdownView + JZAgent 增量流接线 | 框架内置 AI 助手面板, 流式回答 |
| **M4 建得出** | L4 JZUiBuilder schema + bindActions + build_ui agent tool | 对话框里让 AI "生成一个设备配置表单", 即时出现可用界面 |
| **M5 生态** | stdio MCP / 截图 tool / JS 脚本 agent (QuickJS) / JZSimulator 推送通道 / 审计 | QuickJS 写的 agent 操控模拟器界面 |

里程碑 1/2 与当前 GDI+ 后端无耦合 (纯逻辑层), 不阻塞窗口/渲染侧的后续演进。

---

## 5. 设计原则 (后续所有取舍的依据)

1. **事件队列是唯一的桥**: AI 永远不直接碰 UI 线程对象 —— 复用 postEvent, 不引入锁;
2. **语义树优先于像素**: 截图/坐标是补充 (M5), role/name/value 才是 AI 的主通道;
3. **MCP 是标准接口, 不发明私有协议**: 让通用 agent 客户端零成本接入;
4. **声明式 JSON 而非代码生成**: AI 建界面的唯一合法路径, 可校验、可热更、可 diff;
5. **反射最小化**: 不做全量反射, 只做"注册式导出" (一行把成员函数挂成 tool), 避免过度工程;
6. **每个里程碑独立可演示**: 不做一次性大重构。

---

## 6. 立即可做的小事 (M1 前置, 半天级)

1. JZWidget 补 `objectName` (若查无) + `dumpSemanticTree` 骨架 (先只导 role=name=类名);
2. 语义树 JSON 化后接进 JZMcpServer 做成第一个 tool `ui_dump_tree` (JZUiDriver 可以先不做,
   tool 内部直接 postEvent 生成快照) —— 这是整条链路的最小纵向切片;
3. 用 JZAgent 现成 tool-calling 循环挂这个 tool, 验证 "agent 能描述出当前界面"。
