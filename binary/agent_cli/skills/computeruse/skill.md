---
name: computeruse
description: 操作界面（computer use）：一个脚本 = 一个目录，放在 .jzagent/computeruser/ 下；cu_init 铺编译环境（tsconfig + js_wrapper + src/main.ts），cu_run 跑 build/main.js。建模期用像素，运行期按布局路径寻址。
---
# Compute Use（界面自动化脚本）

用于**要操作一个界面**的场合：点按钮、填表单、读状态、截一张图当证据。
纯命令行能做的事别走这里 —— 界面自动化贵，能用布局通道就别用像素。

## 两个工具

| 工具 | 干什么 | 什么时候用 |
|---|---|---|
| `cu_init` | **铺编译环境**：建目录 + `tsconfig.json` + 拷 `js_wrapper/` + 写 `src/main.ts` 骨架 + `.gitignore` | 每个新脚本目录**一次**。环境已经有了就是空操作（不覆盖你改过的东西） |
| `cu_run` | **跑**：`tsc -p tsconfig.json` → `code_runtime --entry build/main.js -- <args>`，收事件流 + 退出码 + 失败分级 | 每次要跑。**改脚本不用重新 init** —— 改 `src/main.ts` 再 `cu_run` 就行 |

**没有 `cu_ls`**：脚本清单就是 `.jzagent/computeruser/` 下的目录，你自己 `ls` 一眼就有；
每个目录里的 `meta.json` 说明它是什么、什么时候该调它。

**改脚本也不用新工具**：`modify_file` / `write_file` 直接改 `src/main.ts`，
改完 `cu_run` 立刻生效（它每次都重编译）。演进记录写进 `meta.history[]`（见下）。

## 目录形态（一个脚本 = 一个目录）

```
.jzagent/computeruser/
└── psu_power/                    ← 脚本目录（名字用小写英文 + 下划线）
    ├── meta.json                 ← 契约：是什么 / 什么时候调它 / 参数 / 期望 / 演进记录
    ├── tsconfig.json             ← cu_init 铺（别手写）
    ├── js_wrapper/               ← cu_init 拷进来的类型与运行时包（别手写）
    ├── src/
    │   └── main.ts               ← ⭐ 你写的就这一份
    ├── build/
    │   └── main.js               ← tsc 产物（cu_run 生成，**不要手写**）
    ├── psu.json                  ← 模型文件：控件树 + layout 路径 + 页面指纹（运行期只读）
    └── runs/                     ← 每次运行留证：events.ndjson / 失败截图 / 分级结论
```

- **`.ts` 与产物分开**：引擎只认 JS（quickjs 不做转译），所以必须 `src/main.ts` → `build/main.js`。
  `cu_run` 的入口就是 `build/main.js`，**目录即约定**，不用在 meta 里声明入口。
- **`psu.json`（模型文件）运行期只读**：`App.load()` + `attach()` **不会**覆盖里面的指纹，
  否则"页面变了"就永远判不出来。要更新它必须显式重跑建模（`App.explore` + `save`）。
- **`meta.history[]` = 演进记录**（append-only）：每次改脚本追加一条
  `{at, note, kind}`。下次同一处失败时，先看这里有没有"上次这么修过、没用"。
  这是 CU 版的"记忆" —— 脚本会演化，凭什么演化必须留痕。

## meta.json 长什么样

```json
{
  "name": "psu_power",
  "desc": "打开/关闭电源上位机的输出：点 btnOutput，断言 lblOutput 变 ON/OFF",
  "triggers": ["电源", "打开输出", "psu", "上电"],
  "target": { "exe": "PSU.exe", "title": "电源" },
  "model": "psu.json",
  "args": [
    { "name": "mode", "type": "string", "desc": "on | off", "default": "on" }
  ],
  "expect": [
    { "path": "/main/lblOutput", "matcher": "ON", "note": "点完之后输出指示灯是 ON" }
  ],
  "history": [
    { "at": "2026-12-30 15:20", "kind": "path-drift",
      "note": "按钮改名了: /main/btnOn -> /main/btnOutput" }
  ]
}
```

- **`desc` / `triggers`** = 模型下次怎么选中这个脚本，靠的就是它们。写得越具体越省事
  （"打开电源"比"控制设备"好；把用户可能说的**原话**放进 `triggers`）。
- **`expect`** = 每步的**后置条件**。它是"偶发 vs 真错"的判据来源，别省。
- **`args`** = `cu_run` 的额外参数（`-- <args>` 原样进 `process.argv`）。

## 脚本怎么写（`src/main.ts`）

