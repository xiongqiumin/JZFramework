// computeruse 包 —— 类型契约（与实现解耦）。
//
// 坐标一律**物理像素**，相对整屏 / 整块虚拟桌面（= `screenshot()` 那张图的像素空间；
// 真桌面 = 屏幕物理像素，虚拟桌面 = 桌面逻辑 × 桌面 scale）。**不再是归一化 [0,1]**
// （2026-10-03 统一口径：外面那一圈 —— 抓屏 / SendInput / UIA / GetWindowRect —— 全是物理）。
// C++ 后端(JZJSComputerUseModule)只提供底层语义; 控件树与 UI 操作全在 JS 侧。
//
// ⭐ 两条铁律（见 docs/compute-use-design.md）：
//   ① 像素只在**建模期**出现 —— 建模时产出"像素 ↔ 布局映射"；运行期只按**布局路径**寻址
//      （`Locator.kind='layout'`；像素兜底只剩 color，ocr/image 已移除、yolo 未接入）。
//   ② 界面不匹配先**本地分级**（偶发 = 重试后不再复现），稳定复现才升级大模型。

/** **物理像素**矩形（相对整屏/虚拟桌面；x,y = 左上角）。 */
export interface Rect { x: number; y: number; w: number; h: number; }

/** **物理像素**点。 */
export type Point = { x: number; y: number };

/** 一个 **JZImage**（widget 包的全局类，`screenshotImage()` 给的就是它）。
 *  本包刻意**不 import** widget 的类型（自包含），只声明用得上的那几个方法；
 *  运行期由 C++ 侧按真实类型校验。 */
export interface JZImageLike {
  width(): number;
  height(): number;
  isNull(): boolean;
}

/**
 * 屏幕尺寸/缩放（`backend.screenInfo()`）—— 脚本要"屏有多大 / 缩放多少"时问它
 * （例如点在正中：`physical[0]/2`；或按逻辑尺寸换算界面比例）。
 * ⚠ 它**不是**用来做坐标换算的：对外坐标本来就是物理像素（= `screenshot()` 那张图），
 *   从图里量出来的数直接就能点。
 */
export interface ScreenInfo {
  virtual: boolean;
  /** 框架逻辑尺寸（虚拟桌面 = desktopW/H；真桌面 = 逻辑虚拟屏）。 */
  logical: [number, number];
  /** 物理像素尺寸（= 截图尺寸）。 */
  physical: [number, number];
  /** physical / logical（真桌面 = 屏的 devicePixelRatio）。 */
  scale: number;
  dpi?: number;
}

/** 鼠标按键。 */
export type MouseBtn = 'left' | 'right' | 'middle';

/**
 * 语义节点"存在性"的建模期标注（可选）：
 *   - 'must'    建模期确定存在，不存在即视为异常（默认）。
 *   - 'maybe'   可能存在，不存在时静默跳过（如可选面板）。
 *   - 'optional'存在与否都接受。
 */
export type Presence = 'must' | 'maybe' | 'optional';

/**
 * 布局路径：从窗口往下拼出来的稳定标识（如 `/main/btnOutput`）。
 * 建模期由 `dumpSemanticTree` 的 `viewId`(= `objectName()`) 生成，**运行期寻址的唯一依据**。
 */
export type LayoutPath = string;

/**
 * 定位策略：建模期决定"这个控件靠什么被找到"。
 *
 *   layout ⭐ 运行期正路：按布局路径问控件**当前**几何（不涉像素）。
 *   color  颜色块（纯 C++ 颜色查找；当前唯一可用的像素兜底）
 *   ocr / image  已移除（JZCv/OpenCV 依赖已删），保留类型仅为兼容旧脚本，恒不命中。
 *   yolo   未接入（恒不命中）。
 *
 * ⚠ 像素族只用于①建模期把像素认领到布局节点、②目标没有可访问布局时的**显式兜底**
 *   （此时模型节点带 `degraded: true`）。
 *
 * region 为可选的小搜索区域（**物理像素**）；不传则搜整屏。
 */
export type Locator =
  | { kind: 'layout'; path: LayoutPath; region?: Rect }
  | { kind: 'ocr';   text: string; region?: Rect }
  | { kind: 'image'; image: string; region?: Rect }
  | { kind: 'color'; color: string; region?: Rect; tol?: number }
  | { kind: 'yolo';  model: string; label?: string; region?: Rect };

