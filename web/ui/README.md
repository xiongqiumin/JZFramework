# web/ui —— 统一视觉层（jz-ui）

仓库里唯一的 CSS/JS 视觉层源；设计说明见 `docs/web-ui-design.md`，肉眼验收页是 `demo.html`。

## 文件分工

| 文件 | 内容 |
| --- | --- |
| `tokens.css` | 变量唯一来源：`--jz-*` 颜色/间距/圆角/字号/阴影/层级/触控尺寸（浅色单主题） |
| `base.css` | reset + 排版 + 布局原语（`.jz-shell/.jz-stack/.jz-row/.jz-grid/.jz-scroll`）+ 焦点/减动效/滚动条 |
| `components.css` | 通用组件：按钮/徽标/卡片/表格/表单/composer/气泡/步骤/日志/空状态/弹窗/toast/tabs/分隔条 |
| `site-header.css` / `site-header.js` | 站点统一页头（`.jz-site-header`）：角色可见性、当前项、退出、改密弹窗 |
| `jz-ui.js` | 经典 IIFE：`JzUI.toast / dialog / confirm / initAutoScroll / watchLog` |
| `demo.html` | 组件总览（随包发到 `server_web/ui/demo.html`，现场可打开） |

## 现有组件

按层列出当前已有的东西（`*` 为运行期由 JS 加的状态类，不用手写）：

### 布局原语（`base.css`）

| 类 | 用途 |
| --- | --- |
| `.jz-shell` | 整页纵向骨架（顶栏 + 主体，`min-height: 100dvh`） |
| `.jz-row` / `.jz-stack` | 横排 / 竖排，统一 `gap: var(--jz-sp-2)` |
| `.jz-grid` | 自适应卡片栅格（`auto-fit, minmax(240px, 1fr)`） |
| `.jz-grow` / `.jz-scroll` | 占满剩余空间（`flex:1; min-width/min-height:0`）/ 内部滚动 |
| `.jz-wrap` | 内容宽度上限 1280px 居中 |
| `.jz-sr-only` / `.hidden` / `[hidden]` | 只给读屏 / 强制隐藏（含 `!important`） |

### 通用组件（`components.css`）

| 组件 | 结构与用法 | 变体 / 状态 |
| --- | --- | --- |
| 页头（产品用） | `site-header.css`：`.jz-site-header > .jz-site-brand + .jz-site-nav + .jz-site-spacer + .jz-site-user` + `.jz-btn` | `site-header.js` 控制 `[data-user-name]`、`[data-admin-only]`、`[data-logout]`、当前项 `is-active` |
| 通用顶栏 | `.jz-topbar > .jz-brand(.jz-brand__logo/__title/__sub) + .jz-tools` | 独立页备用；产品页统一用 `.jz-site-header` |
| 按钮 | `<button class="jz-btn">` | `--primary` `--ghost` `--danger`、`--sm`、`:disabled`；触屏自动 ≥ `--jz-tap` |
| 徽标 | `<span class="jz-badge">` | `--ok` `--fail` `--warn` `--info`，默认中性灰 |
| 卡片 | `.jz-card > .jz-card__hd + .jz-card__bd + .jz-card__ft` | `--flat`（去阴影） |
| 表格 | `.jz-table-wrap > table.jz-table` | `tr.is-sel`、`.jz-table__num`（右对齐等宽数字）、`.jz-table__mono`；`<640px` 下每个 `td` 带 `data-label` 自动转卡片 |
| 表单 | `.jz-field > label + .jz-input / .jz-textarea` | `.jz-field--row`（横排）、`.jz-input--err`（错误边框）、`.jz-form-err`（行内错误提示，`role="alert"`） |
| 输入区 | `.jz-composer > .jz-composer__field(.jz-composer__label + .jz-input) + .jz-composer__box(.jz-textarea + .jz-composer__actions)` | `.jz-composer__hint`；textarea 底部已留出按钮位；手机上隐藏 label |
| 对话 | `.jz-chat > .jz-msg(.jz-msg__meta + .jz-bubble)` | `.jz-msg--user`（右/主色）、`--agent`（左/白底）、`--error`（失败浅红）；气泡内 `pre/.jz-log` 自带滚动窗口 |
| 执行过程 | `.jz-step > i.jz-step__dot + .jz-step__tag + .jz-step__body` | `--ok`（绿点）、`--fail`（红点）、`--run`（蓝点脉冲，受 `prefers-reduced-motion` 控制） |
| 日志块 | `<pre class="jz-log" data-autoscroll>` | 等宽字体、独立滚动（`48vh`）；`data-autoscroll` 自动贴底，动态插入的元素调 `JzUI.watchLog(el)` |
| 空状态 | `.jz-empty` | 一句话说明 + 可选按钮 |
| Tabs | `.jz-tabs > .jz-tab` | `is-active`（当前项）；`--line`（下划线）、`--side`（侧栏纵排） |
| 分隔条 | `.jz-splitter`（可拖列宽） | 拖拽时 JS 加 `is-drag`，`body` 加 `is-col-resize`；行为见 `common.js::JZ.splitter()` |
| 弹窗 | 原生 `<dialog class="jz-dialog">` + `__hd(__title/__x)` + `__bd` + `__ft`；JS：`JzUI.dialog(opts)` / `JzUI.confirm(text, opts)` | `--lg`（宽弹窗）、`__bd--html`（`html:true` 时）、`__desc`；`opts`：`html:true`、`role:'alertdialog'`、`closable:false`（无 ×）、`dismissible:false`（禁点遮罩/Esc）、`actions:[{text,value,kind}]`；打开时锁底层滚动（`body.jz-dialog-open`） |
| Toast | `JzUI.toast(text, kind, ms)`（注入 `#jz-toasts`） | `kind`: `ok` / `fail` / `warn`，默认 3s 消失，同时最多 3 条，`aria-live="polite"` |