```ts
// .jzagent/computeruser/psu_power/src/main.ts
import { App } from 'computeruse';

async function main(): Promise<void> {
  const app = await App.load('./psu.json');            // 建模产物：树 + layout 路径 + 指纹
  await app.launch({ exe: 'PSU.exe', title: '电源' });  // ① 启动 / 激活目标窗口
  await app.attach();                                  // ② 绑定布局（**不涉像素**）

  // ③ 打开电源：按布局路径寻址 → 注入
  await app.at('/main/btnOutput').click();
  await app.sync();                                    // 等界面稳定（像素在这里只当"信号"）
  // ④ 校验：读布局文本，不 OCR
  await app.expect('/main/lblOutput', 'ON');

  console.log(JSON.stringify({ ok: true, mode: 'on' }));   // 结论走 stdout，一行一条 JSON
}

main().catch((e: unknown) => {
  // ⑤ 失败**不要吞**：把错误原文打出来，分级交给宿主侧 cu_run
  //    （它拿得到 CuError.code + 当前布局树，见下面「失败怎么办」）。
  const msg = (e && (e as any).message) ? String((e as any).message) : String(e);
  console.error(msg);
  process.exitCode = 1;
});
```

要点：

- **`app.at('/main/btnOutput')`** 取节点；取不到抛 `not-found` 并**列出可用路径** —— 照着它改。
- **`app.expect(path, matcher)`** 是脚本级自检：不满足就抛 `expect-failed`。
  matcher 可以是字符串 / 正则 / `{text,checked,enabled,range}`。
  ⚠ 顶层的 `expect(node, matcher)` 是 `docs/compute-use-design.md §6` 里的**待补**名，
  现在包里**没有**这个导出 —— 用 `app.expect(...)`，别照着设计文档写。
- **`read`** 读状态（`text/checked/enabled/range`）—— **布局优先**，能问布局就不读像素。
- **`sync()`** 等界面稳定（`waitStable`：连续两帧相同并保持）。点击/按键都是"投递即返回"，
  **动作生效了没只能靠它观察**；动画/游戏这类一直变的窗口会一直不收敛（超时）。
- **`keyDown/keyUp`** 是键盘**状态**（按住多久由脚本决定）；`key(name)` 只是敲一下。
  游戏/时间线这类"按帧轮询按键"的消费者，一次敲击**不保证被看见** ⇒ 用 keyDown + keyUp。
- **`process.argv`** = `[宿主 exe, 入口模块, ...cu_run 给的 args]`（与 `node app.js a b` 同形）。
- ⚠ **`import { App } from 'computeruse'` 的具名导入取决于你编的是哪份类型**：
  `declare module 'computeruse' { export * from './index' }` 在 TS 7 (tsgo) 的
  `declare module` 里**不解析相对路径的通配再导出**（会静默不导出任何成员 ⇒ TS2614）。
  `package.py` 的 `patch_ambient_shims()` 只给**部署副本**补了显式具名再导出，仓库源码那份没补。
  ⇒ `cu_init` 拷进脚本目录的必须是 **exe 旁的部署树**（`<bin>/<CONFIG>/js_wrapper`），
  不是 `JZJSEngine/js_wrapper/`。真撞上 TS2614 就先查这一条。
  同类坑与另一条绕法（统一改用默认导入）见 `binary/js_runtime/bteserver/tsconfig.json` 头注释。
- 坐标一律**物理像素**（与截图 / SendInput / UIA 同口径）—— 从截图里量出来的数直接就能点，
  不需要先"换算"一次（`screenInfo()` 只用来查"屏多大 / 缩放多少"）。

## 底层原语速查（`__jz.computeruse.*` 的**包侧薄壳**）

C++ 侧一共 29 个绑定（`JZJSEngine/JZJSComputerUseModule.cpp`）。`computeruse` 包把它们**全部转发**了 ——
脚本里 `import { startProcess, windows } from 'computeruse'` 就能用，
**不要在脚本里写 `__jz.computeruse.windows(...)`**（那等于绕过包，换后端 / 离线测试桩时就绕不过去）。

### 进程操作

| 包导出 | 签名 / 返回 | 说明 |
|---|---|---|
| `startProcess` | `(path, args?) -> boolean` | **打开一个程序**（`startProcess('C:/Windows/System32/calc.exe')`）。⚠ 返回 **bool**（"起来了没有"），**不是 pid** —— C++ 侧就是 bool，虚拟桌面下给不出系统 pid，这一层也**不编一个**；要 pid 就直接调 `__jz.computeruse.startProcess`。`args` 拼在 path 后面（C++ 是单参绑定，两个参数会报"需要1个参数"）。⚠ **投递即返回**，窗口要自己等 |
| `terminateProcess` | `(name \| pid) -> boolean` | 停掉它。⚠ **两个后端语义不同**：真桌面按 pid（`TerminateProcess`）；虚拟桌面**只认名字**（虚拟进程没有系统 pid）⇒ 跨后端就按名字调 |
| `focusProcess` | `(name \| pid) -> boolean` | 把它的窗口提到前台。⚠ 虚拟桌面下只认**虚拟进程**（`createProcess` 建的），C++ `createWindow` 建的窗口按名字找不到 |