// ————————————————————————————————————————————————
// 布局（可访问性）树 —— 建模期建映射、运行期寻址与读状态都用它
// ————————————————————————————————————————————————

/**
 * 可访问布局树节点（无障碍树形态）。
 * 自家界面 = `JZWidget::dumpSemanticTree`；外部软件 = Win32 子窗口 / UI Automation / MSAA。
 * rect 一律**物理像素**（自家语义树是逻辑坐标，由 C++ 侧按窗口缩放换算成物理后给出）。
 */
export interface LayoutNode {
  /** className 槽位："window" / "group" / "button" / "textbox" ... */
  role: string;
  /** viewId = `objectName()` —— 布局路径的稳定片段（没有就用 role）。 */
  id?: string;
  /** 可见文本（按钮/输入框/标签）。 */
  text?: string;
  /** contentDesc：人类可读名（objectName 优先）。 */
  name?: string;
  /** **物理像素**矩形（相对整屏/虚拟桌面）。 */
  rect?: Rect;
  visible?: boolean;
  enabled?: boolean;
  clickable?: boolean;
  checked?: boolean;
  /** RangeInfo（slider/progress/spinbox）。 */
  range?: { value: number; min: number; max: number };
  items?: string[];
  actions?: string[];
  children?: LayoutNode[];
}

/**
 * 页面指纹：窗口标识 + 关键节点路径集合。
 * 用来判"还在不在同一页" —— 这是"偶发 vs 真错"里 page-miss / path-drift 的分界依据。
 */
export interface PageFingerprint {
  window?: string;
  paths: LayoutPath[];
}

/** `attach()` 的结果：模型 ↔ 布局的绑定情况。 */
export interface AttachResult {
  window?: string;
  /** **当前**页面的指纹（attach 时算的；模型里记的是"期望指纹"，两者不是一回事）。 */
  fingerprint: PageFingerprint;
  /** 期望指纹与当前页面的吻合度（[0,1]；模型里没记指纹时为 1）。 */
  pageMatch: number;
  /** 模型里的节点总数。 */
  total: number;
  /** 在布局里认领成功的节点数。 */
  bound: number;
  /** 仍要靠像素的节点（退化项）。 */
  degraded: LayoutPath[];
  /** 布局里找不到的模型节点。 */
  missing: LayoutPath[];
}

/** 节点的当前状态（`read()` 的返回）—— 布局能答的就问布局，答不了才退像素。 */
export interface NodeState {
  exists: boolean;
  /** 状态来源：'layout' = 问的布局；'rect' = 只拿到几何（布局缺失时的降级）。 */
  from: 'layout' | 'rect';
  text?: string;
  checked?: boolean;
  enabled?: boolean;
  clickable?: boolean;
  range?: { value: number; min: number; max: number };
  rect?: Rect;
}

/** `expect()` 的期望条件：字符串/正则比文本；数字比 range.value；对象可逐项指定。 */
export type ExpectMatcher =
  | string
  | RegExp
  | number
  | boolean
  | {
      text?: string | RegExp;
      checked?: boolean;
      enabled?: boolean;
      exists?: boolean;
      range?: { value?: number; min?: number; max?: number };
    };

/**
 * `layoutTree()` 参数：**指定目标窗口**。
 * `title` 为空/不给 ⇒ 用"前台窗口"；给子串 ⇒ 按标题片段找。
 * ⚠ 自动化脚本常常跑在终端里（前台窗口是终端本身）⇒ 靠前台猜必错，能指定就指定。
 */
export interface LayoutTreeOptions {
  title?: string;
}

/** `sync()` 参数：等界面稳定（像素在这里只当**信号**，不参与寻址）。 */
export interface SyncOptions {
  /** 连续多少毫秒没有变化就算稳定（默认 300）。 */
  settle?: number;
  /** 最长等待（默认 10000）。 */
  timeoutMs?: number;
}

/** `launch()` 参数：启动 / 激活目标窗口（外部软件的入口）。 */
export interface LaunchOptions {
  /** 可执行文件路径（不给则只做"激活已存在的窗口"）。 */
  exe?: string;
  /**
   * 传给被启动程序的启动参数(程序里读 `process.argv`)。
   * ⚠ 虚拟桌面(容器)下按**空白**切开交给 JS 程序 —— 参数里不能带空格/不做引号转义,
   *   要带空格的参数请让程序自己从文件或环境读。
   */
  args?: string[];
  cwd?: string;
  /** 目标窗口标题（字符串=包含匹配；正则=test）。 */
  title?: string | RegExp;
  timeoutMs?: number;
}