### JS 入口（`jz-ui.js` / `site-header.js`）

| 入口 | 说明 |
| --- | --- |
| `JzUI.toast(text, kind, ms)` | 全局提示 |
| `JzUI.dialog(opts)` | 原生 `<dialog>`，返回 `Promise<value\|null>` |
| `JzUI.confirm(text, opts)` | 确认框，返回 `Promise<boolean>` |
| `JzUI.initAutoScroll(root)` | 给 `root` 内已有 `[data-autoscroll]` 元素挂贴底观察 |
| `JzUI.watchLog(el)` | 给后插入的日志块补挂贴底观察 |
| `JZHeader.refresh()` / `JZHeader.fillUser(me)` | 页头重算当前导航 / 填充用户名、管理员项、退出按钮 |
| `JZPassword.open()` | 打开修改密码弹窗（管理台“自己”那行调用） |

> 不在 `web/ui`：产品专用控件（文件行 `.fs-row`、侧栏/文件面板小图标按钮 `.side-*`）只在
> `binary/agent_cli/server/webui/spa.css`；`common.js` 的 `JZ.fileRow / JZ.composer / JZ.icon / JZ.splitter`
> 是产品业务工具，组件样式仍在 `components.css`（分隔条、tabs）或 `spa.css`（文件行、小按钮）。

## 规则

1. 颜色/圆角/间距/字号/层级只写 `var(--jz-*)`；要加值先加到 `tokens.css`。旧的
   `--bg/--panel/--accent/--line...` 别名已删除（2026-12-15）。
2. 页面外部 class 用 `.jz-*`；页面内部布局特例留在各页自己的 CSS（`app.css` / `chat.css` …）。
   只属于 `agent_cli_server` 的产品控件（文件行 `.fs-row`、侧栏小按钮 `.side-*`）放
   `binary/agent_cli/server/webui/spa.css`，不要放进 `web/ui`；通用模式（tabs/分隔条）才进
   `components.css`。
3. hover 效果一律包在 `@media (hover: hover)` 里，避免触屏"粘住"。
4. 弹窗统一用原生 `<dialog>`（`JzUI.dialog()` / `JzUI.confirm()`），不要自研 div 遮罩或往
   `<style>` 注入 CSS。`body` 传字符串默认按纯文本（`textContent`）放，需要 HTML 必须显式
   `html: true`；`closable:false` 隐藏 ×，`dismissible:false` 禁掉点遮罩与 Esc。
5. JS 经典 script 加载、无构建；全局入口只有 `JzUI` / `JZHeader` / `JZPassword` / `JZ`。
6. 静态资源不带 `?v=`：server 侧 `setCacheMaxAge(0)` 走 ETag 回源，改文件刷新即生效。

## 改主题

只改 `tokens.css` 的 `:root`（主色 `--jz-accent`、底 `--jz-bg`、面板 `--jz-panel`、圆角/间距/字号），
组件与页面自动跟随。`JZSimulator/http/css/style.css` 也 `@import` 这份 tokens，会一起变。

## 加一个通用组件

1. 变量（如需）进 `tokens.css`；
2. 外观进 `components.css`（只属于 `agent_cli_server` 的产品控件放
   `binary/agent_cli/server/webui/spa.css`），hover 放 `@media (hover: hover)`；
3. 有交互的话在 `jz-ui.js` 里加小函数并挂到 `JzUI`，不要给页面元素写内联 `on*`；
4. 在 `demo.html` 加一个面板，用 375 / 768 / 1440 三个宽度看一遍。

## 验证

浏览器打开仓库里的 `web/ui/demo.html`（或部署后 `/ui/demo.html`）：

- 三个宽度下无横向滚动、无重叠；按钮/输入命中区在触屏上 ≥ `--jz-tap`(44px)；
- 弹窗：Esc / 点遮罩 / × 能关；`JzUI.confirm` 返回 boolean；`html: true` 才渲染标签；
- 控制台/群聊/管理台切一遍：页头当前项、改密弹窗、被顶号告警、toast、文件树进度条。