```ts
import { startProcess, windows, wait } from 'computeruse';

// 打开 calc 并等它的窗口出现(投递即返回 ⇒ 窗口要自己等)
const ok = await startProcess('C:/Windows/System32/calc.exe', '');
await wait(800);
const wins = await windows({ title: '计算器' });   // 标题**片段**过滤
```

### 窗口操作

| 包导出 | 签名 / 返回 | 说明 |
|---|---|---|
| `windows` | `(opts?) -> WindowInfo[] \| null` | 窗口表（**z 序：从下到上**）。`opts = { title? }`（标题**片段**过滤）。每项 = `{handle, index, title, frame:[x,y,w,h], client:[x,y,w,h], visible, active, minimized, maximized}`。`frame` = 外框、`client` = 客户区，**都是物理像素**。⚠ 虚拟桌面下拿不到时返回 **null 而不是空数组**（"没拿到" ≠ "没有窗口"）；过滤不命中给**空数组** |
| `windowState` | `(opts) -> WindowInfo \| null` | 改窗口：`{key, action?, x?, y?, w?, h?, title?}`。`key` = 句柄(`"0x…"`) / 标题片段 / 下标（字符串化；虚拟桌面还认 `"#下标"`）。`action` = `activate \| minimize \| maximize \| restore \| close`（缺省 = 只改几何/标题）。`x,y` = **外框**位置，`w,h` = **客户区**尺寸（必须 > 0）。找不到 / action 不认识 ⇒ **null**，不假装成功 |
| `focusWindow` | `(title) -> boolean` | 按标题片段提前台（最小化会先还原）。返回"它真是活动窗口吗" |
| `switchToDesktop` | `() -> void` | 显示桌面（真桌面 = `IShellDispatch4::MinimizeAll`；虚拟桌面 = 最小化桌面上所有窗口） |

`handle` 是**不透明稳定标识**（原样带回给 `windowState` 用）；`index` 会随建窗/关窗变，别拿它当 id。
⚠ `windowState({action:'close'})` 会**真把窗口从桌面上摘掉**，之后 `focusWindow` 找不到它、
布局树也空了（`diagnose` 只能判 `no-layout`）—— 要判页就别在判页之前关窗。

### 感知

| 包导出 | 说明 |
|---|---|
| `screenshot` | dataURL(PNG)，长边被压到 ≤1280 ⇒ **别拿它的像素当坐标** |
| `screenshotImage` | **1:1 原始帧**（RGBA8888，不编码）—— 要自己处理像素/送 VLM 用这个 |
| `screenInfo` | `{virtual, logical:[w,h], physical:[w,h], scale, dpi?}` —— 查"屏多大/缩放多少" |
| `match` / `matchAll` | 颜色查找（像素族**唯一**剩下的兜底；`ocr`/`image` 已移除且恒不命中，`yolo` 未接） |
| `layoutTree` | 可访问布局树（**运行期寻址的正路**），信封 `{source:'semantic'\|'uia'\|'win32', tree}` |
| `waitStable` | 等界面稳定（连续两帧相同并保持 `settleMs`） |
| `launch` | `{exe, args?, title, timeoutMs}` 启动 + 等窗口出现 + 置前 |

⇒ 这 20 个都在 `backend` 里（`index.ts` 的 `export let backend`），**离线测试桩可以整体替换**
（`setBackend()`）—— 这就是"不在脚本里写 `__jz.`"的理由：换后端时脚本一行都不用改。

## 失败怎么办（这是脚本改进的入口）

`cu_run` 失败时回包里带 `diagnose()` 的分级结论。**先看分级，再决定改不改脚本**：

| `kind` | 性质 | 处置 |
|---|---|---|
| `transient` | 偶发（界面还没渲染完 / 正在切换） | 脚本自己等 + 重试（`maxAttempts`），**不改脚本** |
| `popup` | 多出了对话框挡路 | 脚本自己关掉它再重试，**不改脚本** |
| `precondition` | 控件在但还不能用（enabled=false / 状态不符） | 脚本**缺前置步骤** → 改 `src/main.ts` 补一步 |
| `page-miss` | **走错流程或换了界面**（页面指纹对不上） | ⭐ 真错：升级大模型（带证据包），或重跑建模更新 `psu.json` |
| `path-drift` | 同一页里控件路径变了（版本/布局漂移） | ⭐ 真错：改路径 + 追加一条 `history` |
| `process-gone` | 窗口/进程消失 | 重启或中止，别"猜着往下点" |
| `no-layout` | 拿不到可访问布局（自绘/Canvas/游戏） | 该节点在模型里标 `degraded`，退到像素族兜底 |