// ————————————————————————————————————————————————
// 界面不匹配的**本地分级**（先本地判，稳定复现才升级大模型）
// ————————————————————————————————————————————————

/** 失败性质。 */
export type FailureKind =
  | 'none'          // 不是失败
  | 'transient'     // A 偶发（时序）：等一等 / 重试就好
  | 'popup'         // C 多出弹窗/对话框：本地关掉再重试
  | 'precondition'  // B 找到了但不可用（enabled/checked/range 不满足前置）
  | 'page-miss'     // D 稳定复现缺失且页面指纹变了（走错流程 / 换了界面）
  | 'path-drift'    // E 同页但节点路径变了（版本 / 布局漂移）
  | 'process-gone'  // F 窗口 / 进程消失
  | 'no-layout';    // 没有可访问布局（退化到像素，或该目标本来就没有布局）

/** 本地处置建议（模型不在场时也能执行）。 */
export type FailureAction =
  | 'retry' | 'wait' | 'dismiss-popup' | 'add-precondition'
  | 'ask-model' | 'restart' | 'abort';

/** `diagnose()` 的输入。 */
export interface DiagnoseContext {
  /** 第几次尝试（1-based）。 */
  attempt?: number;
  /** 一共允许多少次。 */
  maxAttempts?: number;
  /** 模型里记的期望指纹。 */
  fingerprint?: PageFingerprint | null;
  /** 当前布局树（拿不到就是没有布局通道）。 */
  layout?: LayoutNode | null;
  /** 出问题的路径。 */
  path?: LayoutPath;
  /** 该步骤的期望条件。 */
  expect?: ExpectMatcher;
}

/** 分级结论。 */
export interface Diagnosis {
  kind: FailureKind;
  /** 是否"偶发"（可以自动重试，不需要模型）。 */
  transient: boolean;
  action: FailureAction;
  reason: string;
  evidence: {
    path?: LayoutPath;
    /** 页面指纹对不上（跨页）。 */
    fingerprintChanged?: boolean;
    /** 布局里多出来的顶层节点（疑似弹窗）。 */
    extraPaths?: string[];
    /** 该路径在布局里不存在。 */
    missingPath?: string;
    /** 节点在布局里但不可用（enabled/checked/range 不满足）。 */
    foundButUnusable?: string;
  };
}

/** 本包抛出的错误码（`diagnose()` 靠它做本地分类）。 */
export type CuErrorCode =
  | 'not-found'      // 控件不存在
  | 'no-layout'      // 没有布局通道
  | 'expect-failed'  // 断言不满足
  | 'window-gone'    // 窗口/进程消失
  | 'send-failed'    // 动作注入失败
  | 'unsupported';   // 后端没实现该原语

// ————————————————————————————————————————————————
// 运行期修复：界面不匹配 → （只有真错才）升级大模型 → 落 override
// ————————————————————————————————————————————————

/**
 * 升级所需的最小 App 契约（结构化类型：repair.ts 不 import App 类，避免循环引用）。
 * `App` 天然满足它。
 */
export interface RepairTarget {
  diagnose(err: unknown, opts?: { attempt?: number; maxAttempts?: number;
                                 path?: LayoutPath; expect?: ExpectMatcher }): Promise<Diagnosis>;
  /** 当前布局树（升 级证据包的主体）。 */
  getLayout(): LayoutNode | null;
  /** 运行期修复覆盖层（`旧路径 → 当前路径`）—— 模型**只**改这里。 */
  override: Record<LayoutPath, LayoutPath>;
  /** 建模期记下的期望指纹（判"还在不在同一页"）。 */
  fingerprint?: PageFingerprint;
}

/** 修复用模型端点（OpenAI 兼容 chat/completions；与感知同一个后端也能用）。 */
export interface RepairModelOptions {
  /** 完整端点，如 http://host:8080/v1/chat/completions */
  url: string;
  model?: string;
  apiKey?: string;
  timeoutMs?: number;
  maxTokens?: number;
  /** 整段替换内置提示词。 */
  prompt?: string;
  extraBody?: Record<string, unknown>;
}

/** `escalate()` 的参数。 */
export interface RepairOptions extends RepairModelOptions {
  /** 出问题的路径（模型要修的就是它）。 */
  path: LayoutPath;
  /** 该步骤的期望条件（进证据包）。 */
  expect?: ExpectMatcher;
  attempt?: number;
  maxAttempts?: number;
  step?: string;
  history?: { retries?: number; lastModelAnswer?: string };
}

/** 模型给的结论（**只能从当前布局树里挑路径**，编造的一律不采纳）。 */
export interface RepairAnswer {
  kind?: string;
  action?: string;
  newPath?: string;
  reason?: string;
}

/** `escalate()` 的结果。 */
export interface RepairResult {
  diagnosis: Diagnosis;
  /** true = 本地就处理掉了（偶发/弹窗/前置），**没有叫模型**。 */
  localOnly: boolean;
  answer: RepairAnswer;
  /** newPath 是否已写进 override。 */
  applied: boolean;
  override?: { from: LayoutPath; to: LayoutPath };
  /** 实际发给模型的证据包（留档/复现用）。 */
  evidence?: string;
  raw?: string;
}

/**
 * 窗口表里的一项（`windows()` 的一项，也是 `windowState()` 的返回）。
 * ⚠ `frame` = **外框**、`client` = **客户区**，两者都是**物理像素** `[x,y,w,h]`。
 */
export interface WindowInfo {
  /** 不透明**稳定**标识（原样带回给 windowState 的 key 用；下标会随建窗/关窗变，别当 id）。 */
  handle: string;
  /** z 序下标（从下到上）。仅展示用。 */
  index: number;
  title: string;
  frame: [number, number, number, number];
  client: [number, number, number, number];
  visible: boolean;
  active: boolean;
  minimized: boolean;
  maximized: boolean;
}

/** `windowState()` 的入参（`key` 必填；其余"给哪个就改哪个"）。 */
export interface WindowStateOptions {
  /** 句柄("0x…") | 标题**片段** | 下标（字符串化；虚拟桌面还认 "#下标"）。 */
  key: string;
  /** 缺省 = 只改几何/标题。`close` 走 WM_CLOSE（应用可拒绝），**投出去就返回**。 */
  action?: 'activate' | 'minimize' | 'maximize' | 'restore' | 'close';
  /** **外框**位置（物理像素）。 */
  x?: number;
  y?: number;
  /** **客户区**尺寸（物理像素，必须 > 0；装饰差由窗口自己的 style 算，不抄常量）。 */
  w?: number;
  h?: number;
  /** 改标题。 */
  title?: string;
}

/**
 * VLM 感知后端配置（OpenAI 兼容的**多模态** chat/completions）。
 * 本包不内置地址：由调用方传（ExploreOptions.vlm）或用 setVlmConfig() 设默认值。
 */
export interface VlmOptions {
  /** 完整端点，如 http://host:8080/v1/chat/completions */
  url: string;
  model?: string;
  /** 需要则填（会发 Authorization: Bearer <apiKey>）。 */
  apiKey?: string;
  /** 单次请求超时（ms，默认 600000 —— 本机大模型很慢）。 */
  timeoutMs?: number;
  maxTokens?: number;
  /** 整段替换内置提示词。要求模型按**像素**给框（相对送出去的那张图 = 物理像素）；
   *  别再让它给 0..1 比例 —— 本包不做比例换算（见 perceive 的契约）。 */
  prompt?: string;
  /** 追加/覆盖请求体字段（如 { chat_template_kwargs: { enable_thinking: false } }）。 */
  extraBody?: Record<string, unknown>;
}

/** 感知到的单个元素（rect 已换算成**物理像素**，与 click/布局同一口径）。 */
export interface PerceptionElement {
  /** 已映射到本包词汇（button/label/edit/checkbox/...）。 */
  type: string;
  /** 控件上的可读文字；空串表示没有文字。 */
  text: string;
  rect: Rect;
  /** 感知后端给的原始说法（调试用，如 "text_field"）。 */
  rawType?: string;
}

/** 一次"看图"的结果。 */
export interface Perception {
  /** 窗口标题（从像素里读出来的；读不到为空串）。 */
  title: string;
  elements: PerceptionElement[];
  /** 后端原始回复（调试用）。 */
  raw?: string;
}

/** 人审/标注钩子：拿到感知结果 → 改（删错检/补漏检/改类型文字/调层级）→ 还回来。 */
export type PerceptionReview = (p: Perception) => Perception | Promise<Perception>;