⚠ **偶发 vs 真错 = 重试后是否稳定复现**，不靠模型拍脑袋。
⚠ 上位机会驱动**真实硬件**（电源 / 示波器 / MES）：把 error 误判成偶发而继续点 ≈ 事故，
反之只是白停一次 ⇒ **拿不准就停、留证、回到可恢复点**。

## 建模期（像素唯一出现的地方）

```ts
const app = await App.explore({ vlm: { url: '<VLM 端点>', model: '<模型名>' } });
await app.save('./psu.json');        // 固化：树 + layout 路径 + 页面指纹
```

- `explore` = 截一张**客户区**像素图 → `perceive`（VLM）给元素清单 → **认领布局** → 装配成树。
- `perceive` 给的是一棵**平铺的框表**，层级是**推断**出来的（小的挂进"能装下它的最小容器"）。
  认不到布局节点的元素显式标 `degraded` —— 运行期才允许它退到像素族 locator。
- **VLM 地址由调用方给，不内置**（脚本里 `opts.vlm` 传，或从环境变量读）。
- 人审 / 标注 UI 还没做（`review` 钩子已留，默认不传 = 行为不变）。

## 两条铁律

1. **像素只在建模期出现**。建模时产出「像素 ↔ 布局映射」，运行期只按**布局路径**寻址。
   像素可以告诉你"变了没 / 长什么样"，**不可以**告诉你"控件在哪"。
2. **界面不匹配先本地分级**（重试后还稳定复现才是真错），稳定复现才升级大模型；
   模型只写 **override**，**模型文件运行期只读** —— 否则脚本自我漂移，"可精确重复 N 次"就不成立。

## 不要做的事

- ❌ 不要手写 `tsconfig.json` / `build/` / `js_wrapper/` —— 前两个归 `cu_init` 与 `tsc`，
  `js_wrapper` 是拷进来的类型与运行时包。
- ❌ 不要在 `src/main.ts` 之外再找入口：入口固定是 `build/main.js`（由 `src/main.ts` 编出来）。
- ❌ 运行期用像素找控件（`Locator.kind='color'` 只作兜底，且节点必须显式 `degraded`）。
- ❌ 不要拿 `screenshot()` 的像素当坐标去点（它被等比压到长边 ≤1280 了）——
  要坐标就用 `layoutTree()` / `windows()` 的返回值（物理像素），或 `screenshotImage()` 拿 1:1 帧。
- ❌ 不要在运行期改写模型文件里的**指纹**（`attach()` 不会覆盖它，别自己写回去）。
- ❌ 不要 `import` 默认导出：`computeruse` 与 `widget` 一样**只有具名导出**（没有 default）。
- ❌ 不要在 TS 里写 `/c/tmp/x` 这种 bash 风味路径 —— 代码里必须写 `C:/tmp/x`
  （终端里能写 `/c/tmp/x`，那是 shell 的事）。
- ❌ 不要指望进程自己退出：打开着的套接字 / ref 着的定时器 / 在途请求都算"有事要等"。
  用完 `close()`，否则脚本跑完进程不退，`cu_run` 一直等到超时。
- ❌ 不要把"每步截图重推理"当默认做法 —— 那是主流 CU（Claude Computer Use / Operator）的路子，
  我们走的是"建模一次 → 运行期按布局回放"，只有 `page-miss` 时才回去问模型。

## 更多

- 设计全文：`docs/compute-use-design.md`（两条铁律 / 两阶段 / Locator / 校验 / 分层边界的出处）。
- 类型速查：`js_wrapper/computeruse/types/index.d.ts`（`ICuNode` / `LayoutNode` / `Diagnosis` 等）。
- 底层原语：`JZComputerUse/JZComputerUse.h`（`click/key/type/screenshot/layoutTree/waitStable/launch/
  windows/windowState/matchColorEx`）；JS 侧就是 `__jz.computeruse.*`。
- 两个后端**同一套语义**：真桌面 = 抓屏 + EnumWindows + SendInput；
  虚拟桌面（`JZVirtualDevice`）= 合成帧 + 桌面窗口表 + 投递注入。
  ⇒ **虚拟桌面里跑通的脚本，要能在真机复验**。
- ⚠ 唯一一处**两个后端语义不同**的：`terminateProcess` / `focusProcess` 的 **pid 版**
  在虚拟桌面下恒 false（虚拟进程没有系统 pid）⇒ 要跨后端就**按名字**调。