/** 建模（探索）阶段配置。 */
export interface ExploreOptions {
  name: string;
  screenshot?: { maxDim?: number };
  anchor?: { pad?: number };
  /** 感知后端；不传则用 setVlmConfig() 设的默认值，都没有就抛错。 */
  vlm?: VlmOptions;
  /** ③ 人审/标注（可选）。不传 = 行为完全不变。 */
  review?: PerceptionReview;
  /** 布局树（建模期用它把感知元素**认领**到布局节点 ⇒ 生成像素↔布局映射）。 */
  layout?: LayoutNode | null;
}

/** 模型序列化快照（固化到磁盘的格式）。 */
export interface ModelSnapshot {
  name: string;
  nodes: unknown[];
}

export interface NodeOpts { locator?: Locator; rect?: Rect; layout?: LayoutPath; }

// ————————————————————————————————————————————————
// 底层动作后端：由运行期 JZJSComputerUseModule 注入 __jz.computeruse。
// ————————————————————————————————————————————————
export interface ComputerUseBackend {
  /**
   * 按定位策略查找，返回命中矩形；找不到返回 null。
   * ⭐ 运行期应**只出现** `kind:'layout'` —— 此时它是"按布局路径问控件当前几何"，不涉像素；
   *   像素族只剩 color（ocr/image 已移除、yolo 未接入）, 只用于建模期与退化兜底。
   */
  match(locator: Locator): Promise<Rect | null>;
  /** 在 rect 中心注入一次鼠标点击（rect 是**物理像素**）；返回是否成功。 */
  click(rect: Rect, btn?: MouseBtn): Promise<boolean>;
  /** 在**物理像素**坐标 from→to 之间拖拽。 */
  drag(from: Point, to: Point): Promise<boolean>;
  /** **敲一下**（按下 + 抬起），如 'Return' / 'Tab' / 'LWin' / 'Ctrl+A'。
   *  够用于**事件驱动**的消费者（输入框/菜单/按钮：它们在自己的 keyPress/keyRelease 里就处理完）。
   *  ⚠ 对"每个逻辑帧读一次当前按着谁"的应用（游戏循环/时间线定时器），一次敲击**不保证被看见**
   *  （两个事件可能落在同一个逻辑帧之前）—— 那种场景用 keyDown/keyUp 自己控制按住时长。 */
  key(name: string): Promise<void>;
  /** **按住**（键盘状态：按下后一直保持，直到 keyUp）。
   *  应用是按逻辑帧轮询按键的 ⇒ "按住多久"由**调用方**决定，这正是真实键盘的形状（按住就走 / 按住就打）。
   *  ⚠ 与 keyUp 成对使用；收尾时要把按下的键抬起，否则应用会一直以为键还按着（下一个脚本也继承）。
   *  两个都是**投递即返回**（不阻塞调用方的循环）。 */
  keyDown(name: string): Promise<void>;
  /** **抬起**（与 keyDown 成对）。 */
  keyUp(name: string): Promise<void>;
  /** 输入一段文本。 */
  type(text: string): Promise<void>;
  /** 等待毫秒。 */
  wait(ms: number): Promise<void>;
  /** 截图 → dataURL。尺寸 = 该后端的**物理像素**（与上面那些坐标同一空间）。 */
  screenshot(): Promise<string>;
  /** 截图 → **原始帧**（JZImage，不编码）。给"要自己处理像素"的用，省掉 dataURL 那条路的
   *  "PNG 编码 + 再解码" 两遍。要给人看 / 送模型的**图片**仍用上面那个 screenshot()；
   *  两者尺寸口径完全一致。 */
  screenshotImage(): Promise<JZImageLike>;
  /** 屏幕尺寸/缩放：把"图上的像素"换算成物理坐标的依据（见 ScreenInfo）。后端没实现时缺省。 */
  screenInfo?(): Promise<ScreenInfo>;

  /** 导出可访问布局树（可指定目标窗口）；没有目标窗口 / 没有可访问布局时返回 null。 */
  layoutTree?(opts?: LayoutTreeOptions): Promise<LayoutNode | null>;
  /** 等界面稳定：像素在实现里只当**信号**（不收敛返回 false）。缺省实现退化为 wait(settle)。 */
  waitStable?(opts?: SyncOptions): Promise<boolean>;
  /** 启动 / 激活目标窗口（外部软件入口）。 */
  launch?(opts: LaunchOptions): Promise<boolean>;

  // —— 进程操作（C++ JZComputerUse 的 startProcess / terminateProcess / focusProcess）——
  // ⚠ 三个都是 **bool**（"起来了 / 停了 / 成了前台没有"），**都不是 pid** ——
  //   C++ 侧 jsStartProcess 就返回 bool：虚拟桌面下它给不出系统 pid，这一层也**不编一个**。
  //   要跨后端稳定就**按名字**调 terminateProcess / focusProcess（pid 版在虚拟桌面下恒 false）。
  /**
   * 打开一个程序。`path` 在真桌面下是 **exe 路径**；虚拟桌面下当 **JS 文件路径**
   * （目录 = 运行根，文件名去扩展名 = 程序名）。`args` 是**一条命令行样的字符串**，
   * 按空白切成 argv（程序里读 `process.argv`）。返回**是否起来了**。
   * ⚠ **投递即返回**：窗口要自己等（`wait()` 后 `windows({title})` 查，或走 `App.launch()`）。
   */
  startProcess?(path: string, args?: string): Promise<boolean>;
  /** 停掉它：按**进程名**（带不带 .exe 都行）或**系统 pid**（number）。虚拟桌面只认名字。 */
  terminateProcess?(target: string | number): Promise<boolean>;
  /** 把它的窗口提到前台：按进程名或 pid。返回"它真是活动窗口吗"。虚拟桌面只认**虚拟进程**。 */
  focusProcess?(target: string | number): Promise<boolean>;

  // —— 窗口操作（两个后端同一套语义；坐标一律物理像素）——
  /**
   * 窗口表（**z 序：从下到上**）。`opts.title` 非空 = 按标题**片段**过滤。
   * ⚠ 虚拟桌面下拿不到时返回 **null 而不是空数组**（"没拿到" ≠ "没有窗口"）。
   */
  windows?(opts?: { title?: string }): Promise<WindowInfo[] | null>;
  /**
   * 改窗口（move / resize / activate / minimize / maximize / restore / close / 改标题）。
   * 返回**改完的那个窗口对象**；找不到窗口 / 参数不对 / action 不认识 ⇒ **null**（不假装成功）。
   */
  windowState?(opts: WindowStateOptions): Promise<WindowInfo | null>;
  /** 按标题**片段**提前台（最小化会先还原）。返回"它真是活动窗口吗"。 */
  focusWindow?(title: string): Promise<boolean>;
  /** 显示桌面（真桌面 = MinimizeAll；虚拟桌面 = 最小化桌面上所有窗口）。 */
  switchToDesktop?(): Promise<void>;

  // —— 模型固化 / 装配（JS 侧实现，序列化本树的 JSON）——
  saveModel(app: IApp, path: string): Promise<void>;
  loadModel(path: string): Promise<IApp>;
  /** ⭐ 建模入口：截图 → 感知 → (人审) → 认领布局 → 语义树。 */
  explore(opts: ExploreOptions): Promise<IApp>;
  fromPerception(tree: unknown): Promise<IApp>;
}

// ————————————————————————————————————————————————
// 语义节点接口
// ————————————————————————————————————————————————
export interface ICuNode {
  readonly id: string;
  readonly type: string;
  label: string;
  rect?: Rect;
  locator?: Locator;
  /** ⭐ 布局路径（运行期寻址依据）。没有 = 该节点只能靠像素族 locator。 */
  layout?: LayoutPath;
  /** true = 无可访问布局，显式标出的退化项。 */
  degraded?: boolean;
  presence?: Presence;
  parent?: ICuNode;
  readonly children: ICuNode[];

  activate(): Promise<void>;
  ensureActivated(): Promise<void>;
  /** 解析为屏幕真实坐标：**layout → locator → rect**（不涉像素的优先）。 */
  locate(): Promise<Rect | null>;
  exists(): Promise<boolean>;

  addTab(label: string, locator?: Locator): ITab;
  addMenu(label: string, locator?: Locator): IMenu;
  addToolbar(label: string, locator?: Locator): IToolbar;
  addGroup(label: string, locator?: Locator): IGroup;
  addWindow(label: string, locator?: Locator): IWindow;
  addCanvas(label: string, locator?: Locator): ICanvas;
  addButton(label: string, locator: Locator): IButton;
  addEdit(label: string, locator: Locator): IEdit;
  addComboBox(label: string, locator: Locator): IComboBox;
  addCheckBox(label: string, locator: Locator): ICheckBox;
  addLabel(label: string, locator?: Locator): ILabel;
  addSlider(label: string, locator: Locator): ISlider;
  addLink(label: string, locator: Locator): ILink;
}

export interface IButton extends ICuNode { readonly type: 'button'; click(btn?: MouseBtn): Promise<void>; }
export interface IMenu extends ICuNode { readonly type: 'menu'; }
export interface ITab extends ICuNode { readonly type: 'tab'; }
export interface IToolbar extends ICuNode { readonly type: 'toolbar'; }
export interface IGroup extends ICuNode { readonly type: 'group'; }
export interface IWindow extends ICuNode { readonly type: 'window'; }
export interface ILabel extends ICuNode { readonly type: 'label'; }

export interface ICanvas extends ICuNode {
  readonly type: 'canvas';
  drag(from: Point, to: Point): Promise<void>;
}

export interface IEdit extends ICuNode {
  readonly type: 'edit';
  setText(text: string): Promise<void>;
  clear(): Promise<void>;
}

export interface IComboBox extends ICuNode {
  readonly type: 'combobox';
  select(label: string): Promise<void>;
}

export interface ICheckBox extends ICuNode {
  readonly type: 'checkbox';
  toggle(): Promise<void>;
  check(): Promise<void>;
  uncheck(): Promise<void>;
}

export interface ISlider extends ICuNode {
  readonly type: 'slider';
  /** f ∈ [0,1]，按水平滑块比例定位（垂直滑块后续补）。 */
  setFraction(f: number): Promise<void>;
}

export interface ILink extends ICuNode { readonly type: 'link'; click(btn?: MouseBtn): Promise<void>; }

// 浏览器/网页元素不单独建模：优先 layout；像素兜底只剩 color。
// 这是附带能力，不需要 Browser/WebElement 这类独立控件。有可访问 DOM/可访问性树时优先 layout。
export interface IApp extends ICuNode {
  readonly type: 'app';
  /** 页面指纹（建模期记下，运行期判"还在不在同一页"）。 */
  fingerprint?: PageFingerprint;
  /** 目标窗口（`title` 片段）；空 = 用前台窗口。 */
  target?: LayoutTreeOptions;
  /** 运行期修复覆盖层（`旧路径 → 当前路径`）—— 模型只改这里。 */
  override: Record<LayoutPath, LayoutPath>;

  /** 所有节点（含自己，父先于子）。 */
  nodes(): ICuNode[];
  find(type: string, label: string): ICuNode | undefined;
  button(label: string): IButton;
  /** ⭐ 按**布局路径**取节点（取不到抛 `not-found`）。 */
  at(path: LayoutPath): ICuNode;
  has(path: LayoutPath): Promise<boolean>;

  /**
   * ⭐ 绑定布局（**不涉像素**）：拉一次布局树，把模型节点认领到布局节点上。
   * 不传 `layout` 则由后端拉（`backend.layoutTree(this.target)`）；拿不到 ⇒ 全部节点标 `degraded`。
   * `opts` 用来**指定目标窗口**，并**记住**（后续 read/diagnose 刷新布局也用它）。
   */
  attach(layout?: LayoutNode | null, opts?: LayoutTreeOptions): Promise<AttachResult>;
  /** 读节点当前状态（布局优先，布局读不到才退到几何）。 */
  read(target: LayoutPath | ICuNode): Promise<NodeState>;
  /** 断言节点当前状态；不满足抛 `expect-failed`（脚本级自检）。 */
  expect(target: LayoutPath | ICuNode, matcher: ExpectMatcher): Promise<NodeState>;
  /** 等界面稳定（像素在这里只当**信号**）。 */
  sync(opts?: SyncOptions): Promise<boolean>;
  /** 启动 / 激活目标窗口。 */
  launch(opts: LaunchOptions): Promise<boolean>;
  /** 界面不匹配的本地分级（偶发 vs 真错）；会先拉一次**当前**布局再判。 */
  diagnose(err: unknown, opts?: { attempt?: number; maxAttempts?: number; path?: LayoutPath; expect?: ExpectMatcher }): Promise<Diagnosis>;

  save(path: string): Promise<void>;
}
