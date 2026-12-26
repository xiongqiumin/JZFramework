/* ===========================================================================
   JZAgent 网页控制台 —— server(管理台) 与 agent_cli(自带 http) 共用这一份。

   两边后端都说 A2A v1.0, 所以前端只有一套数据形状:
     Task{ id, contextId, status{state,message,timestamp}, artifacts[], history[], metadata{} }
   页面:
     /            Agent 列表(只有 server 有; cli 的 / 直接是对话页)
     /agent?id=   单个 agent 的对话 + 任务日志(两边都有)
     全部任务记录已移到管理后台「任务记录」页。

   约定:
     - 管理台的"任务日志"列 origin=user/chat(人下发的, 群聊派活也算); agent 内部派活不算一条用户任务。
     - 鉴权: 账号体系, 身份是登录接口下发的 HttpOnly cookie(浏览器每请求自动带)。
       401 一律跳 /login; 403(不是管理员)跳 /chat。这里不碰 token。
   ========================================================================== */

// 视图脚本: 元素查询限定在本视图片段内(spa.js 在加载脚本前设 window.__JZ_VIEW__)。
// 视图 keep-alive 时 #thread/#tabs 等 id 会同时存在多份(群聊/管理台), 全局 getElementById
// 永远返回文档里第一个, 会操作到别的视图的 DOM。
const VIEW = window.__JZ_VIEW__ || document;
const $ = function (id) {
  const el = VIEW.querySelector('#' + id);
  return el || document['getElementById'](id);
};

const PAGE = document.body.dataset.page || 'agent';
const api = (p) => '/api/' + p;
const QS = new URLSearchParams(location.search);
// URL 里的这个哨兵表示"当前是新建任务态", 刷新/窗口隐藏恢复都不能被历史任务顶掉。
const NEW_TASK_MARK = '__new__';
// 手机壳 mobile.html 带 .is-mobile; 桌面 index.html 不带。
// 手机分支只加行为, 数据与渲染函数仍是同一套。
const IS_MOBILE = document.body.classList.contains('is-mobile');
// 与群聊页共用的输入控件(common.js::JZ.composer)
let COMPOSER = null;
// 手机导航: L1 主机页 → L2 工作区(会话 | 文件 | 历史 | 代码预览)
const MOBILE = { screen: 'hosts', view: 'chat', agentId: '', dir: '' };

const S = {
  SUBMITTED: 'TASK_STATE_SUBMITTED',
  WORKING: 'TASK_STATE_WORKING',
  COMPLETED: 'TASK_STATE_COMPLETED',
  FAILED: 'TASK_STATE_FAILED',
  CANCELED: 'TASK_STATE_CANCELED',
  REJECTED: 'TASK_STATE_REJECTED',
  INPUT_REQUIRED: 'TASK_STATE_INPUT_REQUIRED',
  AUTH_REQUIRED: 'TASK_STATE_AUTH_REQUIRED',
  UNSPECIFIED: 'TASK_STATE_UNSPECIFIED'
};
const STATE_LABEL = {
  TASK_STATE_SUBMITTED: '排队中', TASK_STATE_WORKING: '执行中',
  TASK_STATE_COMPLETED: '已完成', TASK_STATE_FAILED: '失败',
  TASK_STATE_CANCELED: '已取消', TASK_STATE_REJECTED: '已拒绝',
  TASK_STATE_INPUT_REQUIRED: '需要补充输入', TASK_STATE_AUTH_REQUIRED: '需要认证',
  TASK_STATE_UNSPECIFIED: '结果未知'
};
const BADGE = {
  TASK_STATE_SUBMITTED: 'jz-badge--info', TASK_STATE_WORKING: 'jz-badge--info',
  TASK_STATE_COMPLETED: 'jz-badge--ok', TASK_STATE_FAILED: 'jz-badge--fail',
  TASK_STATE_CANCELED: 'jz-badge--warn', TASK_STATE_REJECTED: 'jz-badge--warn',
  TASK_STATE_INPUT_REQUIRED: 'jz-badge--warn', TASK_STATE_AUTH_REQUIRED: 'jz-badge--warn',
  TASK_STATE_UNSPECIFIED: 'jz-badge--warn'
};
const WORKING = [S.SUBMITTED, S.WORKING, S.INPUT_REQUIRED, S.AUTH_REQUIRED];

/* ---------------- 基础工具 ---------------- */

/* Goal 设置(设置弹窗): 不保存任何"上次填了什么" —— 目标和最大迭代次数都不落盘
   (本地 localStorage 也记、服务端用户设置也不记), 每次打开弹窗都是干净的默认值。
   真正执行在下发任务时带 verifyMode=llm; 迭代次数只能填一次用一次。
   老版本曾把这俩存进 localStorage / 用户设置, 打开弹窗时会顺手清掉(见 purgeGoalSaved)。 */
const GOAL_MAX_DEFAULT = 10;
const GOAL_LS_KEY_OLD = 'jz.http.goal';           // 老版本本机键, 只用于清理
const GOAL_MAX_LS_KEY_OLD = 'jz.http.goalMaxIter'; // 同上
const GOAL_SETTING_OLD = 'goal';                   // 老版本服务端用户设置 key, 只用于清理
const GOAL_MAX_SETTING_OLD = 'goalMaxIter';        // 同上
function lsGet(k) { try { return localStorage.getItem(k) || ''; } catch (e) { return ''; } }
function lsSet(k, v) { try { if (v) localStorage.setItem(k, v); else localStorage.removeItem(k); } catch (e) {} }
/* 会话级状态(工作目录 / 续聊 contextId): 页面打开时从 localStorage 读一次到内存,
   之后只认内存 —— 同源多标签页共享 localStorage, 若每次现读会把"切项目/换会话"
   串到别的标签页。写时仍落盘, 供下次重新打开页面时回填。 */
const WD_MEM = Object.create(null);       // agentId -> 工作目录
const CTX_MEM = Object.create(null);      // agentId -> 续聊 contextId
// 当前聊天框选的模型(纯内存态, 不落盘): 空 = 跟随 agent 配置默认。
// 初始为空; 切到老任务时自动换成该任务之前用的模型; 点「新建任务」沿用当前选择。
let MODEL_MEM = '';
function memGet(map, key, lsKey) {
  if (!(key in map)) map[key] = lsGet(lsKey);
  return map[key];
}
function memSet(map, key, lsKey, v) {
  map[key] = v || '';
  lsSet(lsKey, v || '');
}
function workdirMem(agentId) { return memGet(WD_MEM, agentId, 'jz.workdir.' + agentId); }
function workdirMemSet(agentId, v) { memSet(WD_MEM, agentId, 'jz.workdir.' + agentId, v); }
function ctxMem(agentId) { return memGet(CTX_MEM, agentId, 'jz.ctx.' + agentId); }
function ctxMemSet(agentId, v) { memSet(CTX_MEM, agentId, 'jz.ctx.' + agentId, v); }

/* 用户设置: server 只存通用 JSON, 具体字段由前端解释(如 recentDirs) */
const USER_SETTINGS = { loaded: false, data: {} };
async function loadUserSettings(force) {
  if (USER_SETTINGS.loaded && !force) return USER_SETTINGS.data;
  try {
    const j = await JZ.api('/api/user/settings');
    USER_SETTINGS.data = (j && j.settings && typeof j.settings === 'object') ? j.settings : {};
    USER_SETTINGS.loaded = true;
  } catch (e) {
    if (!USER_SETTINGS.loaded) USER_SETTINGS.data = {};
  }
  return USER_SETTINGS.data;
}
async function saveUserSetting(key, value, remove) {
  const body = remove ? { key: key, delete: true } : { key: key, value: value };
  const j = await JZ.api('/api/user/settings', { method: 'POST', body: body });
  if (j && j.settings && typeof j.settings === 'object') USER_SETTINGS.data = j.settings;
  return j;
}

/* 鉴权被拒统一入口: 返回 true 表示"已经处理过了", 调用方别再报网络错。
   身份就是登录接口下发的 HttpOnly cookie(浏览器每请求自动带), 前端不碰 token。 */
function authDenied(status) {
  // 401: 交给公共处置 —— 被顶号/改密弹「账号已在别处登录」遮罩, 从没登录过才直达登录页
  if (status === 401) {
    if (window.JZ) JZ.authFail(); else location.replace('/login');
    return true;
  }
  if (status === 403) { location.replace('/chat'); return true; }   // 不是管理员: 普通用户只有群聊
  return false;
}

function showFatal(text) {
  const el = $('msg');
  if (el) el.textContent = text;
  if (window.console) console.error(text);
}
window.addEventListener('error', (e) => showFatal('JS 错误: ' + (e.message || e.error)));
window.addEventListener('unhandledrejection', (e) => {
  const r = e.reason;
  showFatal('JS 异常: ' + ((r && r.message) ? r.message : r));
});

function esc(s) {
  return String(s == null ? '' : s).replace(/[&<>"]/g,
    c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));
}
/* 回复/思考的标准 Markdown 渲染: 复用 common.js 的 markdown-it 引擎(CommonMark+GFM),
   代码块用 jz-log class 保持既有配色, KaTeX 数学 trust:false。工具输出不走这里。 */
function richHtml(s) {
  return JZ.mdHtml(s, 'jz-log');
}
function fmtTime(ms) {
  if (!ms) return '-';
  const d = new Date(Number(ms));
  const p = (n) => String(n).padStart(2, '0');
  return `${p(d.getMonth() + 1)}-${p(d.getDate())} ${p(d.getHours())}:${p(d.getMinutes())}:${p(d.getSeconds())}`;
}
function shortTime(ms) {
  if (!ms) return '';
  const d = new Date(Number(ms)), now = new Date();
  const p = (n) => String(n).padStart(2, '0');
  const hm = p(d.getHours()) + ':' + p(d.getMinutes());
  return d.toDateString() === now.toDateString() ? hm : p(d.getMonth() + 1) + '-' + p(d.getDate()) + ' ' + hm;
}

/* ---- Task 访问器: 只走 A2A 形状 ---- */
const meta = (t) => (t && t.metadata) || {};
const stateOf = (t) => (t && t.status && t.status.state) || S.UNSPECIFIED;
const stateText = (t) => STATE_LABEL[stateOf(t)] || stateOf(t);
const isRunning = (t) => WORKING.indexOf(stateOf(t)) >= 0;
const isTerminal = (t) => !!t && !isRunning(t);
const taskId = (t) => (t && t.id) || '';
const taskAgent = (t) => meta(t).agentId || '';
const taskPrompt = (t) => meta(t).prompt || '';
/* 详情与预览不再区分: 列表和详情都回末尾 200 条事件 + eventsOffset(更早条数),
   上拉到顶自动再翻 100 条, 直接 prepend 进同一份 events 数组。
   顶部按剩余条数占位(占位高度随剩余条数缩小), 让上拉有滚动空间且滚动锚点稳。 */
const OLDER_PAGE = 100;             // 每次上拉额外加载的条数
const PLACEHOLDER_PER_EVENT = 48;   // 每条未加载事件占位的估算高度(px)
const OLDER_LOADING = {};           // taskId -> true: 正在加载更早一页
/* 工具块的输出文本: key(任务:序号) -> result。只给"复制"按钮用,
   每次都随内容重画, 所以直接当临时表使唤 —— 不要把长文本塞进 data-* 属性。 */
let TOOL_OUT = {};
const taskEvents = (t) => ((meta(t) || {}).events || []).filter(e => e && e.type !== 'system_prompt');
const taskById = (id) => (AG.tasks || []).filter(t => taskId(t) === id)[0] || null;
/* 列表项标题用会话第一条用户指令: metadata.prompt 在续说时会被覆盖成最后一句。
   history[0] 列表接口就带; events 只作旧数据兜底(列表只回最近 30 条)。 */
function taskListPrompt(t) {
  // 服务端给的首句(续说不会被覆盖); 老数据没这个字段才退回 history/events。
  const first = (meta(t) || {}).firstPrompt;
  if (first) return String(first).trim();
  const history = (t && t.history) || [];
  for (const m of history) {
    if (!m || (m.role !== 'ROLE_USER' && m.role !== 'user')) continue;
    const text = String(partText(m.parts) || '').trim();
    if (text) return text;
  }
  for (const e of taskEvents(t)) {
    if (!e || e.type !== 'user_msg') continue;
    const text = String(stepText(e) || '').trim();
    if (text) return text;
  }
  return taskPrompt(t);
}
/* 还有多少条更早的事件没加载(0 = 到头了) */
function olderLeft(t) { return Number((meta(t) || {}).eventsOffset) || 0; }
const taskOrigin = (t) => meta(t).origin || 'user';
const taskRounds = (t) => meta(t).rounds || 0;
function taskCost(t) {
  const m = meta(t);
  if (m.costMs > 0) return (m.costMs / 1000).toFixed(1) + 's';
  if (isRunning(t) && m.startMs) return Math.max(0, (Date.now() - m.startMs) / 1000).toFixed(0) + 's';
  return '-';
}
/* 本次提交的耗时: 从最后一个 user_msg 到任务结束。
   一条任务可以被"接着说"续很多轮, 卡片上显示累计 costMs 会越滚越大, 看着像这次跑了 86s。 */
function taskCostLast(t) {
  const m = meta(t);
  const evs = taskEvents(t) || [];
  let start = 0;
  for (let i = evs.length - 1; i >= 0; i--) {
    if (evs[i] && evs[i].type === 'user_msg') { start = Number(evs[i].at) || 0; break; }
  }
  if (start && m.endMs && m.endMs >= start) return ((m.endMs - start) / 1000).toFixed(1) + 's';
  return taskCost(t);            // 老记录没有 user_msg 事件: 退回总耗时
}
/* 任务结束回包里的 token 用量: 只算"最后一次提交"(最后一条 user_msg 之后)。
   优先读 server 算好的 metadata.usage_turn —— 它基于全量事件，不受网页事件分页影响。
   老记录没有 usage_turn 时退回前端计算: task_end.usage + 最后一条 user_msg 之后的
   context_compress 事件；再老、连 user_msg 都没有的记录则累加全部压缩事件。
   老任务没有 usage 字段 -> 返回空串, 不显示占位。 */
function taskUsage(t) {
  const mt = meta(t) || {};
  const u = mt.usage || {};
  const num = k => Number(u[k]) || 0;
  // 服务端已算好本次提交用量: 不依赖网页事件页里有没有 user_msg / context_compress。
  if (mt.usage_turn && typeof mt.usage_turn === 'object') {
    const turn = mt.usage_turn;
    const tn = k => Number(turn[k]) || 0;
    return { prompt: tn('prompt_tokens'),
             completion: tn('completion_tokens'),
             total: tn('total_tokens'),
             cached: tn('cached_tokens'),
             context: num('context_tokens') };
  }
  const parseEv = v => {
    if (typeof v !== 'string') return v;
    try { return JSON.parse(v); } catch (e) { return null; }
  };
  const evs = taskEvents(t) || [];
  // 事件按时间顺序；最后一次 user_msg 是本次提交的起点。老记录没有 user_msg 时
  // 保持原行为(累加全部压缩事件)，至少不会少算。
  let lastUser = -1;
  for (let i = 0; i < evs.length; i++) {
    const e = parseEv(evs[i]);
    if (e && e.type === 'user_msg') lastUser = i;
  }
  const compressed = k => evs.reduce((sum, raw, i) => {
    if (lastUser >= 0 && i <= lastUser) return sum;
    const e = parseEv(raw);
    if (!e || e.type !== 'context_compress') return sum;
    const d = parseEv(e.data) || {};
    return sum + (Number(d[k]) || 0);
  }, 0);
  return { prompt: num('prompt_tokens') + compressed('prompt_tokens'),
           completion: num('completion_tokens') + compressed('completion_tokens'),
           total: num('total_tokens') + compressed('total_tokens'),
           cached: num('cached_tokens') + compressed('cached_tokens'),
           context: num('context_tokens') };   // 最后一轮实际上下文(windowTokens), 与本次消耗不同口径
}
function fmtCount(n) {
  if (n >= 1000000) return (n / 1000000).toFixed(1) + 'M';
  if (n >= 10000) return (n / 1000).toFixed(1) + 'k';
  return String(n);
}
function taskUsageText(t) {
  const u = taskUsage(t);
  const total = u.total || u.prompt + u.completion;
  if (!total) return '';
  const hit = u.prompt > 0 ? Math.round(u.cached * 100 / u.prompt) : 0;
  return fmtCount(total) + ' tok · 缓存 ' + hit + '%';
}
function taskUsageTip(t) {
  const u = taskUsage(t);
  const total = u.total || u.prompt + u.completion;
  if (!total) return '';
  const win = taskContextWindow(t);
  return '本次输入 ' + u.prompt + ' / 输出 ' + u.completion + ' / 缓存命中 ' + u.cached
    + ' tok（命中率 = 缓存命中 / 输入）'
    + (u.context ? ' · 上下文 ' + fmtCount(u.context) + (win ? ' / ' + fmtCount(win) : '') : '');
}
/* 这条任务用的模型: 结果里带 modelName 就用它, 否则退回当前选择/默认模型。 */
function taskModel(t) {
  return (meta(t) || {}).modelName || selectedModel() || (AG.info && AG.info.modelName) || '';
}
function taskContextWindow(t) { return modelContextWindow(taskModel(t)); }
function taskRingTip(t) {
  const u = taskUsage(t);
  const win = taskContextWindow(t);
  const ctx = u.context || 0;
  if (!win) return '当前上下文 ' + fmtCount(ctx) + ' / 最大值 未配置';
  return '当前上下文 ' + fmtCount(ctx) + ' / 最大值 ' + fmtCount(win)
    + '（' + Math.round(ctx * 100 / win) + '%）';
}
/* 上下文占用圈: 只在任务完成后画, 灰底 + 主色进度; 悬停给"当前上下文 / 最大值 / 百分比"。 */
function taskContextRing(t) {
  if (isRunning(t)) return '';
  const u = taskUsage(t);
  const win = taskContextWindow(t);
  const ctx = u.context || 0;
  const pct = win > 0 ? Math.min(100, Math.round(ctx * 100 / win)) : 0;
  const tips = [taskRingTip(t), taskUsageTip(t)].filter(Boolean);
  return '<span class="ctx-ring" style="--ctx-pct:' + pct + '" title="'
    + esc(tips.join('\n')) + '"></span>';
}
/* 卡片底部那行只留耗时/验证轮次; token 与缓存挪到上下文圈的悬停提示里。
   - rounds 是**验证循环**的轮次(verify_rounds), 不是对话轮数: 不配验证脚本恒为 0,
     配了也要失败重试才涨 —— 写个 "0 轮" 等于占位, 还容易被当成"我说了几次话";
     涨起来了才值得说, 所以只在 >0 时显示成 "验证 N 轮"(说明模型返工了几次)。
   - 耗时只在结束后给, 执行中数字一直往上跳, 既不准也没参考价值。 */
function taskMetaText(t) {
  const out = [];
  const r = taskRounds(t);
  if (r > 0) out.push('验证 ' + r + ' 轮');
  const c = isRunning(t) ? '' : taskCostLast(t);
  if (c && c !== '-') out.push(c);
  return out.join(' · ');
}
function partText(parts) { return (parts || []).map(p => p.text || '').join('\n'); }
function statusMessage(t) {
  const m = t && t.status && t.status.message;
  return m ? partText(m.parts) : '';
}
function artifactOf(t, id) {
  return ((t && t.artifacts) || []).filter(a => a && a.artifactId === id);
}
/* 只取"agent 回复"; 验证输出是另一条 artifact, 收在过程里看 */
function replyText(t) {
  return ((t && t.artifacts) || [])
    .filter(a => a && a.artifactId !== 'verify')
    .map(a => partText(a.parts)).filter(Boolean).join('\n');
}
function verifyText(t) {
  return artifactOf(t, 'verify').map(a => partText(a.parts)).filter(Boolean).join('\n');
}
function badge(t) {
  return `<span class="jz-badge ${BADGE[stateOf(t)] || ''}">${esc(stateText(t))}</span>`;
}

/* ---------------- HTTP ---------------- */
/* ---- 连接状态: 断了要在页面上说一声, 别让"发送"一直转圈 ---- */
/* ⚠ 别见到一次失败就报断线: SSE 在任务结束时会正常关流(EventSource 自己重连),
   轮询偶尔也会超时一次。规则: 连续 2 次失败才算断; 恢复时静默收起提示条。 */
const CONN = { lost: false, reason: '', since: 0, fails: 0 };
function setConn(ok, reason) {
  const bar = $('connBar');
  if (ok) {
    CONN.fails = 0;
    if (!CONN.lost) return;
    CONN.lost = false; CONN.reason = '';
    if (bar) bar.classList.add('hidden');
    return;
  }
  const why = reason || '网络中断';
  // 浏览器 offline 事件是权威的, 一次就算断; 其它(请求失败/超时)要连续 2 次。
  // 注意: 本地连接(127.0.0.1)没有"网络抖动", 超时只可能是服务端处理慢 ——
  // 别把阈值调大来掩盖它, 该看服务端日志(slow 行)。
  CONN.fails = (why === '浏览器已离线') ? 2 : CONN.fails + 1;
  if (CONN.fails < 2) return;
  if (CONN.lost && CONN.reason === why) return;   // 同一个原因不重复刷
  CONN.lost = true; CONN.reason = why; CONN.since = Date.now();
  if (!bar) return;
  const t = $('connText');
  if (t) t.textContent = '连接断开：' + why + '（' + hhmm(CONN.since) + '）· 正在自动重连…';
  bar.classList.remove('hidden');
}
/* 带超时的 fetch: 拿不到响应就 abort, 别让调用方永远等(默认 10s / POST 15s) */
async function fetchT(url, opts, timeoutMs) {
  const ctl = (typeof AbortController !== 'undefined') ? new AbortController() : null;
  const timer = ctl ? setTimeout(() => ctl.abort(), timeoutMs || 10000) : 0;
  try {
    return await fetch(url, ctl ? Object.assign({}, opts || {}, { signal: ctl.signal }) : opts);
  } finally {
    clearTimeout(timer);
  }
}
function netReason(e) {
  if (!e) return '网络中断';
  if (e.name === 'AbortError') return '请求超时';
  return '网络不可达';
}
async function getJson(url) {
  let r;
  try { r = await fetchT(url, null, 10000); }
  catch (e) {
    // 超时不等于断线: 本地连接没有抖动, 超时只说明服务端这一刻忙。
    // 真正的连接状态交给 SSE 下行判断(见 openEvents 的 EVT_LAST)。
    if (!e || e.name !== 'AbortError') setConn(false, netReason(e));
    throw e;
  }
  setConn(true);
  if (!r.ok)
  {
    const j = await r.json().catch(() => ({}));
    if (!authDenied(r.status, j)) {
      // 带上服务端的 error 文案: 只抛 "HTTP 404" 的话, 现场分不清是
      // "接口不存在" 还是 "目录/任务不存在", 更看不到缺的是哪个路径。
      // 兼容老接口回的裸字符串(服务端现在已统一成 {"error": ...})。
      const msg = (j && j.error) ? j.error : (typeof j === 'string' ? j : '');
      throw new Error(msg ? (msg + '（HTTP ' + r.status + '）') : ('HTTP ' + r.status));
    }
    throw new Error(j.error || '需要 token');
  }
  return r.json();
}
/* 复制到剪贴板: 优先 Clipboard API(仅安全上下文有), 否则退回隐藏 textarea + execCommand。
   返回 Promise<bool> —— 调用方据此决定提示"已复制"还是失败, 不要吞掉。 */
async function copyText(s) {
  if (!s) return false;
  try {
    if (navigator.clipboard && navigator.clipboard.writeText) {
      await navigator.clipboard.writeText(s);
      return true;
    }
  } catch (e) { /* 权限被拒/非安全上下文: 走降级 */ }
  try {
    const ta = document.createElement('textarea');
    ta.value = s;
    ta.setAttribute('readonly', '');
    ta.style.position = 'fixed';
    ta.style.top = '-1000px';
    ta.style.opacity = '0';
    document.body.appendChild(ta);
    ta.select();
    ta.setSelectionRange(0, s.length);
    const ok = document.execCommand('copy');
    document.body.removeChild(ta);
    return !!ok;
  } catch (e) {
    return false;
  }
}
async function postJson(url, body, timeoutMs) {
  let r;
  try {
    r = await fetchT(url, {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body || {})
    }, timeoutMs || 15000);
  } catch (e) {
    if (!e || e.name !== 'AbortError') setConn(false, netReason(e));   // 超时不算断线
    throw e;
  }
  setConn(true);
  const j = await r.json().catch(() => ({}));
  if (!r.ok) authDenied(r.status, j);
  return { ok: r.ok, json: j };
}
async function sendMessage({ agentId, prompt, contextId, taskId, rootDir, images, media, modelName, verifyMode, maxVerifyRounds }) {
  const body = {
    agentId,
    message: { role: 'ROLE_USER', parts: [{ text: prompt }] },
    returnImmediately: true
  };
  // 图片附件(多模态): data URL 数组, 后端 JZAgentCli::extractImages 直接认这个字段
  if (images && images.length) body.images = images;
  // 附件: 只带路径(文件已传到公共空间), 后端写进 prompt 让 agent 自己去取
  if (media && media.length) body.media = media;
  // 模型选择: 空 = 用 agent 配置里的默认模型; cli/hub 按这一条任务生效
  if (modelName) body.modelName = modelName;
  // Goal: 复用 cli 的 verify(LLM sub-agent 模式) 做验收循环; 最大迭代次数 = maxVerifyRounds
  if (verifyMode) body.verifyMode = verifyMode;
  if (maxVerifyRounds) body.maxVerifyRounds = maxVerifyRounds;
  if (contextId) body.contextId = contextId;
  // 工作目录(网页上切换): 服务端记成这条任务的 project, cli 按它挑执行环境
  if (rootDir) { body.rootDir = rootDir; body.project = rootDir; }
  // 「接着说」: 复用这条任务的 taskId, 后端把这一轮追加进同一条记录
  if (taskId) body.taskId = taskId;
  const r = await postJson(api('tasks'), body);
  if (!r.ok) return { ok: false, error: r.json.error || '下发失败' };
  return { ok: true, id: r.json.id, contextId: r.json.contextId };
}
async function cancelTask(id) {
  const r = await postJson(api('tasks/cancel?id=' + encodeURIComponent(id)), {});
  return r.ok ? { ok: true, task: r.json }
              : { ok: false, error: r.json.error || '取消失败' };
}
/* 删历史记录: 在跑的会先取消再删(后端负责取消)。
   silent=true 用于批量场景(确认框由调用方先弹)。 */
async function deleteTaskRecords(ids, opts) {
  ids = (ids || []).filter(Boolean);
  if (!ids.length) return { ok: true, removed: 0 };
  if (!(opts && opts.silent)) {
    const running = !!(opts && opts.running);
    const head = running ? '任务还在执行，删除会先取消它。' : '';
    const text = ids.length === 1
      ? head + '删除这条任务记录？对话与执行过程都会从历史里消失，不可恢复。'
      : head + `删除这 ${ids.length} 条任务记录？不可恢复。`;
    const yes = window.JzUI
      ? await JzUI.confirm(text, { danger: true, title: '删除任务记录', okText: '删除' })
      : window.confirm(text);
    if (!yes) return { ok: false, cancelled: true };
  }
  const r = await postJson(api('tasks/delete'), { ids });
  if (!r.ok) return { ok: false, error: r.json.error || 'HTTP 删除失败' };
  return { ok: true, removed: r.json.removed || 0, skipped: r.json.skipped || [] };
}
/* 删完把本地列表同步掉: 该任务是被选中的话, 退回欢迎页 */
function dropTasks(ids) {
  const gone = {};
  ids.forEach(id => {
    gone[id] = 1;
    delete OLDER_LOADING[id];
    delete AG.detailLoaded[id];
    delete AG.renderedSeq[id];
  });
  AG.tasks = AG.tasks.filter(t => !gone[taskId(t)]);
  if (gone[AG.sel]) { AG.sel = ''; AG.sig = ''; syncTaskUrl(NEW_TASK_MARK); }
  renderSide(); renderHead(); renderTask(true, 'top'); renderSendQueue();
  if ($('fPrompt')) syncComposer();   // 删的正是那条在跑的: 输入框要立刻解锁
}

/* ============================ /  Agent 列表 ============================ */

function agentRow(a) {
  const online = a.online !== false;
  const builtin = !!a.builtin;
  const state = !online ? '<span class="jz-badge">离线</span>'
    : (a.busy ? '<span class="jz-badge jz-badge--info">执行中</span>'
              : '<span class="jz-badge jz-badge--ok">空闲</span>');
  const tail = !online
    ? `最后在线 ${fmtTime(a.lastSeen)}`
    : (a.taskId ? esc(a.taskId) : (a.lastEventType ? esc(a.lastEventType) : '—'));
  return `<a class="conn${online ? '' : ' conn--off'}" href="?id=${encodeURIComponent(a.agentId)}">
    <span class="conn__mono">${esc((a.agentId || '?').slice(0, 2).toUpperCase())}</span>
    <span class="conn__main">
      <span class="conn__id">${esc(a.agentId)}
        ${builtin ? '<span class="jz-badge">本机</span>' : ''}</span>
      <span class="conn__sub">${esc(a.name || '')}${a.modelName ? ' · ' + esc(a.modelName) : ''}</span>
      <span class="conn__path">${esc(a.rootDir || '')}</span>
    </span>
    <span class="conn__side">${state}<span class="conn__task">${tail}</span></span>
  </a>`;
}

async function loadAgentsPage() {
  const metaEl = $('meta');
  let s;
  try { s = await getJson(api('status')); }
  catch (e) { metaEl.textContent = '请求失败: ' + e; return; }

  const all = s.known || s.online || [];
  const selfs = all.filter(a => a.builtin);
  const clis = all.filter(a => !a.builtin);
  const online = clis.filter(a => a.online !== false).length;

  metaEl.textContent = (s.hub && s.hub.listening ? '控制面监听 ' + s.hub.port : '控制面关闭')
    + ' · 在线 ' + online + ' 台';

  // 逐项判空: 页面模板可能和脚本不是同一版(浏览器缓存/半更新), 别整页崩在这
  const selfHead = $('selfHead');
  if (selfHead) selfHead.classList.toggle('hidden', !selfs.length);
  const selfList = $('selfList');
  if (selfList) selfList.innerHTML = selfs.map(agentRow).join('');
  const cliList = $('cliList');
  if (cliList) cliList.innerHTML = clis.length
    ? clis.map(agentRow).join('')
    : `<div class="conn conn--empty">还没有 agent cli 连过。<br>
       在 server 配置的 <code>agents[]</code> 里启用一台, 或让 cli 配置
       <code>server.host</code> / <code>server.port</code> 指到本机 hub。</div>`;
}

/* ============================ /agent  对话 ============================ */

// 截断内容: <=128KiB 滚到可见就按 seq 自动回拉; 更大的保留"点击确认"。
const AUTO_LOAD_MAX = 128 * 1024;
// 服务端 SSE 的 full_bytes 是预览对象的字节数; hub 截断时原始大小在 data.bytes,
// 两种都要认, 否则大内容会被误判成小块自动拉。
const eventFullBytes = (d) => (d && (d.bytes || d.full_bytes)) || 0;
const FULL_LOAD_TRIED = new Set();   // taskId:seq, 自动回拉只试一次, 失败留给手点

const AG = {
  id: '', kind: '', info: null, card: null, sel: '',
  tasks: [], tasksLoading: true, es: null, watchId: '', sig: null, openMap: {},
  detailLoaded: {},   // taskId -> true/'loading'/false: 聊天区是否已拿到详情事件页
  renderedSeq: {},    // taskId -> 已渲染到的最大 eventSeq
  // 正在生成的那一段(thinking/reply)的实时文本: 服务端把逐 token 的分片攒成一整段才落事件,
  // 期间靠 SSE 帧里的 chunk 拼出来显示(见 task 帧处理 + groupEvents 末尾)。
  // ⚠ 它只表示"当前这一段尾巴": 后面来了工具调用/另一类文本, 这一段必须封存进事件表
  //   (见 sealLiveText), 否则会被一直吊在对话末尾 —— 就是"工具在前、文本在后"。
  liveText: {},       // taskId -> { kind: 'thinking'|'reply', text }
  busy: false, termTimer: 0, liveTimer: 0,
  ctx: '',           // 当前要接续的会话 id(选中历史任务时从它身上取; '' = 新会话)
  newTask: QS.get('task') === NEW_TASK_MARK  // 当前停留在"新建任务"态
};

const STEP_LABEL = {
  thinking: '思考', reply: '输出', tool_call: '工具', tool_result: '返回',
  verify: '验证', retry: '重试', error: '错误', canceled: '取消', terminal_cleanup: '终端'
};
function dotClass(t) {
  const s = stateOf(t).replace('TASK_STATE_', '');
  if (s === 'SUBMITTED' || s === 'WORKING') return 'run';
  if (s === 'COMPLETED') return 'ok';
  if (s === 'FAILED') return 'fail';
  return 'warn';
}
function stepLabel(type) { return STEP_LABEL[type] || type || 'event'; }
function jsonText(v) {
  if (v == null) return '';
  if (typeof v === 'string') return v;
  try { return JSON.stringify(v); } catch (e) { return String(v); }
}
function stepText(e) {
  const d = e && e.data, type = (e && e.type) || '';
  const pick = (k) => (d && typeof d === 'object') ? d[k] : undefined;
  let s = '';
  if (type === 'thinking' || type === 'reply') s = typeof d === 'string' ? d : (pick('text') || '');
  else if (type === 'user_msg') s = pick('text') || (typeof d === 'string' ? d : '');
  else if (type === 'tool_call') s = (pick('name') || 'tool') + (pick('args') ? ' ' + jsonText(pick('args')) : '');
  else if (type === 'tool_result') s = pick('result') != null ? jsonText(pick('result')) : jsonText(d);
  else if (type === 'verify') {
    // TaskEventData 里 verify 在 data.verify({round,exit_code,output,passed,max_rounds})
    const v = (d && d.verify) || {};
    s = '第 ' + ((Number(v.round) || 0) + 1) + ' 轮 · ' + (v.passed ? '通过' : '未通过');
  }
  // 后端 retry 事件里字段名是 retry(不是 attempt); attempt 留着兼容旧记录
  else if (type === 'retry') s = '第 ' + (pick('retry') || pick('attempt') || '?') + ' 次重试 · ' + (pick('reason') || pick('error') || '');
  // 实时事件的 error 字段是对象({text,code,...}), 直接 String 会变成 [object Object]
  else if (type === 'error') {
    const err = pick('error');
    const errText = err && typeof err === 'object' ? (err.text || err.message || jsonText(err)) : err;
    s = pick('message') || errText || pick('text') || jsonText(d);
  }
  else if (type === 'canceled') s = pick('text') || '已取消';
  else s = jsonText(d);
  // ⚠ thinking/reply 是**流式增量**: 这里绝不能 trim/截断, 否则每个分片末尾的空格和换行
  //   会被吃掉, 拼起来就是"4个 node"、"| 文件位置"这种粘连文本。
  return String(s == null ? '' : s);
}
/* ===========================================================================
   一条任务 = 一个任务队列(一次提交)。队列内部有很多轮:
   思考 → 工具 → 回复 → 验证 → 重试…  按事件顺序展开成一段对话。
   =========================================================================== */
/* 一条消息的展示身份: 有 id 就用 id(消息=历史 id, tool=ToolCall.id),
   没有 id 的过程事件用 seq —— 实时推送、详情拉取、重启后重建都是同一个号。 */
function evKey(e) {
  if (!e) return '';
  const t = e.type || '';
  if (e.localKey) return 'l' + e.localKey;   // 网页本地封存的流式文本段(不在服务端事件里)
  if (typeof e.id === 'string' && e.id) return 't' + e.id + ':' + t;   // tool: 就是 ToolCall.id
  const h = Number(e.id);
  if (h > 0) return 'h' + h + ':' + t;                                // 消息: 上下文历史 id
  return e.seq ? 's' + e.seq : '';
}
/* 这一段已经落成事件了才清实时缓冲: 别的任务/别的类型的事件(如工具返回)不该把
   正在流式输出的那段冲掉。 */
function dropLiveIfArchived(tid, evs) {
  const live = AG.liveText[tid];
  if (!live) return;
  if ((evs || []).some(e => e && e.type === live.kind)) delete AG.liveText[tid];
}
/* 把正在流式输出的这一段"封存"成一条本地事件, 插在刚到的完整事件之前。
   服务端把分片攒成一整段才落事件, 而落的那一条**不会再走 SSE 推给网页**
   (只推原始分片), 所以网页这边必须自己收口: 不封存的话这一段会永远留在
   liveText 里、被拼到对话末尾, 有工具调用时就成了"工具在前、文本在后"。
   anchorSeq = 紧随其后的那条事件的 seq(只用来说明落位, 不参与去重:
   本地事件有独立的 localKey)。 */
let LOCAL_EV_N = 0;
function sealLiveText(tid, anchorSeq) {
  const live = AG.liveText[tid];
  if (!live || !live.text) { delete AG.liveText[tid]; return true; }
  const t = taskById(tid);
  if (!t) return false;                       // 任务不在本地列表: 留着实时缓冲继续显示
  const u = t.metadata || (t.metadata = {});
  const arr = u.events || (u.events = []);
  arr.push({
    local: true, localKey: 'e' + (++LOCAL_EV_N),
    seq: Number(anchorSeq) || 0, at: Date.now(),
    type: live.kind, data: { text: live.text }
  });
  delete AG.liveText[tid];
  return true;
}
function groupEvents(t) {
  // 过程事件不是对话内容: 每次"继续"都会追加一条 system_prompt,
  // 之前没过滤, 直接在历史里铺出几大段系统提示词, 看起来就是历史错乱。
  const HIDDEN_EVENTS = ['submitted', 'start', 'task_start', 'task_end', 'system_prompt'];
  const evs = taskEvents(t).filter(e => e && HIDDEN_EVENTS.indexOf(e.type) < 0);
  const out = [];
  for (let i = 0; i < evs.length; i++) {
    const e = evs[i], d = e.data || {}, type = e.type || '';
    const key = evKey(e);
    const last = out[out.length - 1];
    if (type === 'thinking' || type === 'reply') {
      const txt = stepText(e);
      const trunc = !!(d && d.truncated);
      const hid = Number(e.id) || 0;
      // 同一条历史的增量拼成一段(归档后一条历史一个 id)。
      const same = last && last.kind === type && last.hid === hid;
      if (same) {
        last.text += txt;
        last.truncated = last.truncated || trunc;
      } else {
        out.push({ kind: type, text: txt, hid: hid, seq: e.seq,
                   key: e.localKey ? ('l' + e.localKey) : (hid ? ('h' + hid) : ('s' + e.seq)),
                   truncated: trunc, bytes: eventFullBytes(d) });
      }
      continue;
    }
    if (type === 'user_msg') {
      // 每一轮用户说了什么(同一条任务里"接着说"会追加多条)。
      // media: 这一轮带的附件(音视频/文档/其他; server 只在有附件时才写这个字段)。
      // images: 这一轮内联的图片(data URL 数组, 顺序 = 正文里 [图N] 的编号; 没图时不写)。
      out.push({ kind: 'user', text: (d && d.text) || stepText(e) || '',
                 media: (d && d.media) || [], images: (d && d.images) || [],
                 key: key || ('s' + e.seq), seq: e.seq });
      continue;
    }
    if (type === 'tool_call') {
      // 一行 = 一次 ToolCall, 身份就是它自己的 id(实时/归档/重建同一个值)。
      const tid = (d && typeof d.id === 'string') ? d.id : '';
      out.push({ kind: 'tool', name: (d && d.name) || 'tool',
                 args: (d && d.args) || '', result: null, ok: null,
                 key: tid ? ('t' + tid) : ('s' + e.seq), tid: tid,
                 seq: e.seq, truncated: !!(d && d.truncated), bytes: eventFullBytes(d) });
      continue;
    }
    if (type === 'tool_result') {
      const tid = (d && typeof d.id === 'string') ? d.id : '';
      // 结果按同一个 ToolCall.id 填回那一行。
      const target = tid ? out.filter(b => b.kind === 'tool' && b.tid === tid)[0] : null;
      const res = (d && d.result != null) ? jsonText(d.result) : jsonText(d);
      const trunc = !!(d && d.truncated), bytes = eventFullBytes(d);
      if (target) {
        target.result = res; target.ok = !(d && d.ok === false);
        target.truncated = trunc; target.bytes = bytes;
        target.resultSeq = e.seq;      // 截断的是"结果"那条, 点开时按这个 seq 取
      } else {
        out.push({ kind: 'tool', name: '', args: '', result: res,
                   ok: !(d && d.ok === false),
                   key: tid ? ('t' + tid) : ('s' + e.seq), tid: tid,
                   seq: e.seq, truncated: trunc, bytes: bytes });
      }
      continue;
    }
    if (type === 'verify') {
      const v = (d && d.verify) || {};
      out.push({ kind: 'verify', round: Number(v.round) || 0,
                 passed: v.passed === true, exit: v.exit_code,
                 output: v.output || '', key: key || ('s' + e.seq) });
      continue;
    }
    // 取消在底层就是一条 error(error 分类 = "cancel"), 显示成"取消"
    const et = (type === 'error' && d && d.canceled) ? 'canceled' : type;
    out.push({ kind: 'sys', type: et, text: stepText(e), key: key || ('s' + e.seq) });
  }
  // 正在生成的那一段: 事件要等整段结束才落盘, 期间用 SSE 带来的分片文本补在末尾。
  // 实时内容总在最后, 不需要提前知道它将来归档成哪条历史。
  const live = AG.liveText[taskId(t)];
  if (live && live.text) {
    const last = out[out.length - 1];
    if (last && last.kind === live.kind) last.text += live.text;
    else out.push({ kind: live.kind, text: live.text, key: 'live' });
  }
  return out;
}
/* 工具块末尾的展开/收起箭头(HTML 片段, 复制与验证输出共用)。 */
const TOOL_CHEV = '<button class="cs-tool__chev" type="button" title="展开/收起" aria-label="展开/收起"></button>';
/* 工具块「复制」的内容 = 命令 + 输出两段, 中间空一行。
   args 是 JSON 对象时: 只有一个字符串字段(terminal 的 cmd、read_file 的 path 之类)
   就直接给字段值, 免得贴出来是一串转义; 其余按缩进 JSON 摆开。 */
function toolCopyText(b) {
  const name = b.name || 'tool';
  let arg = b.args;
  if (arg && typeof arg === 'object') {
    const keys = Object.keys(arg);
    if (keys.length === 1 && typeof arg[keys[0]] === 'string') arg = arg[keys[0]];
    else { try { arg = JSON.stringify(arg, null, 2); } catch (e) { arg = String(arg); } }
  } else {
    arg = arg == null ? '' : String(arg);
  }
  const head = name + (arg ? (arg.indexOf('\n') >= 0 ? '\n' + arg : ' ' + arg) : '');
  const out = b.result == null ? '' : String(b.result);
  return head + (out ? '\n\n' + out : '');
}
function blockHtml(b, key, open) {
  const attr = open ? ' open' : '';
  // 内容太大时服务端只推了前 512 字节: 小中等的滚到可见自动回拉, 确实大的保留点击确认。
  const loadSeq = b.truncated ? (b.resultSeq || b.seq || 0) : 0;
  const loadKey = AG.sel + ':' + loadSeq;
  const tooLarge = (Number(b.bytes) || 0) > AUTO_LOAD_MAX;
  const tried = FULL_LOAD_TRIED.has(loadKey);
  const autoLoad = !!loadSeq && !tooLarge && !tried;
  const more = b.truncated
    ? `<div class="cs-load${autoLoad ? ' cs-load--auto' : ''}" data-seq="${loadSeq}">`
      + (tooLarge ? `内容很大（${fmtBytes(b.bytes)}），点击加载完整内容`
        : tried ? `内容较大（${fmtBytes(b.bytes)}），自动加载失败，点击重试`
          : `内容较大（${fmtBytes(b.bytes)}），滚动到此处自动加载`)
      + `</div>`
    : '';
  if (b.kind === 'thinking') {
    return `<details class="cs-think" data-open="${esc(key)}"${attr}>
      <summary>思考（${b.text.length} 字${b.truncated ? '，已截断' : ''}）</summary>
      <div class="cs-think__body">${richHtml(b.text)}${more}</div></details>`;
  }
  if (b.kind === 'reply') {
    // 标准 Markdown 渲染: 图片按 ![alt](url) 原地显示, 链接按 [label](url) 可点,
    // 不再额外从正文抽 /space 媒体链接拼到末尾。
    const text = b.text || '…';
    return `<div class="jz-msg jz-msg--agent"><div class="jz-bubble">${richHtml(text)}${more}</div></div>`;
  }
  if (b.kind === 'user') {
    // 正文里的 [图N] 是发送时由 {{img:N}} 换来的编号(见 JZ.splitImgTokens) —— 渲染回小缩略图,
    // 让"这句话配哪张图"在会话区也看得出来。b.images 的顺序与编号一一对应。
    const imgs = b.images || [];
    let n = 0;
    const bodyHtml = esc(b.text || '').replace(/\[图(\d+)\]/g, (all, k) => {
      const src = imgs[Number(k) - 1];
      if (!src) return all;
      n++;
      return `<img class="cs-inline-img" src="${esc(src)}" alt="[图${k}]">`;
    });
    // 没被正文引用的图(拖进来但没落位): 排在末尾, 不静默丢掉
    const rest = imgs.slice(n).map(src => `<img class="cs-inline-img" src="${esc(src)}" alt="">`).join('');
    // 其余附件(文件在公共空间: 音视频给播放器, 文档/其他给下载链接)
    const media = (b.media || []).map(a => chatMediaHtml(a)).join('');
    return `<div class="jz-msg jz-msg--user"><div class="jz-bubble">${bodyHtml}${rest}${media}</div></div>`;
  }
  if (b.kind === 'tool') {
    const dot = b.result === null ? 'run' : (b.ok ? 'ok' : 'fail');
    const head = (b.name ? '<code>' + esc(b.name) + '</code>' : '<span class="muted">工具</span>')
      + (b.args ? ' <span class="muted cs-tool__args">' + esc(String(b.args).slice(0, 140)) + '</span>' : '');
    // 复制按钮: 贴着 summary 右侧, 悬停才出现(见 app.css .cs-tool__copy)。
    // 复制的是**命令 + 输出**: 只有结果的话贴出去看不出当时跑了什么。
    if (b.result != null) TOOL_OUT[key] = toolCopyText(b);
    const copy = b.result == null ? ''
      : `<button class="cs-tool__copy" type="button" data-copy="${esc(key)}" title="复制命令和输出">复制</button>`;
    // 展开/收起箭头: 常显, 而且只有点它才 toggle(见 renderThread 里的 summary 监听)。
    return `<details class="cs-tool" data-open="${esc(key)}"${attr}>
      <summary><span class="cs-tool__dot ${dot}"></span>${head}${copy}${TOOL_CHEV}</summary>
      <pre class="jz-log">${esc(b.result == null ? '（等待结果…）' : (b.result || '（空）'))}</pre>${more}
    </details>`;
  }
  if (b.kind === 'verify') {
    const verdict = b.passed ? '通过' : ('未通过' + (b.exit != null ? '（退出码 ' + esc(String(b.exit)) + '）' : ''));
    const label = (b.output || '').indexOf('[LLM 验证]') === 0 ? 'LLM 验证' : '验证命令';
    const round = (Number(b.round) || 0) + 1;
    // 单根容器(patchChildren 要求每项单根), 内部 gap 与 .cs-conv 一致, 视觉等价
    return `<div class="cs-verify"><div class="jz-step cs-step--verify"><span class="jz-step__dot"></span>
        <span class="jz-step__tag">验证 ${round}</span>
        <div class="jz-step__body">${esc(label + ' · ' + verdict)}</div>
      </div>${b.output ? `<pre class="jz-log cs-verify-out">${esc(b.output)}</pre>` : ''}</div>`;
  }
  const txt = String(b.text == null ? '' : b.text);
  return `<div class="jz-step cs-step--${esc(b.type || 'event')}">
      <span class="jz-step__dot"></span>
      <span class="jz-step__tag">${esc(stepLabel(b.type))}</span>
      <div class="jz-step__body">${esc(txt.length > 900 ? txt.slice(0, 900) + ' …' : txt)}</div>
    </div>`;
}
/* 会话区 = 外壳(.cs-task) + 一组 keyed 块(.cs-conv)。
   块列表交给 JZ.patchChildren 做单向 diff, 未变块的 DOM 不碰 —— 工具块上的
   「复制」按钮 hover 态、折叠态、滚动位置都保住, 流式接收时不再整屏闪。
   TOOL_OUT 只在切换任务时清空, 同任务内由 blockHtml 增量补写。 */
function convItems(t) {
  const id = taskId(t);
  const running = isRunning(t);
  const blocks = groupEvents(t);
  const hasReply = blocks.some(b => b.kind === 'reply');
  const hasVerify = blocks.some(b => b.kind === 'verify');
  const items = blocks.map((b, i) => {
    const key = id + ':' + (b.key != null ? b.key : i);
    return { key, html: blockHtml(b, key, !!AG.openMap[key]) };
  });
  if (!items.length) {
    const key = id + ':__empty';
    items.push({ key, html: running
      ? `<div class="jz-bubble cs-live"><span class="cs-dot cs-dot--run"></span>${esc(stateText(t))}…</div>`
      : `<div class="jz-bubble" style="color:var(--jz-muted)">（没有过程记录）</div>` });
  }
  // 历史任务(cli 的 recent)没有逐轮事件: 用最终回复/验证输出兜底
  const finalReply = (!running && !hasReply) ? replyText(t) : '';
  if (finalReply) items.push({ key: id + ':__final',
    html: `<div class="jz-msg jz-msg--agent"><div class="jz-bubble">${richHtml(finalReply)}</div></div>` });
  const vout = (!running && !hasVerify) ? verifyText(t) : '';
  if (vout) items.push({ key: id + ':__vout',
    html: `<details class="cs-tool"><summary>验证输出${TOOL_CHEV}</summary><pre class="jz-log">${esc(vout)}</pre></details>` });
  return items;
}
function convTailHtml(t) {
  const err = !isRunning(t) ? statusMessage(t) : '';
  const metaTxt = taskMetaText(t);
  return {
    err: err ? `<div class="jz-msg jz-msg--error"><div class="jz-bubble">${esc(err)}</div></div>` : '',
    meta: `<div class="jz-msg__meta cs-task__meta">
      <span class="jz-badge ${BADGE[stateOf(t)] || ''}">${esc(stateText(t))}</span>
      ${metaTxt ? `<span title="${esc(taskUsageTip(t))}">${esc(metaTxt)}</span>` : ''}
      ${taskContextRing(t)}
    </div>`
  };
}
function convShellHtml(t) {
  const tail = convTailHtml(t);
  return `<div class="cs-task" data-task="${esc(taskId(t))}">
    <div class="cs-conv"></div>${tail.err}${tail.meta}
  </div>`;
}
/* 外壳尾部(error / meta)不含 hover 复制按钮, 按 html 缓存增量替换即可 */
function setHtmlMarked(el, html) {
  if (el && el.__jzHtml === html) return el;
  const wrap = document.createElement('div');
  wrap.innerHTML = html;
  const fresh = wrap.firstElementChild;
  if (!fresh || !el) return el;
  fresh.__jzHtml = html;
  el.parentNode.replaceChild(fresh, el);
  return fresh;
}
function welcomeHtml() {
  return `<div class="jz-empty cs-welcome">
    <div class="cs-welcome__logo">JZ</div>
    <div class="cs-welcome__title">给 agent 派活</div>
    <div>在下面写清楚要做的事，${IS_MOBILE ? '点「发送」按钮' : 'Enter 发送'}。每提交一次 = 一个任务队列。</div>
    <div class="cs-welcome__tips">
      点左边某条任务看它内部的多轮对话。
    </div>
  </div>`;
}

/* ---- 左栏: 任务队列列表(今天 / 昨天 / 一周内 / 更早) ---- */
function lastMs(t) {
  const m = meta(t);
  // 任务列表排序/分组/侧栏时间只看「用户发请求的时间」(创建或接着说),
  // 不受 reply/thinking/tool 等回复事件刷新(statusMs)影响; 老记录回退 startMs。
  return m.lastUserMs || m.startMs || 0;
}
function dayBucket(ms) {
  const d = new Date(ms), now = new Date();
  const day = 86400000;
  const t0 = new Date(now.getFullYear(), now.getMonth(), now.getDate()).getTime();
  const dd = new Date(d.getFullYear(), d.getMonth(), d.getDate()).getTime();
  if (dd >= t0) return 0;
  if (dd >= t0 - day) return 1;
  if (dd >= t0 - 6 * day) return 2;
  return 3;
}
const DAY_BUCKETS = ['今天', '昨天', '一周内', '更早'];

function hhmm(ms) {
  const d = new Date(ms), p = (n) => String(n).padStart(2, '0');
  return p(d.getHours()) + ':' + p(d.getMinutes());
}
/* 分组已经说明是哪一天了: 今天/昨天只给时分, 更早只给月日, 省出宽度给指令 */
function sideTime(t) {
  const ms = lastMs(t);
  const b = dayBucket(ms);
  if (b <= 1) return hhmm(ms);
  const d = new Date(ms), p = (n) => String(n).padStart(2, '0');
  return p(d.getMonth() + 1) + '-' + p(d.getDate());
}
function sideItemHtml(t) {
  const rounds = taskRounds(t);
  const prompt = taskListPrompt(t) || '（空指令）';
  // 条目只占一行: 状态看圆点, 细节放 tooltip(执行中不报耗时, 同卡片)
  const cost = isRunning(t) ? '' : taskCost(t);
  const tip = prompt + '\n' + stateText(t)
    + (rounds ? ' · 验证 ' + rounds + ' 轮' : '') + (cost && cost !== '-' ? ' · ' + cost : '')
    + (isRunning(t) ? '' : (taskUsageText(t) ? ' · ' + taskUsageText(t) : ''))
    + ' · ' + fmtTime(lastMs(t));
  const del = `<button class="ag-del" type="button" data-del="${esc(taskId(t))}"
      title="${isRunning(t) ? '取消并删除这条任务' : '删除这条记录'}" aria-label="删除">×</button>`;
  return `<div class="ag-row">
    <button class="ag-item${taskId(t) === AG.sel ? ' is-sel' : ''}" type="button"
        data-task="${esc(taskId(t))}" title="${esc(tip)}">
      <span class="cs-dot cs-dot--${dotClass(t)}"></span>
      <span class="ag-item__text">${esc(prompt)}</span>
      <span class="ag-item__time">${sideTime(t)}</span>
    </button>${del}
  </div>`;
}
function renderSide() {
  const box = $('taskList');
  if (!box) return;
  // 每个分组里都按"用户最后一次发请求的时间"倒序; 只看用户请求, 回复不顶帖
  const list = AG.tasks.slice().sort((a, b) => lastMs(b) - lastMs(a));
  const buckets = [[], [], [], []];
  list.forEach(t => buckets[dayBucket(lastMs(t))].push(t));
  let html = '';
  buckets.forEach((arr, i) => {
    if (!arr.length) return;
    html += `<div class="ag-group">${DAY_BUCKETS[i]} <span class="ag-group__n">${arr.length}</span></div>`
      + arr.map(sideItemHtml).join('');
  });
  // 首次拉取还没回来时别急着说"还没有任务"——那只是还没拿到, 不是真的空
  box.innerHTML = html || (AG.tasksLoading
    ? '<div class="jz-empty">读取中…</div>'
    : `<div class="jz-empty">还没有任务。<br>写一句，${IS_MOBILE ? '点「发送」' : 'Enter 发送'}。</div>`);
  box.querySelectorAll('[data-task]').forEach(el => {
    el.onclick = () => selectTask(el.dataset.task, true);
  });
  box.querySelectorAll('[data-del]').forEach(el => {
    el.onclick = async (ev) => {
      ev.preventDefault(); ev.stopPropagation();
      const id = el.dataset.del;
      const t = AG.tasks.filter(x => taskId(x) === id)[0];
      const r = await deleteTaskRecords([id], { running: isRunning(t) });
      if (r.cancelled) return;
      if (!r.ok) { if (window.JzUI) JzUI.toast(r.error || '删除失败', 'fail'); return; }
      dropTasks([id]);        // 成功不弹: 列表里那条当场消失就是结果
    };
  });
  const running = AG.tasks.filter(isRunning).length;
  const sub = $('sideSub');
  if (sub && SIDE.view === 'chats') {          // 文件/主机视图有自己的副标题
    sub.textContent = AG.tasksLoading && !AG.tasks.length
      ? '读取中…'
      : (AG.tasks.length
        ? `${AG.tasks.length} 个队列${running ? ' · ' + running + ' 个在跑' : ''}`
        : '还没有任务');
  }
}
/* URL 与 QS 同步: QS 是启动快照, history.replaceState 后必须手动跟。 */
function syncTaskUrl(id) {
  const url = new URL(location.href);
  if (id === NEW_TASK_MARK) {
    QS.set('task', NEW_TASK_MARK);
    url.searchParams.set('task', NEW_TASK_MARK);
    AG.newTask = true;
  } else if (id) {
    QS.set('task', id);
    url.searchParams.set('task', id);
    AG.newTask = false;
  } else {
    QS.delete('task');
    url.searchParams.delete('task');
    AG.newTask = false;
  }
  history.replaceState(null, '', url);
}
/* 新建任务态: 清选中 + 用哨兵占住 URL, 刷新/隐藏恢复都不会被历史任务顶掉。 */
function startNewTask() {
  AG.sel = '';
  AG.sig = null;
  adoptContext('');
  renderSide();
  renderSendQueue();     // 新建态 owner 是空串: 属于某条任务的队列不再显示(否则切走后还挂着)
  renderTask(true, '');
  syncTaskUrl(NEW_TASK_MARK);
  const box = $('thread');
  if (box) box.scrollTop = box.scrollHeight;
  const prompt = $('fPrompt');
  if (prompt) prompt.focus();
  closeNav();
}
/* 点左栏某条: 右栏切成那个任务队列(它自己的多轮对话) */
function selectTask(id, scroll) {
  AG.sel = id;
  AG.sig = null;
  adoptContext(id);      // 选中哪条, 下一条就接它的会话
  renderSide();
  renderSendQueue();     // 切换任务: 只显示属于当前任务的待提交队列
  renderTask(true, scroll ? 'bottom' : '');
  if (scroll) activateTab('chat');
  syncTaskUrl(id);
  closeNav();
}
// 抽屉只属于桌面/平板侧栏; 手机端是 L1/L2 两级页面, 不用 is-nav
function openNav() { const el = $('app'); if (el) el.classList.add('is-nav'); }
function closeNav() { const el = $('app'); if (el) el.classList.remove('is-nav'); }

/* 会话历史滚动: 离底部远了就给圆形向下箭头, 点一下跳到最新。 */
function threadAtBottom(box) {
  return !box || box.scrollHeight - box.scrollTop - box.clientHeight < 60;
}
function updateJumpLatest() {
  const box = $('thread');
  const btn = $('btnJumpLatest');
  if (!box || !btn) return;
  btn.classList.toggle('hidden', threadAtBottom(box));
}
function jumpToLatest() {
  const box = $('thread');
  if (!box) return;
  box.scrollTop = box.scrollHeight;
  updateJumpLatest();
}

/* 右栏: 只渲染选中的那条任务(一条 = 一个队列), 没有选中就显示欢迎 */
function renderTask(force, scrollMode) {
  const box = $('thread');
  if (!box) return;
  const t = AG.tasks.filter(x => taskId(x) === AG.sel)[0];
  const sig = t
    // eventSeq 必须进签名: 列表每任务只回最近 30 条, 事件变多后 length 会卡在 30,
    // 但 seq 一直在涨 —— 不带它这里会一直 early-return, 页面看着像停止推送。
    ? `${taskId(t)}:${stateOf(t)}:${meta(t).eventSeq || 0}:${taskEvents(t).length}:${replyText(t).length}:${verifyText(t).length}:${((AG.liveText[taskId(t)] || {}).text || '').length}`
    : 'none';
  if (!force && sig === AG.sig) return;
  AG.sig = sig;

  if (!t) { box.innerHTML = welcomeHtml(); updateJumpLatest(); return; }
  const id = taskId(t);
  const prevTop = box.scrollTop;
  const atBottom = box.scrollHeight - box.scrollTop - box.clientHeight < 90;

  // 外壳按任务复用; 只有切换任务时才整块换, 同任务内只 patch 内部块
  let shell = box.querySelector('.cs-task');
  if (!shell || shell.dataset.task !== id) {
    TOOL_OUT = {};
    box.innerHTML = convShellHtml(t);
    shell = box.querySelector('.cs-task');
    ensureThreadDelegates(box);
  }
  const conv = shell.querySelector('.cs-conv');
  const patch = JZ.patchChildren(conv, convItems(t));
  // 尾部(error / meta)不含 hover 按钮, 缓存增量换
  const tail = convTailHtml(t);
  let metaEl = shell.querySelector('.cs-task__meta');
  if (metaEl) metaEl = setHtmlMarked(metaEl, tail.meta);
  let errEl = shell.querySelector('.jz-msg--error');
  if (tail.err) {
    if (errEl) setHtmlMarked(errEl, tail.err);
    else {
      const wrap = document.createElement('div');
      wrap.innerHTML = tail.err;
      const fresh = wrap.firstElementChild;
      fresh.__jzHtml = tail.err;
      shell.insertBefore(fresh, metaEl);
    }
  } else if (errEl) errEl.remove();
  if (patch.changed) observeAutoLoad(box);

  // 更早的事件还没加载: 顶部按剩余条数占位, 上拉滚到占位时自动加载下一页
  const left = olderLeft(t);
  let more = box.querySelector(':scope > .thread-more');
  if (left > 0) {
    if (!more) {
      more = document.createElement('div');
      more.className = 'thread-more';
      box.insertBefore(more, shell);
    }
    more.style.height = Math.min(left * PLACEHOLDER_PER_EVENT, 500000) + 'px';
    more.textContent = '⋯ 前面还有 ' + left + ' 条更早的记录，上拉自动加载';
  } else if (more) more.remove();
  observeOlder(box);

  if (scrollMode === 'top') box.scrollTop = 0;
  else if (scrollMode === 'bottom') box.scrollTop = box.scrollHeight;
  else box.scrollTop = atBottom ? box.scrollHeight : prevTop;
  updateJumpLatest();
}

/* 会话区的交互全部委托到 #thread 上一次绑定: 局部 patch 换块后无需逐个重绑。
   toggle 不冒泡, 走捕获阶段; 复制按钮在 <summary> 里, 要先拦掉默认折叠。 */
function ensureThreadDelegates(box) {
  if (box.__jzDelegated) return;
  box.__jzDelegated = true;
  box.addEventListener('toggle', (e) => {
    const d = e.target;
    if (d && d.tagName === 'DETAILS' && d.dataset.open) AG.openMap[d.dataset.open] = d.open;
  }, true);
  box.addEventListener('click', async (e) => {
    const copy = e.target.closest && e.target.closest('.cs-tool__copy');
    if (copy) {
      e.preventDefault(); e.stopPropagation();
      const txt = TOOL_OUT[copy.dataset.copy] || '';
      if (!txt) return;
      const ok = await copyText(txt);
      if (!ok) { if (window.JzUI) JzUI.toast('复制失败，浏览器不给写剪贴板', 'fail'); return; }
      const old = copy.textContent;
      copy.textContent = '已复制';
      copy.classList.add('is-done');
      setTimeout(() => { copy.textContent = old; copy.classList.remove('is-done'); }, 1200);
      return;
    }
    // 工具块「只有点箭头才展开」: 拦掉整行 summary 的默认 toggle
    const sm = e.target.closest && e.target.closest('details.cs-tool > summary');
    if (sm) {
      e.preventDefault();
      if (!e.target.closest('.cs-tool__chev')) return;
      const d = sm.parentNode;
      if (d && d.tagName === 'DETAILS') d.open = !d.open;
    }
  });
}

/* 上拉加载更早一页(OLDER_PAGE 条), prepend 进同一份 events 数组。
   顶部占位按剩余条数缩高度, 加载前后用 scrollHeight 差做锚定, 视口不跳。 */
async function loadOlderEvents(id) {
  const t = taskById(id);
  if (!t || OLDER_LOADING[id]) return;
  const before = olderLeft(t);
  if (!before) return;
  OLDER_LOADING[id] = true;
  const box = $('thread');
  const h0 = box ? box.scrollHeight : 0;
  const top0 = box ? box.scrollTop : 0;
  try {
    const d = await getJson(api('tasks/events?id=' + encodeURIComponent(id)
      + '&before=' + before + '&limit=' + OLDER_PAGE));
    const older = d.events || [];
    const u = meta(t);
    const arr = u.events || (u.events = []);
    const seen = new Set(arr.map(evKey));
    const add = older.filter(e => { const k = evKey(e); return k && !seen.has(k); });
    if (add.length) arr.unshift(...add);
    u.eventsOffset = Number(d.offset) || 0;
    AG.sig = '';                 // 强制重画
    renderTask(true, '');
    if (box && id === AG.sel) box.scrollTop = top0 + (box.scrollHeight - h0);
  } catch (e) {
    if (window.JzUI) JzUI.toast('加载更早记录失败', 'warn');
  } finally {
    delete OLDER_LOADING[id];
  }
}
/* 顶部占位滚进视口即自动翻下一页 */
let OLDER_OBS = null;
function observeOlder(box) {
  if (typeof IntersectionObserver === 'undefined') return;
  if (!OLDER_OBS) {
    OLDER_OBS = new IntersectionObserver((entries) => {
      for (const e of entries) {
        if (!e.isIntersecting || !AG.sel || OLDER_LOADING[AG.sel]) continue;
        const t = taskById(AG.sel);
        if (t && olderLeft(t) > 0) loadOlderEvents(AG.sel);
      }
    }, { root: box, rootMargin: '120px 0px', threshold: 0 });
  } else {
    OLDER_OBS.disconnect();
  }
  const ph = box.querySelector(':scope > .thread-more');
  if (ph) OLDER_OBS.observe(ph);
}

function renderHead() {
  const info = AG.info || {};
  const title = $('headTitle');
  const sub = $('headSub');
  const acts = $('headActs');
  const online = info.online !== false;
  // 手机没有全站抬头(品牌由 site-header.css 隐藏), 控制台自己要有标题:
  // 主机列表页显示「控制台」, 进了工作区显示 agent / 工作区名。
  title.textContent = AG.id || (IS_MOBILE ? '控制台' : 'agent');
  if (IS_MOBILE && MOBILE.screen !== 'workspace') title.textContent = '控制台';
  else if (IS_MOBILE && MOBILE.dir) title.textContent = (AG.id || '控制台') + ' / ' + projName(MOBILE.dir);
  // 工作区 = 这条任务要跑的目录(侧栏可切换); 完整路径放 title
  // 模型不放这里: 它是每条任务可换的, 只在输入区底部的模型胶囊里显示/切换。
  const proj = workdir() || info.rootDir || info.project || '';
  sub.innerHTML = `${esc(info.name || '')}${proj ? ' · 工作区 <code title="' + esc(proj) + '">' + esc(projName(proj)) + '</code>' : ''}`
    + ' · ' + (online ? (AG.busy ? '<span class="jz-badge jz-badge--info">执行中</span>'
                                : '<span class="jz-badge jz-badge--ok">空闲</span>')
                      : '<span class="jz-badge">离线</span>');

  const running = AG.tasks.filter(isRunning).sort((a, b) => meta(b).startMs - meta(a).startMs)[0];
  // 对话上方只留"这条任务正在跑, 要不要停": 删除走左栏每条任务的 ×,
  // 全部任务走管理后台「任务记录」页(不占对话的地方)。
  acts.innerHTML = `${running ? '<button class="jz-btn jz-btn--sm jz-btn--ghost" id="btnCancelTask" type="button">取消任务</button>' : ''}
    <button class="jz-btn jz-btn--sm jz-btn--ghost" id="btnSystemPrompt" type="button" title="查看本会话实际使用的系统提示词">系统提示词</button>
    <button class="jz-btn jz-btn--sm jz-btn--ghost" id="btnRefresh" type="button">刷新</button>`;
  const c = $('btnCancelTask');
  if (c) c.onclick = async () => {
    c.disabled = true;
    const r = await cancelTask(taskId(running));
    if (window.JzUI) JzUI.toast(r.ok ? '已请求取消' : '取消失败：' + r.error, r.ok ? 'warn' : 'fail');
    loadTasks();
  };
  $('btnRefresh').onclick = () => {
    AG.sig = '';
    loadTasks();
  };
  $('btnSystemPrompt').onclick = async () => {
    const id = AG.sel;
    if (!id) { if (window.JzUI) JzUI.toast('先选一个会话', 'warn'); return; }
    const btn = $('btnSystemPrompt');
    btn.disabled = true;
    try {
      const j = await getJson(api('agent/system-prompt?taskId=' + encodeURIComponent(id)));
      if (!window.JzUI || !JzUI.dialog) { alert(j.systemPrompt || '（空）'); return; }
      // 技能与工具表由 cli 随系统提示词一起上报(它们只在 cli 进程里), 老任务没有 -> 空。
      // cli 上报的是**文本列表**("名字 —— 说明", 见 SystemPromptData.skills/tools),
      // 之前这里按 {name,tips}/{name,description} 对象取字段, 结果每一项都渲染成空 <li>(只剩一个小圆点)。
      const skills = Array.isArray(j.skills) ? j.skills : [];
      const tools = Array.isArray(j.tools) ? j.tools : [];
      const spList = (arr, objKeys) => '<ul class="cs-sp__list">' + arr.map(it => {
        let name = '', rest = '';
        if (typeof it === 'string') {
          const p = it.split(' —— ');
          name = p.shift() || '';
          rest = p.join(' —— ');
        } else if (it && typeof it === 'object') {
          name = it.name || '';
          rest = objKeys.map(k => it[k]).filter(Boolean).join(' — ');
        }
        return '<li><b>' + esc(name) + '</b>' + (rest ? ' — ' + esc(rest) : '') + '</li>';
      }).join('') + '</ul>';
      let body = '<pre class="jz-log cs-sp__prompt">' + esc(j.systemPrompt || '') + '</pre>';
      body += '<h4 class="cs-sp__h">技能 (' + skills.length + ')</h4>';
      body += skills.length
        ? spList(skills, ['tips'])
        : '<p class="muted cs-sp__none">没有记录到技能(改动前的老任务没有上报; 新任务没加载 skill 时为空)</p>';
      body += '<h4 class="cs-sp__h">工具 (' + tools.length + ')</h4>';
      body += tools.length
        ? spList(tools, ['description'])
        : '<p class="muted cs-sp__none">没有记录到工具表(改动前的老任务没有上报)</p>';
      const action = await JzUI.dialog({
        title: '当前会话系统提示词',
        size: 'lg',
        html: true,             // body 是这里拼的 HTML(内容已 esc); dialog 默认按纯文本放
        body: body,
        actions: [
          { text: '忽略上下文指纹', value: 'ignore' },
          { text: '关闭', value: 'close' }
        ]
      });
      if (action === 'ignore')
      {
        const r = await postJson(api('tasks/ignore-context-hash'), { taskId: id });
        if (window.JzUI) JzUI.toast(r.ok ? '已清理上下文指纹，下次发送跳过校验'
                                         : ('清理失败：' + (r.json.error || '请求失败')),
                                    r.ok ? 'ok' : 'fail');
      }
    } catch (e) {
      if (window.JzUI) JzUI.toast(e.message || '读取失败', 'fail');
    } finally {
      btn.disabled = false;
    }
  };
  if (IS_MOBILE) {
    // 手机顶部只留状态点: idle/busy/offline 由 CSS 上色 + 呼吸动画
    document.body.dataset.state = !online ? 'offline'
      : (AG.busy || AG.tasks.some(isRunning)) ? 'busy' : 'idle';
  }
}

function syncComposer() {
  const ta = $('fPrompt');
  const send = $('btnSend');
  const msg = $('msg');
  // 网页提交验证链路临时下线: 不再取验证标记节点
  // const chip = $('btnVerify');
  const running = AG.tasks.some(isRunning);
  const online = !AG.info || AG.info.online !== false;

  // 打字**永不**阻塞: 任务在跑的时候也能先把下一条写好(以前这里把输入框一起禁了,
  // 只能干等)。只有 agent 离线才禁发 —— 离线时点发送会失败, 不如直接按掉。
  ta.disabled = false;
  send.disabled = !online;
  const ph = !online ? '该 agent 已离线，只能看历史'
    : running ? (IS_MOBILE ? '任务执行中 · 写下一条进队列' : '任务执行中 · 写下一条进队列，返回后自动提交（Enter 入队）')
    : (IS_MOBILE ? '说点什么…（点发送）' : '说一下要它做什么，Enter 发送');
  if (COMPOSER) COMPOSER.placeholder(ph); else ta.setAttribute('data-ph', ph);
  if (!online) {
    msg.dataset.blocked = '1';
    msg.textContent = '该 agent 已离线，只能查看历史';
  } else if (msg.dataset.blocked === '1') {
    msg.dataset.blocked = ''; msg.textContent = '';
  }
  // 网页提交验证链路临时下线: 不再显示验证标记
  // const v = lsGet(VERIFY_KEY);
  // if (chip) {
  //   chip.classList.toggle('hidden', !v);
  //   chip.textContent = v ? '验证: ' + v : '';
  // }
  renderModel();
  syncGoalHint();
}

/* Goal 提示只在有 Goal 任务运行时显示(以 server 任务 metadata.verifyMode 为准) */
function syncGoalHint() {
  const el = $('goalHint');
  if (!el) return;
  const on = AG.tasks.some(t => isRunning(t) && (meta(t) || {}).verifyMode === 'llm');
  el.classList.toggle('hidden', !on);
}

/* ---- 会话接续: 选中哪条任务, 下一条就接着它的 contextId 聊(不额外提示) ---- */
function adoptContext(id) {
  const t = AG.tasks.filter(x => taskId(x) === (id || ''))[0];
  AG.ctx = (t && t.contextId) || '';
  // 历史任务自带工作目录: 接着它就落回它原来那个目录
  const p = (t && (meta(t) || {}).project) || '';
  if (isAbsPath(p)) { changeWorkdir(p); }
  // 切到老任务: 聊天框模型自动换成这条任务之前用的模型(无则跟随默认)。
  // 点「新建任务」(adoptContext('')) 时 t 为空, 沿用当前选择不动 MODEL_MEM。
  if (t) {
    MODEL_MEM = (meta(t) || {}).modelName || '';
    renderModel();
  }
}

/* ---- 工作目录: 每条任务都带着它(不改进程配置), 每个 agent 各记一份 ---- */
function isAbsPath(p) { return /^([A-Za-z]:[\\/]|\/)/.test(String(p || '')); }
function normDir(p) { return String(p || '').replace(/\\/g, '/').replace(/\/+$/, ''); }
// 真正换工作区才关文件 tab; 同一目录换个写法不算。
function changeWorkdir(p) {
  const next = p || '';
  const changed = normDir(workdir()) !== normDir(next);
  workdirMemSet(AG.id, next);
  if (changed) closeFileTabs();
  noteRecentDir(AG.id, next);
  notifyWorkspace(AG.id, next);
}
function workdir() {
  const saved = workdirMem(AG.id);
  if (saved) return saved;
  return (AG.info && (AG.info.rootDir || AG.info.project)) || '';
}
function setWorkdir(p) {
  changeWorkdir(p);                                  // 真换了工作区就关掉旧文件 tab
  syncComposer();
  renderHead();
  if (SIDE.view === 'files') fsEnter(true);         // 文件树跟着工作区走
  else if (SIDE.view === 'hosts') loadHosts(true);  // 主机列表要更新"当前"
  loadTasks();                                      // 会话列表也跟着工作区走
}

// 告诉 server「这个 agent 的控制台现在看哪个目录」: server 再经 hub 推给在线 cli。
// 与任务 rootDir 无关 —— 任务还是每条请求自带目录; 这里只为"cli 该监视哪里"。
async function notifyWorkspace(agentId, p) {
  if (!agentId) return;
  try { await JZ.api('/api/workspace', { method: 'POST', body: { agentId: agentId, dir: p || '' } }); }
  catch (e) { /* 通知失败不影响切目录本身 */ }
}

async function noteRecentDir(agentId, p) {
  if (!agentId || !p || !isAbsPath(p)) return;
  await loadUserSettings();
  const all = USER_SETTINGS.data.recentDirs || [];
  const old = all.filter(d => d && d.agentId === agentId && d.path === p)[0];
  const list = all.filter(d => !(d && d.agentId === agentId && d.path === p));
  list.unshift({ agentId: agentId, path: p, lastMs: Date.now(), count: (old && old.count || 0) + 1 });
  try { await saveUserSetting('recentDirs', list.slice(0, 100)); } catch (e) { return; }
  HOSTS.loaded = false;
  if (typeof SIDE !== 'undefined' && SIDE.view === 'hosts') loadHosts(true);
}

async function removeRecentDir(agentId, p) {
  if (!agentId || !p) return;
  await loadUserSettings();
  const list = (USER_SETTINGS.data.recentDirs || [])
    .filter(d => !(d && d.agentId === agentId && d.path === p));
  try { await saveUserSetting('recentDirs', list); } catch (e) { return; }
  HOSTS.loaded = false;
  loadHosts(true);
}

/* ---- 目录选择器(仿 VSCode Quick Open): 一行输入 + 候选, 不搞路径栏/快捷区 ---- */
const DIRPICK_KEY = 'jz.dirpick.';
let DIR_TARGET = '';      // 这次选目录给哪台 agent 用(主机行的 + 可能是别的 agent)
let DIR_CUR = '';         // 输入框当前对应的有效目录('' = 不是个目录)
let DIR_ITEMS = [];       // [{path, name, note}]
let DIR_SEL = 0;
let DIR_TIMER = 0;
let DIR_ERR = '';         // 上次读目录失败的原因(显示在候选区, 别让人对着空列表猜)
const DIR_POOL = { loaded: false, items: [] };   // 盘符/主目录的第一层(按名字搜时用, 只拉一次)

function dirPickStart() {
  const id = DIR_TARGET || AG.id;
  // 默认落在"最近用过的目录": 上次在这个弹窗里选的 -> 当前工作目录 -> cli 根目录
  if (id === AG.id)
    return lsGet(DIRPICK_KEY + AG.id) || workdir() || (AG.info && AG.info.rootDir) || '';
  const h = (HOSTS.list || []).find(x => x.agentId === id);
  return (h && (h.rootDir || (h.dirs && h.dirs[0] && h.dirs[0].path))) || '';
}

async function openDirDlg(agentId) {
  const dlg = $('dlgDir');
  if (!dlg) return;
  DIR_TARGET = agentId || AG.id;
  // 给别的 agent 选目录时默认值来自主机列表 —— 它可能还没加载过(没切过"主机"视图)
  if (DIR_TARGET !== AG.id && !(HOSTS && HOSTS.loaded)) {
    try { await loadHosts(); } catch (e) { /* 拿不到就退回默认目录 */ }
  }
  const inp = $('fDirPath');
  // 默认路径必须是"目录形态"(带尾斜杠): splitDirQuery 把最后一段当名字搜索词,
  // C:/work 会被拆成 parent='C:/' + frag='work', 列表就变成 C:/ 下按 work 过滤的结果,
  // 顶部"打开"也落到 C:/ —— 和上面输入框显示的 C:/work 对不上。
  const start = dirPickStart();
  if (inp) inp.value = start ? String(start).replace(/[\/\\]+$/, '') + '/' : '';
  if (typeof dlg.showModal === 'function') { if (!dlg.open) dlg.showModal(); }
  else dlg.setAttribute('open', '');
  if (inp) { inp.focus(); inp.select(); }
  await refreshDirPick();
}

function closeDirDlg() {
  const dlg = $('dlgDir');
  if (!dlg) return;
  if (typeof dlg.close === 'function') dlg.close(); else dlg.removeAttribute('open');
}

/* "C:/work/pro" -> {parent:'C:/work', frag:'pro'}
   "work"       -> {parent:'', frag:'work'}          纯名字: 在已知目录里搜
   "C:/work/"   -> {parent:'C:/work', frag:''}       列它的子目录 */
function splitDirQuery(raw) {
  if (!raw) return { parent: '', frag: '' };
  const last = raw.charAt(raw.length - 1);
  if (last === '/' || last === '\\')
    return { parent: raw.replace(/[\/\\]+$/, ''), frag: '' };
  const i = raw.lastIndexOf('/');
  if (i < 0) return { parent: '', frag: raw };
  let parent = raw.slice(0, i);
  if (/^[A-Za-z]:$/.test(parent)) parent += '/';   // "C:" -> "C:/"
  return { parent, frag: raw.slice(i + 1) };
}

function renderDirPickList() {
  const listEl = $('dirList');
  if (!listEl) return;
  if (!DIR_ITEMS.length) {
    listEl.innerHTML = '<div class="dpick__empty">'
      + esc(DIR_ERR || '没有匹配的文件夹') + '</div>';
    return;
  }
  // 只显示文件夹名(路径在输入框里), 和系统那个 "Open Folder" 对话框一致
  listEl.innerHTML = DIR_ITEMS.map((it, i) =>
    `<button class="dpick-row${i === DIR_SEL ? ' is-sel' : ''}" type="button"
      data-i="${i}" title="${esc(it.path)}">${esc(it.name)}</button>`).join('');
  listEl.querySelectorAll('.dpick-row').forEach(b => {
    b.onclick = () => {
      const it = DIR_ITEMS[Number(b.dataset.i)];
      if (!it) return;
      if (it.up) { dirPickGoUp(it.path); return; }
      // 点目录行只"进入"(把列表切到它的子目录), 不直接选中 —— 桌面/手机一致。
      // 确认只走顶部按钮(桌面「打开」/ 手机「进入」): 点一下就换工作区太难回退。
      dirPickEnter(it.path);
    };
    b.onmouseenter = () => { DIR_SEL = Number(b.dataset.i); markDirSel(); };
  });
  markDirSel();
}

function markDirSel() {
  const listEl = $('dirList');
  if (!listEl) return;
  const rows = listEl.querySelectorAll('.dpick-row');
  rows.forEach((b, i) => b.classList.toggle('is-sel', i === DIR_SEL));
  const sel = rows[DIR_SEL];
  if (sel && sel.scrollIntoView) sel.scrollIntoView({ block: 'nearest' });
}

/* 进入某个目录: 只把输入框指过去并刷新候选, **不确认**
   (点目录行、点 ".."、回车都走这里; 确认只走顶部按钮) */
function dirPickEnter(path) {
  const inp = $('fDirPath');
  if (!inp) return;
  inp.value = String(path || '').replace(/[\/\\]+$/, '') + '/';
  DIR_SEL = 0;
  refreshDirPick();
}

/* 点 "..": 进入上一级(不是确认它) */
function dirPickGoUp(parent) { dirPickEnter(parent); }

function moveDirSel(d) {
  if (!DIR_ITEMS.length) return;
  DIR_SEL = (DIR_SEL + d + DIR_ITEMS.length) % DIR_ITEMS.length;
  markDirSel();
}

/* 盘符 + 主目录的第一层, 一个会话只拉一次(名字搜索用; 别每次敲字都发一串请求) */
async function loadDirPool() {
  if (DIR_POOL.loaded) return DIR_POOL.items;
  DIR_POOL.loaded = true;
  const roots = [];
  const who = DIR_TARGET || AG.id;      // 目录选择器选的是"哪台 agent"的目录
  try {
    const r = await getJson(api('fs') + (who ? '?agentId=' + encodeURIComponent(who) : ''));
    (r.drives || []).forEach(d => roots.push(d));
    if (r.home) roots.push(r.home);
  } catch (e) { return DIR_POOL.items; }

  const seen = {};
  for (const p of roots) {
    try {
      const j = await getJson(api('fs') + '?path=' + encodeURIComponent(p) +
        (who ? '&agentId=' + encodeURIComponent(who) : ''));
      (j.dirs || []).forEach(d => {
        if (!d || !d.path || seen[d.path]) return;
        seen[d.path] = 1;
        DIR_POOL.items.push({ path: d.path, name: d.name || projName(d.path) });
      });
    } catch (e) { /* 某个盘读不了就跳过 */ }
  }
  return DIR_POOL.items;
}

/* 按输入框内容刷新候选:
   ① 输入本身是有效目录 -> 第一项"打开它"
   ② 该目录下的子文件夹(按最后一段过滤)
   ③ 输入不带路径时, 再把这台 agent 用过的历史目录按名字过滤一遍 */
async function refreshDirPick() {
  const inp = $('fDirPath');
  const listEl = $('dirList');
  if (!inp || !listEl) return;

  const raw = inp.value.trim().replace(/\\/g, '/');
  // 输入框全空: 不给任何候选(以前会退化成"列默认目录", 看起来像空查询也能匹配)
  if (!raw) {
    DIR_CUR = '';
    DIR_ERR = '';
    DIR_ITEMS = [];
    DIR_SEL = 0;
    renderDirPickList();
    return;
  }
  const q = splitDirQuery(raw);

  // ⚠ getJson 直接返回响应体(不是 {ok,json}); 失败是抛异常 —— 早期代码按 {ok,json}
  //   解, 拿到的一直是 undefined, 所以列表永远是空的(点"打开"也就没反应)。
  let j = null, why = '';
  const who = DIR_TARGET || AG.id;
  const qs = (q.parent ? 'path=' + encodeURIComponent(q.parent) + '&' : '') +
             (who ? 'agentId=' + encodeURIComponent(who) : '');
  try { j = await getJson(api('fs') + (qs ? '?' + qs : '')); }
  catch (e) { j = null; why = (e && e.message) ? e.message : '读不到目录'; }
  const ok = !!j;
  DIR_CUR = ok ? (j.path || q.parent || '') : '';
  DIR_ERR = ok ? '' : why;

  const f = q.frag.toLowerCase();
  const items = [];
  const seen = {};
  if (ok && j.parent) items.push({ path: j.parent, name: '..', up: true });   // 上一级

  const push = (path, name) => {
    if (!path || seen[path]) return;
    const nm = String(name == null ? '' : name);
    // 只按"文件夹名"过滤, 不拿整条路径比 —— 否则输入 work 会把 .../workspace/... 全捞进来
    if (f && nm.toLowerCase().indexOf(f) < 0) return;
    seen[path] = 1;
    items.push({ path, name: nm || projName(path) });
  };

  (ok ? (j.dirs || []) : []).forEach(d => push(d.path, d.name));

  if (!q.parent) {
    // 不带路径时（输入 "work" / "/work"）在"已知目录"里搜, 而不是去递归扫盘:
    //   ① 这台 agent 用过的目录
    //   ② 盘符 + 主目录的第一层（这样 C:/work 这种顶层目录能被 work 命中）
    const target = DIR_TARGET || AG.id;
    (HOSTS.list || []).forEach(h => {
      if (h.agentId !== target) return;
      (h.dirs || []).forEach(d => push(d.path, projName(d.path)));
    });
    if (f) {
      const pool = await loadDirPool();
      pool.forEach(d => push(d.path, d.name));
    }
  }

  DIR_ITEMS = items;
  // 列表只有 ".." + 子目录(当前目录不再占一行, 免得夹在中间):
  // 初始不高亮任何一项, 按 ↓ / 鼠标移入才选中; 回车与顶部按钮都作用于"当前目录"。
  DIR_SEL = -1;
  renderDirPickList();
}

/* 打开这个目录: 当前 agent 切工作区; 别的 agent 就跳过去(?id=&dir=) */
function useDirPick(path) {
  const target = DIR_TARGET || AG.id;
  if (!path) return;
  lsSet(DIRPICK_KEY + target, path);
  closeDirDlg();
  if (target === AG.id) {
    setWorkdir(path);
    if (window.JzUI) JzUI.toast('工作目录：' + path, 'ok');
    if (IS_MOBILE) enterWorkspace(AG.id, path, true);      // 换文件夹 = 新会话
    return;
  }
  if (IS_MOBILE) { enterWorkspace(target, path, true); return; }
  location.href = '?id=' + encodeURIComponent(target) + '&dir=' + encodeURIComponent(path);
}

/* 顶部按钮 = 进入输入框当前所在的目录(列表里的条目只负责导航) */
function useDirDlg() {
  useDirPick(DIR_CUR || (DIR_ITEMS[DIR_SEL] ? DIR_ITEMS[DIR_SEL].path : ''));
}


/* ---- 终端(仅 cli 后端有; server 返回 404 就整块隐藏) ---- */
function renderTerminal(d) {
  const box = $('termBox');
  const list = $('termList');
  const hint = $('termHint');
  if (!box || !list) return;
  const runs = (d && d.runs) || [];
  box.classList.toggle('hidden', !runs.length);   // 没有后台命令就整块不占版面
  hint.textContent = runs.length ? runs.length + ' 条' : '';
  list.innerHTML = runs.slice(0, 8).map(r => `<div class="ag-term__item">
      <span class="cs-dot cs-dot--${r.status === 'running' ? 'run' : (r.exit_code === 0 ? 'ok' : 'fail')}"></span>
      <code>${esc(r.run_id)}</code>
      <span class="ag-term__cmd">${esc(r.command || '')}</span>
      <span class="muted">${esc(r.status === 'running' ? '运行中' : '结束')} · ${esc(String(r.lines || 0))} 行</span>
      ${r.status === 'running' ? `<button class="jz-btn jz-btn--sm jz-btn--ghost" type="button"
        data-term-stop="${esc(r.run_id)}">停止</button>` : ''}
    </div>`).join('');
  list.querySelectorAll('[data-term-stop]').forEach(b => {
    b.onclick = async () => {
      b.disabled = true;
      await postJson(api('terminal/cancel'), { run_id: b.dataset.termStop });
      loadTerminal();
    };
  });
}
async function loadTerminal() {
  try {
    const d = await getJson(api('terminal'));
    renderTerminal(d);
  } catch (e) {
    const box = $('termBox');
    if (box) box.classList.add('hidden');     // server 没有这个接口
  }
}

/* ---- 加载 & 订阅 ---- */
async function loadInfo() {
  let want = QS.get('id') || '';
  // 单页应用: 地址里没带 id(比如从 / 跳过来)就自动选一台在线的, 并把它写回地址栏
  if (!want) {
    try {
      const list = await getJson(api('projects'));
      const pick = (list || []).filter(a => a.online)[0] || (list || [])[0];
      if (pick) {
        want = pick.agentId;
        const u = new URL(location.href);
        u.searchParams.set('id', want);
        history.replaceState(null, '', u);
      }
    } catch (e) { /* 拿不到就按原来走, 下面的请求会报错 */ }
  }
  const d = await getJson(api('agent' + (want ? '?id=' + encodeURIComponent(want) : '')));
  AG.info = d.info || {};
  AG.kind = d.kind || '';
  AG.id = AG.info.agentId || want;
  // 从「主机」视图点别的 agent 的目录跳过来: 先落到本机记录, 再把 dir 从地址栏抹掉
  const u0 = new URL(location.href);
  const dq = u0.searchParams.get('dir');
  if (dq && isAbsPath(dq)) {
    workdirMemSet(AG.id, dq);
    noteRecentDir(AG.id, dq);
    notifyWorkspace(AG.id, dq);
    u0.searchParams.delete('dir');
    history.replaceState(null, '', u0);
    // 打开链接就落在会话页(任务页); 目录只记下来, 不把桌面切到文件 tab
    // (手机本来就只记住工作区, 落地仍是主机页)
  }
  // 打开控制台就把上次选的工作区告诉 cli, 不必等用户再切一次
  const savedWd = workdirMem(AG.id);
  if (savedWd) notifyWorkspace(AG.id, savedWd);
}

async function loadTasks(fresh) {
  const wasEmpty = !AG.tasks.length;
  AG.tasksLoading = true;
  if (wasEmpty) renderSide();     // 从"读取中"开始, 不要先闪一下"还没有任务"
  // 会话页按**工作区**看: 筛选下推到服务端(前端再兜一次防时序错位)。
  // 想跨工作区看全部, 去管理后台「任务记录」页(那儿有项目筛选, 也能看到 bot 的工作区)。
  const wd = workdir();
  const q = ['limit=50', 'origin=user'];
  if (AG.id) q.push('agentId=' + encodeURIComponent(AG.id));
  if (wd) q.push('project=' + encodeURIComponent(wd));
  try {
    const data = await getJson(api('tasks?' + q.join('&')));
    const prev = {};
    AG.tasks.forEach(t => { prev[taskId(t)] = t; });
    // 列表已带回末尾 200 条事件; 把本机上拉加载过的更早页和本地封存段合回去,
    // 免得定时刷新把已展开的历史冲掉。
    AG.tasks = (data.tasks || [])
      .filter(t => !wd || (meta(t) || {}).project === wd)
      .map(t => mergeExpanded(t, prev[taskId(t)]));
    AG.tasks.forEach(t => {
      const id = taskId(t);
      AG.detailLoaded[id] = true;
      AG.renderedSeq[id] = Math.max(Number(AG.renderedSeq[id]) || 0, maxEventSeq(t));
    });
  } catch (e) {
    AG.tasksLoading = false;
    if (wasEmpty) renderSide();     // 失败时也把"读取中"撤掉, 交回"还没有任务"
    $('msg').textContent = '读取任务失败: ' + e;
    return;
  }
  AG.tasksLoading = false;
  AG.busy = AG.tasks.some(isRunning);
  if (fresh) {
    // 切换工作区 = 新会话: 不把上一条任务捡回来(否则聊天区还是旧目录的对话)
    AG.sel = '';
    AG.sig = null;
    syncTaskUrl(NEW_TASK_MARK);
  } else if (AG.sel && !AG.tasks.some(t => taskId(t) === AG.sel)) {
    AG.sel = '';
  }

  let scrollMode = '';
  // 新建任务态: 窗口隐藏恢复 / 定时刷新 / 刷新页面都不能把历史任务捡回来。
  if (AG.newTask || QS.get('task') === NEW_TASK_MARK) {
    AG.sel = '';
    AG.sig = null;
  } else {
    const want = QS.get('task');   // 深链: ?id=..&task=.. (群聊「去控制台继续」)
    if (!AG.sel && want && AG.tasks.some(t => taskId(t) === want)) {
      AG.sel = want;
      AG.sig = null;
      // 群聊里点过来也算"打开过这个工作区": adoptContext 会 noteRecentDir 落到服务端
      adoptContext(want);
      scrollMode = 'bottom';
    }
    if (!AG.sel && AG.tasks.length) {
      // 默认选中: 有在跑的选它, 否则选最新的那条
      const newest = (a, b) => (meta(b).startMs || 0) - (meta(a).startMs || 0);
      const run = AG.tasks.filter(isRunning).sort(newest)[0];
      const pick = run || AG.tasks.slice().sort(newest)[0];
      AG.sel = taskId(pick);
      AG.sig = null;
      adoptContext(AG.sel);
      scrollMode = 'bottom';
    }
  }

  renderHead(); renderTask(false, scrollMode); renderSide(); renderSendQueue(); syncComposer();
}

async function loadDetail(id) {
  try {
    const t = await getJson(api('tasks/detail?id=' + encodeURIComponent(id)));
    const i = AG.tasks.findIndex(x => taskId(x) === id);
    mergeNewerEvents(t, i >= 0 ? AG.tasks[i] : null);
    if (i >= 0) AG.tasks[i] = t; else AG.tasks.push(t);
    const op = meta(t).open;
    if (op && op.kind && op.text)
      AG.liveText[id] = { kind: op.kind, text: op.text };
    AG.busy = AG.tasks.some(isRunning);
    renderHead(); renderSide(); syncComposer();
    if (id === AG.sel) renderTask(false, isRunning(t) ? 'bottom' : '');
    if (isTerminal(t)) { unwatch(); loadTasks(); loadTerminal(); }
  } catch (e) { /* 单条读失败不影响整页 */ }
}

/* ---- 常连(下行) ----
   以前是"每条任务开一条 SSE, 终态服务端关流" → 每跑完一个任务浏览器就重连一次,
   看着就是连接中断。现在整页只开一条 /api/events: 所有任务事件都在上面(taskId 自己筛),
   服务端不因为任务结束而关它; 断了 EventSource 自动重连, 重连后先收一份 hello 快照。
   上行(提交/取消/删除)仍是普通 POST —— SSE 是单向的。 */
let EVT = null;
let TASKS_REFRESH = 0;
function scheduleTasksRefresh() {
  if (TASKS_REFRESH) return;
  TASKS_REFRESH = setTimeout(() => { TASKS_REFRESH = 0; loadTasks(); }, 800);
}
/* 流式分片/推送事件到了: 节流重绘聊天区 */
function scheduleLiveRender() {
  if (AG.liveTimer) return;
  AG.liveTimer = setTimeout(() => {
    AG.liveTimer = 0;
    if (AG.sel) renderTask(false, '');
  }, 120);
}

/* 被截断的事件(内容过大, 服务端只推了预览): 按 seq 取回那一条完整内容。
   小中等的由 IntersectionObserver 滚到可见时自动调; 大块仍走点击。 */
let AUTO_LOAD_OBS = null;
function observeAutoLoad(box) {
  if (typeof IntersectionObserver === 'undefined') return;
  if (!AUTO_LOAD_OBS) {
    AUTO_LOAD_OBS = new IntersectionObserver((entries) => {
      for (const e of entries) {
        if (!e.isIntersecting || !AG.sel) continue;
        const seq = Number(e.target.getAttribute('data-seq'));
        if (!seq || FULL_LOAD_TRIED.has(AG.sel + ':' + seq)) continue;
        FULL_LOAD_TRIED.add(AG.sel + ':' + seq);
        e.target.classList.add('is-loading');
        e.target.textContent = '加载中…';
        loadFullEvent(AG.sel, seq);
      }
    }, { root: box, rootMargin: '120px 0px', threshold: 0.01 });
  } else {
    AUTO_LOAD_OBS.disconnect();              // 旧 DOM 节点会被重画替换, 别留在观察表里
  }
  box.querySelectorAll('.cs-load--auto').forEach(el => AUTO_LOAD_OBS.observe(el));
}
async function loadFullEvent(tid, seq) {
  const t = taskById(tid);
  if (!t || !seq) return;
  const key = tid + ':' + seq;
  FULL_LOAD_TRIED.add(key);                  // 自动和手动都只试一次, 失败留给点击重试
  const tip = VIEW.querySelector('#thread .cs-load[data-seq="' + seq + '"]');
  if (tip) { tip.classList.add('is-loading'); tip.textContent = '加载中…'; }
  try {
    const d = await getJson(api('tasks/events?id=' + encodeURIComponent(tid)
      + '&after=' + (Number(seq) - 1) + '&limit=1'));
    const ev = (d.events || [])[0];
    if (!ev) throw new Error('no event');
    if (ev.data && ev.data.truncated) {
      if (tip) { tip.classList.remove('is-loading'); tip.textContent = '内容过大，服务端未保留完整内容'; }
      return;
    }
    const u = meta(t);
    const arr = u.events || (u.events = []);
    const i = arr.findIndex(e => e && Number(e.seq) === Number(ev.seq));
    if (i >= 0) arr[i] = ev; else arr.push(ev);
    AG.sig = '';
    renderTask(true, '');
  } catch (e) {
    if (tip) { tip.classList.remove('is-loading'); tip.textContent = '加载失败，点击重试'; }
  }
}

/* 服务端把事件**整条推过来**(帧里带 type/data/at): 直接落进本地事件表,
   不再为每条事件回拉 /api/tasks/events。返回是否真的新增了事件(按 seq 去重)。 */
function applyPushedEvent(t, m) {
  if (!t || !m || !m.type) return false;
  const id = taskId(t);
  const u = meta(t);
  const arr = u.events || (u.events = []);
  const key = evKey(m);
  const seq = Number(m.seq) || 0;
  const hit = key ? arr.filter(e => evKey(e) === key)[0] : null;
  if (hit) {                            // 同一条(重推/补拉): 合并字段, 不追加
    hit.data = m.data;
    if (m.at) hit.at = m.at;
    if (seq) hit.seq = seq;
  } else {
    const ev = { seq: seq, at: m.at || Date.now(), type: m.type, data: m.data };
    if (m.id !== undefined && m.id !== null) ev.id = m.id;
    arr.push(ev);
    // 本地只留最近一段, 更早的靠"加载更多"按 seq 往前翻
    if (arr.length > 2000) arr.splice(0, arr.length - 2000);
  }
  u.eventSeq = Math.max(Number(u.eventSeq) || 0, seq);
  AG.renderedSeq[id] = Math.max(Number(AG.renderedSeq[id]) || 0, seq);
  // 这段内容已落盘(整段一条)才清实时缓冲; 工具/状态事件不影响别的段
  dropLiveIfArchived(id, [m]);
  return true;
}
/* 拉回来的详情是"请求发起那一刻"的快照: 把本地有、快照里没有的事件(快照之后推来的)
   补回去, 避免慢响应把刚推到的内容盖掉。 */
function mergeNewerEvents(snap, old) {
  const oe = (old && meta(old).events) || [];
  if (!oe.length) return;
  const se = meta(snap).events || (meta(snap).events = []);
  const seen = new Set(se.map(evKey));
  // 本地封存的文本段不进合并: 快照里已经有归档后的那一段, 补回去会在末尾重复一遍
  const extra = oe.filter(e => e && !e.local && !seen.has(evKey(e)));
  if (extra.length) se.push(...extra);
}
function maxEventSeq(t) {
  let n = Number((meta(t) || {}).eventSeq) || 0;
  ((meta(t) || {}).events || []).forEach(e => { n = Math.max(n, Number(e && e.seq) || 0); });
  return n;
}
/* 把列表/详情新拿到的末尾事件页与本机已上拉展开的更早页、飞行期间推到的新事件合并。
   服务端 tail 是权威, 只补回它窗口之外的旧页/新段。
   ⚠ 本地封存段(e.local, sealLiveText 产生)不进合并: 快照里已经有归档后的那一段,
   补回去会在末尾重复一遍(还会和真实事件 seq 撞号) —— 就是"发送后冒出旧消息"的根因。 */
function mergeExpanded(fresh, old) {
  if (!old) return fresh;
  const nf = meta(fresh), of = meta(old);
  const fe = nf.events || (nf.events = []);
  const oe = of.events || [];
  if (!oe.length) return fresh;
  const seen = new Set(fe.map(evKey));
  const seqs = fe.filter(e => e && !e.local && Number(e.seq) > 0).map(e => Number(e.seq));
  const firstFresh = seqs.length ? Math.min(...seqs) : Infinity;
  const lastFresh = seqs.length ? Math.max(...seqs) : -Infinity;
  const older = [], newer = [];
  oe.forEach(e => {
    if (!e || e.local) return;                 // 本地封存段一律丢弃
    const k = evKey(e);
    if (k && !seen.has(k)) {
      const sq = Number(e.seq) || 0;
      if (sq < firstFresh) { older.push(e); seen.add(k); }
      else if (sq > lastFresh) { newer.push(e); seen.add(k); }
    }
  });
  if (older.length) {
    older.sort((a, b) => Number(a.seq) - Number(b.seq));
    fe.unshift(...older);
    if (Number.isFinite(firstFresh))
      nf.eventsOffset = Math.max(0, firstFresh - 1 - older.length);
  }
  if (newer.length) fe.push(...newer);
  return fresh;
}
async function loadChatDetail(id, force) {
  if (!id) return;
  if (!force && AG.detailLoaded[id] === true) return;
  AG.detailLoaded[id] = 'loading';
  try {
    const t = await getJson(api('tasks/detail?id=' + encodeURIComponent(id)));
    const i = AG.tasks.findIndex(x => taskId(x) === id);
    mergeExpanded(t, i >= 0 ? AG.tasks[i] : null);   // 别把已展开的更早页/本地段盖掉
    if (i >= 0) AG.tasks[i] = t; else AG.tasks.push(t);
    const op = meta(t).open;    // 正在流式输出、还没落盘的那一段: 接着显示
    if (op && op.kind && op.text)
      AG.liveText[id] = { kind: op.kind, text: op.text };
    else if (!isRunning(t)) delete AG.liveText[id];   // 已收尾: 残片是旧的, 留着会在末尾重复一遍
    AG.detailLoaded[id] = true;
    AG.renderedSeq[id] = Math.max(Number(AG.renderedSeq[id]) || 0, maxEventSeq(t));
    AG.busy = AG.tasks.some(isRunning);
    renderHead(); renderSide(); syncComposer();
    if (id === AG.sel) { AG.sig = ''; renderTask(true, ''); }
  } catch (e) {
    AG.detailLoaded[id] = false;
  }
}
function applyTaskSignal(m) {
  const t = taskById(m.taskId);
  if (!t) return;
  if (m.state) { t.status = t.status || {}; t.status.state = m.state; }
  const u = meta(t);
  if (m.lastEventType) u.lastEventType = m.lastEventType;
  if (m.seq) u.eventSeq = Math.max(Number(u.eventSeq) || 0, Number(m.seq) || 0);
  // 纯流式分片(每秒几十帧)只更新实时文本, 不必重绘头部/侧栏 —— 那是给状态变化用的
  if (!m.chunk) { renderHead(); renderSide(); }
}
async function refreshNewEvents(id, m) {
  const t = taskById(id);
  if (!t) { loadTasks(); return; }
  if (AG.detailLoaded[id] !== true) { loadChatDetail(id); return; }
  const last = Number(AG.renderedSeq[id]) || 0;
  const want = Number(m && m.seq) || 0;
  if (want && want <= last) { applyTaskSignal(m || { taskId: id }); return; }
  // seq 跳太大 / 服务重连过: 别硬拼, 直接重拉详情。
  if (want && want > last + 500) {
    AG.detailLoaded[id] = false;
    loadChatDetail(id, true);
    return;
  }
  try {
    const d = await getJson(api('tasks/events?id=' + encodeURIComponent(id)
      + '&after=' + last + '&limit=500'));
    const evs = d.events || [];
    if (evs.length) {
      // 这一段已经落盘成事件了, 实时缓冲作废(否则末尾会重复显示一遍)
      dropLiveIfArchived(id, evs);
      const u = meta(t);
      const arr = u.events || (u.events = []);
      const seen = {};
      arr.forEach(e => { const k = evKey(e); if (k) seen[k] = 1; });
      evs.forEach(e => {
        const k = evKey(e);
        if (k && !seen[k]) { arr.push(e); seen[k] = 1; }
      });
      AG.renderedSeq[id] = Math.max(last, ...evs.map(e => Number(e && e.seq) || 0));
      u.eventSeq = Math.max(Number(u.eventSeq) || 0, AG.renderedSeq[id]);
      // 终态必须回源详情: usage/usage_turn 只在 Task.metadata 里, task_end 事件本身
      // 不携带 usage。详情是运行中拉的(那时还没有 usage), 只追加事件会让上下文圈一直显示 0。
      if (evs.some(e => e && e.type === 'task_end')) {
        AG.detailLoaded[id] = false;
        loadChatDetail(id, true);
      } else if (id === AG.sel) renderTask(false, '');
    } else if (want > last) {
      AG.detailLoaded[id] = false;   // 信号说有新 seq 但拉不到: 回退详情
      loadChatDetail(id, true);
    }
    if (m) applyTaskSignal(m);
  } catch (e) {
    AG.detailLoaded[id] = false;
    loadChatDetail(id, true);
  }
}
function onAgentsFrame(m) {
  if (!m || !m.agents) return;
  const me = (m.agents || []).filter(a => a.agentId === AG.id)[0];
  if (!me) return;
  AG.info = Object.assign({}, AG.info, {
    online: me.online !== false, busy: !!me.busy,
    round: me.round || 0, taskId: me.taskId || ''
  });
  AG.busy = !!me.busy;
  renderHead(); syncComposer();
}
/* 下行是判断"连接是否还活着"的主依据: 服务端每 5s 推一帧 agents,
   超过 20s 一帧都没收到 = 下行真断了(本地环境没有网络抖动, 等价于 server 挂了)。 */
let EVT_LAST = 0, EVT_CHK = 0;
function evtBeat() { EVT_LAST = Date.now(); setConn(true); }
function startEvtWatch() {
  clearInterval(EVT_CHK);
  EVT_CHK = setInterval(() => {
    if (!EVT_LAST) return;
    if (Date.now() - EVT_LAST > 20000) setConn(false, '下行 20s 无数据');
  }, 5000);
}

function openEvents() {
  if (typeof EventSource === 'undefined' || EVT) return;
  EVT = new EventSource(api('events'));
  EVT.addEventListener('hello', (e) => {
    evtBeat();
    try { onAgentsFrame(JSON.parse(e.data)); } catch (_) { /* 忽略 */ }
    // 重连后的 hello 只带 agent 快照; 顺手补一次任务拉取, 否则断线期间的事件
    // 要等到下一次 task 帧或 5s 轮询才出现。
    scheduleTasksRefresh();
  });
  EVT.addEventListener('agents', (e) => {
    evtBeat();
    try { onAgentsFrame(JSON.parse(e.data)); } catch (_) { /* 忽略 */ }
  });
  EVT.addEventListener('task', (e) => {
    evtBeat();                           // 收到帧 = 链路活着
    let m = null;
    try { m = JSON.parse(e.data); } catch (_) { m = null; }
    if (!m || !m.taskId) return;
    const t = taskById(m.taskId);
    // 任务进入终态 → 当前任务结束, 消费网页待提交队列的下一条。
    // 必须放在所有 return 分支之前: 终态帧若带 type/data 会走下面的完整事件分支提前 return。
    // TCP 保证帧可靠送达, 不需要轮询兜底。
    if (m.state && WORKING.indexOf(m.state) < 0) {
      // 先把终态写进本地任务表(列表/状态同步), 再消费属于这条任务的队列项
      applyTaskSignal(m);
      scheduleTasksRefresh();
      pumpSendQueue(m.taskId);
    }
    // 流式分片(thinking/reply): 先拼进实时缓冲, 让文字边生成边出现;
    // 服务端把分片攒成一整段才落事件(见服务端 appendTaskEvent)。
    if (m.chunk && m.type) {
      const cur = AG.liveText[m.taskId];
      if (cur && cur.kind === m.type) cur.text += m.chunk;
      else {
        // 文本段换了(思考→输出): 上一段先封存落位, 不能直接覆盖丢掉
        sealLiveText(m.taskId, m.seq);
        AG.liveText[m.taskId] = { kind: m.type, text: m.chunk };
      }
      scheduleLiveRender();
      applyTaskSignal(m);
      return;                       // 分片不是完整事件, 不需要回拉
    }
    // 服务端把事件整条推过来的: 直接落到本地(不 chunk 的帧才是完整事件)
    if (!m.chunk && m.type && m.data !== undefined && t) {
      // 完整事件到了 = 前面那段文本已经结束(工具调用/工具返回/验证…) ——
      // 先把它封存进事件表, 这条事件才会排在它后面。
      sealLiveText(m.taskId, m.seq);
      applyPushedEvent(t, m);
      applyTaskSignal(m);
      scheduleLiveRender();
      return;
    }
    if (m.taskId === AG.sel) {
      // 没有事件内容的帧(如 task_end: 要回源取 usage): 走原来的增量拉取
      refreshNewEvents(m.taskId, m);
    } else {
      // 后台任务: 只更新列表行摘要, 不重绘聊天区。
      applyTaskSignal(m);
    }
  });
  EVT.addEventListener('deleted', (e) => {
    evtBeat();
    let m = null;
    try { m = JSON.parse(e.data); } catch (_) { m = null; }
    if (!m || !m.taskId) return;
    // 只有"本地列表里确实有这条"才提示: 自己点 × 删的会先 dropTasks 把它摘掉,
    // 等 SSE 的 deleted 帧回来时列表里已经没有它了 —— 不需要额外记"删过什么"。
    // 反过来, 别处(另一台机器/另一个浏览器)删的这条本地还留着, 就提示一下。
    const known = AG.tasks.some(t => taskId(t) === m.taskId);
    dropTasks([m.taskId]);
    if (m.taskId === AG.sel) { AG.sel = ''; renderTask(true); }
    if (window.JzUI && known) JzUI.toast('这条任务已被删除', 'warn');
  });
  EVT.addEventListener('projects', (e) => {
    evtBeat();
    try { applyHostsProjects(JSON.parse(e.data).projects); } catch (_) { /* 忽略坏帧 */ }
  });
  // cli 的 fileWatch 提示: 只在用户正看这台 agent 的工作区时刷新文件树。
  // 变动是尽力而为的(监视器会丢事件), 所以只做刷新提示, 不据此断言文件状态。
  EVT.addEventListener('workspace_files', (e) => {
    evtBeat();
    let m = null;
    try { m = JSON.parse(e.data); } catch (_) { m = null; }
    if (!m || m.agentId !== AG.id) return;
    // server 已按会话 userId 定向; 这里再按目录过滤, 免得切走后旧目录的迟到帧刷错页面
    const wd = workdir();
    if (wd && m.dir && m.dir !== wd) return;
    if (!(m.changes && m.changes.length)) return;
    // 已打开的文件 tab: 内容命中变更就重新读一次(否则 tab 里 t.text 一直是旧的)
    reloadChangedFileTabs(wd, m.changes);
    // 按变更路径精准失效受影响目录, 保留展开态与其余行(不再 fsEnter(true) 全清整树)
    if (SIDE.view === 'files') applyWorkspaceFileChanges(m);
  });
  // 单会话: 账号在别处登录/改密后, 服务端会主动把这条长连踢掉并推这一帧。
  // 交给 common.js 的遮罩: 说明原因, 用户点「重新登录」再去登录页。
  EVT.addEventListener('session_revoked', (e) => {
    try { EVT.close(); } catch (_) { /* 忽略 */ }
    let reason = '';
    try { reason = (JSON.parse(e.data || '{}').reason) || ''; } catch (_) { /* 忽略 */ }
    if (window.JZ) JZ.sessionKicked(reason); else location.replace('/login');
  });
  // 断开时 EventSource 自己会重连(readyState=CONNECTING), 这里不急着判死:
  // 真断了会体现为"20s 收不到任何帧"(见 startEvtWatch)
  EVT.onerror = () => { /* 交给 EVT_LAST 判断 */ };
  startEvtWatch();
}
function unwatch() { /* 已改为常连, 保留空实现给老调用点 */ }
function watchRunning() { /* 同上 */ }

/* ---------------- 附图（多模态） ----------------
   上限与后端 JZAgentCli::extractImages 对齐: 8 张 / 单张 8M 字符(data URL)。
   前端先拦一道, 省得几 MB 的图传完才被后端 400 打回。 */
const IMG_MAX = 8;
const IMG_MAX_CHARS = 8 * 1024 * 1024;
let PENDING_IMGS = [];      // [{name, dataUrl, w, h, bytes}]

function fmtBytes(n) {
  if (!n) return '未知大小';
  if (n < 1024) return n + ' B';
  if (n < 1024 * 1024) return Math.round(n / 1024) + ' KB';
  return (n / 1024 / 1024).toFixed(1) + ' MB';
}

/* 输入框内的缩略图条: 图片缩略图 + 音视频图标块, 共用同一条带。
   实现在下面的 renderMedia() 里(函数声明提升, 所以这里能直接调)。 */
function renderImgs() {
  renderMedia();
}

function clearImgs() {
  PENDING_IMGS = [];
  renderImgs();
}

function readImageFile(file) {
  return new Promise((resolve, reject) => {
    const fr = new FileReader();
    fr.onerror = () => reject(new Error('读取失败'));
    fr.onload = () => {
      const dataUrl = String(fr.result || '');
      const probe = new Image();
      const done = (w, h) => resolve({
        name: file.name || '粘贴的图片', dataUrl, w, h, bytes: file.size || 0
      });
      probe.onload = () => done(probe.naturalWidth, probe.naturalHeight);
      probe.onerror = () => done(0, 0);
      probe.src = dataUrl;
    };
    fr.readAsDataURL(file);
  });
}

async function addImageFiles(files) {
  const msg = $('msg');
  const picked = Array.from(files || []).filter(f => f && /^image\//.test(f.type || ''));
  if (!picked.length) { msg.textContent = '只能加图片文件'; return; }
  const caret = saveEditorCaret();
  for (const f of picked) {
    if (PENDING_IMGS.length >= IMG_MAX) { msg.textContent = `最多 ${IMG_MAX} 张图`; break; }
    try {
      const im = await readImageFile(f);
      if (im.dataUrl.length > IMG_MAX_CHARS) {
        msg.textContent = `「${im.name}」太大（超过 8MB），压缩后再试`;
        continue;
      }
      im.name = randomImgName(f);
      PENDING_IMGS.push(im);
      insertEditorHtml(imgChipHtml(im, PENDING_IMGS.length - 1) + '\u200b', caret);
      msg.textContent = '';
    } catch (e) {
      msg.textContent = '有一张图没读出来：' + (e && e.message ? e.message : e);
    }
  }
  renderImgs();
}

/* ---- 控制台富文本输入框(contenteditable): 图片是内联 chip ----
   粘贴/选进来的图片读成 data URL 存进 PENDING_IMGS, 在光标处插一个不可编辑的 chip
   (图标 + 随机名, 类似剪贴板给的 UUID.png), 发送时按 chip 出现顺序还原成 [图N] + images 数组。
   群聊(/chat)仍用 textarea + {{img:N}}, 两边互不影响。 */
const IMG_CHIP_ICON = '<svg viewBox="0 0 16 16" width="14" height="14" fill="none" '
  + 'stroke="currentColor" stroke-width="1.3" aria-hidden="true">'
  + '<rect x="2" y="2.5" width="12" height="11" rx="1.6"/>'
  + '<circle cx="5.8" cy="6" r="1.1"/>'
  + '<path d="M2.5 11.5 6 8.4l2.4 2.2 2-1.8L13.5 11"/></svg>';

// 剪贴板图片给的那种随机名(UUID.png), 仅用于 chip 显示与 @image: 标记
function randomImgName(file) {
  const m = /\.[a-z0-9]{2,5}$/i.exec((file && file.name) || '');
  const ext = m ? m[0].toLowerCase() : '.png';
  let u = '';
  try { if (window.crypto && crypto.randomUUID) u = crypto.randomUUID().toUpperCase(); } catch (e) {}
  if (!u) {
    const hex = '0123456789ABCDEF';
    u = 'XXXXXXXX-XXXX-4XXX-YXXX-XXXXXXXXXXXX'.replace(/[XY]/g, (c) => {
      const r = Math.floor(Math.random() * 16);
      return (c === 'X' ? r : (r & 3 | 8)).toString(16).toUpperCase();
    });
  }
  return u + ext;
}

function imgChipHtml(im, idx) {
  return '<span class="cs-img-chip" contenteditable="false" data-img="' + idx + '"'
    + ' title="' + esc(im.name) + '">' + IMG_CHIP_ICON
    + '<span class="cs-img-chip__name">' + esc(im.name) + '</span></span>';
}

function saveEditorCaret() {
  const sel = window.getSelection();
  return sel && sel.rangeCount ? sel.getRangeAt(0).cloneRange() : null;
}

// 在指定光标处(或编辑器末尾)插 HTML 片段, 并把光标移到其后
function insertEditorHtml(html, range) {
  const ed = $('fPrompt');
  if (!ed) return;
  let r = range;
  if (!r || !ed.contains(r.startContainer)) {
    r = document.createRange();
    r.selectNodeContents(ed);
    r.collapse(false);
  }
  r.deleteContents();
  const frag = document.createRange().createContextualFragment(html);
  const last = frag.lastChild;
  r.insertNode(frag);
  if (last) {
    r.setStartAfter(last); r.collapse(true);
    const sel = window.getSelection();
    if (sel) { sel.removeAllRanges(); sel.addRange(r); }
  }
  if (COMPOSER) COMPOSER.grow();
}

// 从 contenteditable 按顺序提取正文 + 图片: chip -> @image:<name>, 收集 dataUrl。
// 与 sendMessage 链路一致: 正文里的 @image: 由 splitImageMarkers 还原成 [图N] + images。
function richEditorText(ed) {
  let out = '';
  const imgs = [];
  function walk(node) {
    if (node.nodeType === 3) { out += node.nodeValue.replace(/\u200b/g, ''); return; }
    if (node.nodeType !== 1) return;
    if (node.classList && node.classList.contains('cs-img-chip')) {
      const idx = Number(node.getAttribute('data-img'));
      const im = PENDING_IMGS[idx];
      out += '@image:' + (im ? im.name : 'image.png');
      imgs.push(im ? im : { name: 'image.png', dataUrl: '' });
      return;
    }
    const tag = node.tagName;
    if (tag === 'BR') { out += '\n'; return; }
    const block = tag === 'DIV' || tag === 'P';
    if (block && out && !out.endsWith('\n')) out += '\n';
    for (const c of node.childNodes) walk(c);
    if (block && out && !out.endsWith('\n')) out += '\n';
  }
  walk(ed);
  return { text: out.trim(), images: imgs };
}

// 把正文里的 @image:<name> 按出现顺序还原成 [图N](给模型看的编号) + dataUrl 数组。
function splitImageMarkers(text, images) {
  const out = [];
  let missing = 0;
  const body = String(text == null ? '' : text).replace(/@image:([^\s@]+)/g, (all, name) => {
    const idx = images.findIndex(im => im.name === name);
    if (idx < 0) { missing++; return all; }
    out.push(images[idx].dataUrl || images[idx]);
    return '[图' + out.length + ']';
  });
  return { text: body, images: out, missing: missing };
}

// 粘贴的图片内联成 chip: 读成 data URL 存进 PENDING_IMGS, 在光标处插 chip。
function pasteImageInline(file, done) {
  const msg = $('msg');
  const caret = saveEditorCaret();   // 异步读图前先存光标
  if (PENDING_IMGS.length >= IMG_MAX) { if (msg) msg.textContent = `最多 ${IMG_MAX} 张图`; done(''); return; }
  readImageFile(file).then((im) => {
    if (im.dataUrl.length > IMG_MAX_CHARS) {
      if (msg) msg.textContent = `「${im.name}」太大（超过 8MB），压缩后再试`;
      done(''); return;
    }
    im.name = randomImgName(file);
    PENDING_IMGS.push(im);
    insertEditorHtml(imgChipHtml(im, PENDING_IMGS.length - 1) + '\u200b', caret);
    if (msg) msg.textContent = '';
    done('');
  }).catch(() => {
    if (msg) msg.textContent = '图片没读出来';
    done('');
  });
}

/* 读成 base64(不带 data URL 前缀)。与群聊 chat.js 里那个同名函数同一个写法,
   只是传文件内容给 /api/space/files/upload —— 那边要的是裸 base64。 */
function readFileBase64(file) {
  return new Promise((resolve, reject) => {
    const fr = new FileReader();
    fr.onerror = () => reject(new Error('读取失败'));
    fr.onload = () => {
      const s = String(fr.result || '');
      const comma = s.indexOf(',');
      resolve(comma >= 0 ? s.slice(comma + 1) : s);
    };
    fr.readAsDataURL(file);
  });
}

/* ---------------- 媒体附件（控制台的音频/视频） ----------------
   与"附图"是**两条不同的路**, 别混:
     图片 → data URL 直接进任务请求的 images 字段, 喂给多模态模型(vision)看图;
     音视频 → 太大(一条 10MB 视频 base64 后 13MB), 先传到公共空间
              (/api/space/files/upload, channelId=public), 请求里只带**相对路径**
              (media 字段)。
   播放时直接指 /space/public/<path> —— 服务端那条接口已支持 Range(拖进度条) +
   正确的 Content-Type。模型吃不进音视频, 所以 server 只把它"有什么文件、在哪"写进 prompt。 */
const MEDIA_MAX = 24 * 1024 * 1024;   // 与 /api/space/files/upload 的单次上限对齐
const MEDIA_COUNT_MAX = 4;            // 与群聊的 kChatMaxAttachments 同量级
let PENDING_MEDIA = [];               // [{kind, path, name, size, mime, dur, space}] (已上传)

/* 媒体附件统一落公共空间(不绑任务/没有任务文件区), 上传发生在任务创建前, 也只有
   public 这条路不依赖 taskId。 */
function mediaSpaceId() {
  return 'public';
}

/* 附件的播放/下载地址: 按它自带的 space 拼(/space/<space>/<path>), 老数据没有 space
   字段时退回 public —— 与上传时的口径一致。 */
function mediaSrcOf(a) {
  const space = String((a && a.space) || 'public');
  return '/space/' + space.split('/').map(encodeURIComponent).join('/') + '/' +
    String((a && a.path) || '').split('/').map(encodeURIComponent).join('/');
}

/* 从 File 猜 kind; 认不出返回 '' */
function mediaKindOf(file) {
  const t = (file && file.type) || '';
  if (/^audio\//.test(t)) return 'audio';
  if (/^video\//.test(t)) return 'video';
  const n = ((file && file.name) || '').toLowerCase();
  if (/\.(mp3|m4a|aac|wav|ogg|oga|opus|flac)$/.test(n)) return 'audio';
  if (/\.(mp4|m4v|webm|ogv|mov|mkv)$/.test(n)) return 'video';
  return '';
}

/* 附件类型 -> 界面用的图标 + 名字(下拉菜单、待发附件块、会话里的播放器都用这一套) */
const KIND_META = {
  image: { ico: '🖼', name: '图片' },
  audio: { ico: '🎵', name: '音频' },
  video: { ico: '🎬', name: '视频' },
  doc:   { ico: '📄', name: '文档' },
  other: { ico: '📦', name: '文件' }
};
function kindMeta(kind) { return KIND_META[kind] || KIND_META.other; }

/* 非音视频/图片的文件归哪一类: 常见办公文档 -> 'doc', 其余 -> 'other'。
   (下拉菜单里那一档就是按这个口径配的 accept。) */
const DOC_EXT_RE = /\.(docx?|xlsx?|pptx?|csv|tsv|txt|md|markdown|pdf|rtf|od[tsp]|epub|xml|json|ya?ml|log|ini|conf|cfg)$/i;
function fileKindOf(file) {
  const n = String((file && file.name) || '');
  return DOC_EXT_RE.test(n) ? 'doc' : 'other';
}

function fmtDur(sec) {
  sec = Math.max(0, Math.round(sec || 0));
  const h = Math.floor(sec / 3600);
  const m = Math.floor((sec % 3600) / 60);
  const s = sec % 60;
  return (h ? h + ':' + String(m).padStart(2, '0') : String(m)) + ':' + String(s).padStart(2, '0');
}

/* 一条附件 -> HTML(播放器 / 文件链接)。a: {kind, path, name, size, dur, space?, url?}
   源地址: a.url 有就直接用(正文里抽出来的链接, 已含完整路径); 否则 mediaSrcOf(a) =
   /space/<a.space>/<a.path>。服务端那条接口按后缀给 Content-Type 并且**支持 Range**
   (拖进度条要它)。音视频用浏览器原生 controls —— 不自造按钮; 图片直接 <img>;
   文档/其他给一个可点的下载链接(点了由浏览器决定打开还是存盘)。 */
function chatMediaHtml(a) {
  if (!a) return '';
  const src = a.url || (a.path ? mediaSrcOf(a) : '');
  if (!src) return '';
  const label = esc(a.name || a.path || src);
  const meta = `${a.dur ? ' · ' + fmtDur(a.dur) : ''}${a.size ? ' · ' + fmtBytes(a.size) : ''}`;
  if (a.kind === 'video') {
    return `<div class="chat-media"><video class="chat-video" controls preload="metadata" src="${src}"></video>`
      + `<div class="chat-media__meta">${label}${meta}</div></div>`;
  }
  if (a.kind === 'image') {
    return `<div class="chat-media"><img class="chat-img" src="${src}" alt="${label}" loading="lazy">`
      + `<div class="chat-media__meta">${label}${meta}</div></div>`;
  }
  if (a.kind === 'audio') {
    return `<div class="chat-media"><audio class="chat-audio" controls preload="metadata" src="${src}"></audio>`
      + `<div class="chat-media__meta">🎵 ${label}${meta}</div></div>`;
  }
  // 文档(doc/csv/xlsx…)/其他(zip、没后缀…): 不自作聪明去渲染, 给一条能点开的链接
  return `<div class="chat-file"><a href="${src}" target="_blank" rel="noopener">`
    + `<span class="chat-file__ic">${kindMeta(a.kind || 'other').ico}</span>`
    + `<span class="chat-file__nm">${label}</span></a>`
    + `<div class="chat-media__meta">${kindMeta(a.kind || 'other').name}${meta}</div></div>`;
}

/* 读时长(秒): 元数据一到就 resolve, 拿不到就 0(只是显示用, 不阻塞发送) */
function probeDuration(file, kind) {
  return new Promise((resolve) => {
    let url = '';
    try { url = URL.createObjectURL(file); } catch (e) { resolve(0); return; }
    const el = document.createElement(kind === 'audio' ? 'audio' : 'video');
    let done = false;
    const finish = (d) => {
      if (done) return;
      done = true;
      try { URL.revokeObjectURL(url); } catch (e) {}
      resolve(isFinite(d) && d > 0 ? d : 0);
    };
    el.preload = 'metadata';
    el.onloadedmetadata = () => finish(el.duration);
    el.onerror = () => finish(0);
    setTimeout(() => finish(0), 5000);     // 读不出来就别等
    el.src = url;
  });
}

async function addMediaFiles(files) {
  const msg = $('msg');
  const all = Array.from(files || []).filter(Boolean);
  const picked = all.filter(f => !!mediaKindOf(f));
  if (!picked.length) { msg.textContent = '只能加音频或视频文件'; return; }
  for (const f of picked) {
    if (PENDING_MEDIA.length >= MEDIA_COUNT_MAX) { msg.textContent = `最多 ${MEDIA_COUNT_MAX} 个附件`; break; }
    if (f.size > MEDIA_MAX) { msg.textContent = `「${f.name}」超过 24MB，传不了`; continue; }
    const kind = mediaKindOf(f);
    const stamp = new Date().toISOString().replace(/[-:T.Z]/g, '').slice(0, 14);
    const safeName = String(f.name || 'clip').replace(/[\\/:*?"<>|]/g, '_');
    const storageName = stamp + '-' + safeName;
    msg.textContent = '上传中：' + f.name;
    try {
      const [b64, dur] = await Promise.all([readFileBase64(f), probeDuration(f, kind)]);
      // 上传要按文件大小给足超时(默认 15s 对 20MB 不够); 这里 60s 起步, 按每 MB 2s 加
      const upTimeout = Math.max(60000, Math.round((f.size / (1024 * 1024)) * 2000) + 30000);
      const r = await postJson(api('space/files/upload'), {
        channelId: mediaSpaceId(), dir: '', name: storageName, data: b64
      }, upTimeout);
      if (!r.ok) { msg.textContent = `「${f.name}」上传失败：${r.json.error || '未知错误'}`; continue; }
      const rel = (r.json && r.json.path) || storageName;
      PENDING_MEDIA.push({
        kind, path: rel, name: f.name || storageName,
        size: (r.json && r.json.size) || f.size || 0,
        mime: f.type || '', dur: dur || 0, space: mediaSpaceId()
      });
      msg.textContent = '';
    } catch (e) {
      msg.textContent = `「${f.name}」上传失败：${(e && e.message) || e}`;
    }
  }
  renderMedia();
}

/* 文档 / 其他类附件(zip、没后缀的…): 与音视频同一条路 —— 先传公共空间,
   请求里只带相对路径 + kind:'doc'|'other'。模型吃不进它们, server 会把
   "有什么文件、在哪"写进 prompt, 让 agent 自己去 file_sync pull。 */
async function addOtherFiles(files) {
  const msg = $('msg');
  const all = Array.from(files || []).filter(Boolean);
  if (!all.length) return;
  for (const f of all) {
    if (PENDING_MEDIA.length >= MEDIA_COUNT_MAX) { msg.textContent = `最多 ${MEDIA_COUNT_MAX} 个附件`; break; }
    if (f.size > MEDIA_MAX) { msg.textContent = `「${f.name}」超过 24MB，传不了`; continue; }
    const kind = fileKindOf(f);           // 'doc' | 'other'
    const stamp = new Date().toISOString().replace(/[-:T.Z]/g, '').slice(0, 14);
    const safeName = String(f.name || 'file').replace(/[\\/:*?"<>|]/g, '_');
    const storageName = stamp + '-' + safeName;
    msg.textContent = '上传中：' + f.name;
    try {
      const b64 = await readFileBase64(f);
      const upTimeout = Math.max(60000, Math.round((f.size / (1024 * 1024)) * 2000) + 30000);
      const r = await postJson(api('space/files/upload'), {
        channelId: mediaSpaceId(), dir: '', name: storageName, data: b64
      }, upTimeout);
      if (!r.ok) { msg.textContent = `「${f.name}」上传失败：${r.json.error || '未知错误'}`; continue; }
      const rel = (r.json && r.json.path) || storageName;
      PENDING_MEDIA.push({
        kind, path: rel, name: f.name || storageName,
        size: (r.json && r.json.size) || f.size || 0,
        mime: f.type || '', dur: 0, space: mediaSpaceId()
      });
      msg.textContent = '';
    } catch (e) {
      msg.textContent = `「${f.name}」上传失败：${(e && e.message) || e}`;
    }
  }
  renderMedia();
}

function clearMedia() {
  PENDING_MEDIA = [];
  renderMedia();
}

/* 输入框内的附件条: 图片已是正文内联 chip, 这里只放其余文件(音频/视频/文档/其他)的图标块 */
function renderMedia() {
  const box = $('imgList');
  if (!box) return;
  if (!PENDING_MEDIA.length) {
    box.innerHTML = '';
    box.classList.add('hidden');
    return;
  }
  box.classList.remove('hidden');
  const imgs = '';
  const medias = PENDING_MEDIA.map((m, i) => {
    const meta = kindMeta(m.kind);
    return `
    <div class="cs-img cs-media">
      <div class="cs-media__ic">${meta.ico}</div>
      <button class="cs-img__x" type="button" data-delm="${i}" title="移除">×</button>
      <div class="cs-img__tip">${esc(m.name)}<br>${meta.name}${
        m.dur ? ' · ' + fmtDur(m.dur) : ''} · ${fmtBytes(m.size)}</div>
    </div>`;
  }).join('');
  box.innerHTML = imgs + medias;
}

/* ---------------- 待提交队列（纯网页缓存，不落服务端） ----------------
   任务执行中再点发送: 不直接 POST，先存这里；当前任务返回后自动依次提交。
   每项属于入队时的任务(owner): 切换任务只看当前任务的队列, 别的任务的不显示。
   每项可上移 / 编辑(撤销提交，文字回输入框) / 删除。 */
const SEND_QUEUE = [];
let SEND_QUEUE_SEQ = 0;
let SUBMIT_LOCK = false;
// 只看**当前选中任务**: 每个任务状态独立, 别的任务在跑不挡住当前这条的提交。
// 当前任务完成后, 终态帧把它更新为非 WORKING, 队列消费就能继续。
function queueRunning() {
  const cur = AG.sel ? taskById(AG.sel) : null;
  return !!(cur && isRunning(cur));
}
// 当前队列归属: 新建态(没选中任务)用空串, 不会入队(没任务在跑), 只用于过滤显示。
function queueOwner() { return AG.sel || ''; }
function visibleQueue() { return SEND_QUEUE.filter(q => q.owner === queueOwner()); }

function renderSendQueue() {
  const box = $('sendQueue');
  const list = $('sendQueueList');
  const count = $('sendQueueCount');
  if (!box || !list) return;
  const vis = visibleQueue();
  if (count) count.textContent = String(vis.length);
  box.classList.toggle('hidden', vis.length === 0);
  list.innerHTML = vis.map((q, i) => {
    const label = q.text || (q.images && q.images.length ? '[图片]'
      : (q.media && q.media.length ? '[附件]' : '(空)'));
    return '<div class="cs-queue__item" data-qi="' + q.id + '">'
      + '<span class="cs-queue__text" title="' + esc(label) + '">' + esc(label) + '</span>'
      + '<span class="cs-queue__ops">'
      + '<button type="button" class="cs-queue__op" data-qop="up" data-qi="' + q.id + '" title="上移" aria-label="上移"'
      + (i === 0 ? ' disabled' : '') + '>↑</button>'
      + '<button type="button" class="cs-queue__op" data-qop="edit" data-qi="' + q.id + '" title="撤销提交并编辑" aria-label="编辑">✎</button>'
      + '<button type="button" class="cs-queue__op" data-qop="del" data-qi="' + q.id + '" title="删除" aria-label="删除">🗑</button>'
      + '</span></div>';
  }).join('');
  list.querySelectorAll('[data-qop]').forEach(btn => {
    btn.onclick = (ev) => {
      ev.preventDefault(); ev.stopPropagation();
      const id = btn.dataset.qi;
      const op = btn.dataset.qop;
      const idx = SEND_QUEUE.findIndex(q => q.id === id);
      if (idx < 0) return;
      if (op === 'up') {
        if (idx > 0) { const it = SEND_QUEUE.splice(idx, 1)[0]; SEND_QUEUE.splice(idx - 1, 0, it); }
      } else if (op === 'del') {
        SEND_QUEUE.splice(idx, 1);
      } else if (op === 'edit') {
        // 撤销提交: 从队列取出, 文字/图片放回富文本输入框。
        // 队列里存的是已还原过的 item(text 里是 [图N], images 是按序的 dataUrl),
        // 重建 PENDING_IMGS 并把 [图N] 换回内联 chip。
        const it = SEND_QUEUE.splice(idx, 1)[0];
        PENDING_IMGS = (it.images || []).map(i => {
          const dataUrl = typeof i === 'string' ? i : i.dataUrl;
          return { name: randomImgName(), dataUrl, w: 0, h: 0, bytes: 0 };
        });
        const ta = $('fPrompt');
        if (ta) {
          ta.innerHTML = String(it.text || '').replace(/\[图(\d+)\]/g, (all, k) => {
            const im = PENDING_IMGS[Number(k) - 1];
            return im ? imgChipHtml(im, Number(k) - 1) : all;
          });
          ta.style.height = ''; ta.focus();
        }
        PENDING_MEDIA = (it.media || []).slice();     // 媒体文件已在公共空间, 放回待发即可
        renderImgs();
        if (COMPOSER) COMPOSER.grow();
        syncComposer();
      }
      renderSendQueue();
    };
  });
}

function enqueueSend(item, owner) {
  SEND_QUEUE.push(Object.assign({ id: 'q' + (++SEND_QUEUE_SEQ), owner: owner }, item));
  renderSendQueue();
  const box = $('sendQueue');
  if (box) box.open = true;
}

/* 某任务结束后调用(owner = 那条任务的 id): 只消费属于它的首项, 不碰别的任务的队列。 */
async function pumpSendQueue(owner) {
  const idx = SEND_QUEUE.findIndex(q => q.owner === owner);
  if (idx < 0 || SUBMIT_LOCK) return;
  // 若当前跑的不是这个 owner 的任务, 说明它已切走; 终态帧到来时该任务已结束, 直接发它的下一条。
  const q = SEND_QUEUE.splice(idx, 1)[0];
  renderSendQueue();
  await submitOne(q);
}

/* 真正把一条请求发出去(直接发送 / 队列消费都走这里)。
   item 是入队时快照的参数, 不用当前 UI 状态 —— 队列里每条保持提交时的模型/目录/会话。 */
async function submitOne(item) {
  const msg = $('msg');
  const ta = $('fPrompt');
  if (SUBMIT_LOCK) return false;
  SUBMIT_LOCK = true;
  ta.disabled = true; $('btnSend').disabled = true;
  msg.dataset.blocked = ''; msg.textContent = '已排队，等待 agent 接单…';

  let r = null, fail = '';
  // ⚠ 一定要 try/finally: 以前网络一抖(fetch 抛错), SUBMIT_LOCK 和"发送"按钮就永远回不来
  try {
    r = await sendMessage({
      agentId: item.agentId,
      prompt: item.text,
      images: (item.images || []).map(i => typeof i === 'string' ? i : i.dataUrl),
      media: item.media || [],
      modelName: item.modelName,
      taskId: item.taskId || '',
      contextId: item.contextId || '',
      rootDir: item.rootDir
    });
    if (!r.ok) fail = r.error || '下发失败';
    else noteRecentDir(item.agentId, item.rootDir);
  } catch (e) {
    if (window.console) console.warn('提交失败', e);
    if (e && e.name === 'AbortError')
      fail = '请求超时(15s)，检查网络或该 agent 是否在线';
    else if (typeof navigator !== 'undefined' && navigator.onLine === false)
      fail = '本机已离线';
    else
      fail = '连不上服务（server / agent 可能已停，或地址不通）';
  } finally {
    SUBMIT_LOCK = false;
    ta.disabled = false; $('btnSend').disabled = false;
  }
  if (!r || !r.ok) {
    syncComposer();
    msg.textContent = '下发失败：' + fail;
    if (window.JzUI) JzUI.toast('下发失败', 'fail');
    return false;
  }

  if (r.contextId) ctxMemSet(item.agentId, r.contextId);   // 同一 agent 的后续任务接着这条会话
  AG.ctx = r.contextId || '';
  msg.textContent = '';
  // 提交后不主动切视图(不改 AG.sel): 队列消费/后台任务/提交期间切走都不抢视图。
  // 但当前正在看的任务就是这条时(含新建态首次提交), 必须强制刷新详情 ——
  // 用户消息是提交时落盘的, 只 loadTasks 拉列表不会带回它; 以前 selectTask 会 loadChatDetail(force)。
  const viewId = AG.sel;
  if (!item.taskId && r.id) syncTaskUrl(r.id);   // 新建态: 哨兵 __new__ 换成真任务 id(首次选中)
  await loadTasks();
  if (r.id && (!viewId || viewId === r.id)) {
    await loadChatDetail(r.id, true);            // 强拉详情: 用户消息立刻出现在 chat view
    if (AG.sel === r.id) renderTask(true, 'bottom');
  }
  return true;
}

async function doSend() {
  const ta = $('fPrompt');
  const msg = $('msg');
  // 富文本编辑器里的内联 chip -> 按出现顺序收集 dataUrl, chip 换成 [图N] 给模型看。
  // (底层 JZAgent::request(text, images) 把文字和图片拆成两个 part, 文字里没编号它就只能猜。)
  const rich = richEditorText(ta);
  const split = splitImageMarkers(rich.text, rich.images);
  const text = split.text;
  const imgs = split.images;
  const media = PENDING_MEDIA.slice();
  // 只发附件不发字也允许（后端 images / media 都单独认）
  if (!text && !imgs.length && !media.length) {
    msg.textContent = '先写点要它做的事，或加一个附件';
    ta.focus(); return;
  }
  if (!AG.id) { msg.textContent = '还没有 agent'; return; }

  const item = {
    agentId: AG.id,
    text: text,
    images: imgs,
    media: media,
    modelName: selectedModel(),
    // 选中了哪条任务, 这一轮就追加到那条任务里(同一个 taskId, 聊天区连续);
    // 没选(=新建)就照旧开一条新任务, 沿用本机记着的上次会话。
    taskId: AG.sel || '',
    contextId: AG.sel ? '' : ctxMem(AG.id),
    rootDir: workdir()
  };

  // 有任务在跑 / 正在发: 只缓存到网页队列, 不直接 POST。当前任务返回后自动依次提交。
  if (queueRunning() || SUBMIT_LOCK) {
    enqueueSend(item, queueOwner());
    ta.innerHTML = ''; ta.style.height = '';
    clearImgs();
    clearMedia();
    msg.textContent = '已加入队列，当前任务返回后自动提交';
    if (window.JzUI) JzUI.toast('已加入队列', 'ok');
    return;
  }

  // 立刻发送
  const ok = await submitOne(item);
  if (ok) {
    ta.innerHTML = ''; ta.style.height = '';
    clearImgs();                                 // 附件已经随请求发出去了, 清空待发队列
    clearMedia();
    ta.focus();
  }
}

/* ---- 上下文窗口（任务卡片圆环用） ----
   默认模型来自 /api/agent 的 info.modelName; info.modelWindows 是 模型名 -> 窗口。 */
function modelContextWindow(name) {
  const info = AG.info || {};
  return Number((info.modelWindows || {})[name || ''] || 0) || 0;
}

/* ---- 模型选择 ----
   默认模型来自 /api/agent 的 info.modelName; 候选来自 info.modelList(llm.models),
   旧版只下发 modelWindows 时用它的键兜底。选中只存本机并发在每条任务上。 */
function selectedModel() { return MODEL_MEM; }
function modelOptions() {
  const info = AG.info || {};
  const opts = [];
  if (info.modelName) opts.push(String(info.modelName));
  let list = Array.isArray(info.modelList) ? info.modelList.slice() : [];
  if (!list.length && info.modelWindows && typeof info.modelWindows === 'object')
    list = Object.keys(info.modelWindows);
  list.forEach((n) => {
    n = String(n || '').trim();
    if (n && opts.indexOf(n) < 0) opts.push(n);
  });
  const saved = selectedModel();
  if (saved && opts.indexOf(saved) < 0) opts.push(saved);
  return opts;
}
function closeModelMenu() {
  const menu = $('modelMenu'), btn = $('btnModel');
  if (menu) menu.classList.add('hidden');
  if (btn) btn.setAttribute('aria-expanded', 'false');
}
function renderModel() {
  const label = $('modelLabel');
  if (!label) return;
  const saved = selectedModel();
  const def = (AG.info && AG.info.modelName) || '';
  const picked = saved || def;
  label.textContent = picked || '默认模型';
  label.title = saved ? ('本次任务: ' + saved) : (def ? ('默认: ' + def) : '未配置模型');
  const menu = $('modelMenu');
  if (!menu) return;
  const item = (name, text) => '<button type="button" class="model-item'
    + (name === saved ? ' is-on' : '') + '" data-model="' + esc(name) + '" role="menuitem">'
    + esc(text) + (name === saved ? '<span class="model-item__on">✓</span>' : '') + '</button>';
  menu.innerHTML = item('', '默认（跟随配置）') + modelOptions().map(n => item(n, n)).join('');
  menu.querySelectorAll('.model-item').forEach((b) => {
    b.onclick = (ev) => { ev.stopPropagation(); chooseModel(b.dataset.model || ''); };
  });
}
function chooseModel(name) {
  MODEL_MEM = (name || '').trim();
  closeModelMenu();
  renderModel();
}
function toggleModelMenu(ev) {
  if (ev && ev.stopPropagation) ev.stopPropagation();
  const menu = $('modelMenu'), btn = $('btnModel');
  if (!menu || !btn) return;
  const open = menu.classList.contains('hidden');
  menu.classList.toggle('hidden', !open);
  btn.setAttribute('aria-expanded', open ? 'true' : 'false');
}

/* ---- 设置弹窗: Goal ----
   输入目标 + 最大迭代次数, 保存后立刻下发一条任务开始跑。
   "持续运行"直接复用 cli 的 verify(LLM sub-agent 模式):
     - verifyMode='llm' 让 cli 每轮结束后用 JZVerifySubAgent 独立验收(默认契约, 不传 verifyPrompt);
       未通过会把"理由 + 改进建议"喂回 agent 继续改下一轮, 直到 passed=true。
     - maxVerifyRounds = 最大迭代次数, 达到仍未通过则任务以失败收尾。
   Goal 一律不记忆: 每次打开弹窗目标都是空的, 迭代次数是默认值(10)。
   老版本曾把上次填的内容存在本机 localStorage 和服务端用户设置里, 打开弹窗时清掉。 */
function setGoalMsg(text) {
  const el = $('goalMsg') || $('msg');
  if (el) el.textContent = text || '';
}
/* 清掉老版本留下的"上次 Goal"记录(本机 + 服务端用户设置), 以后不再记任何东西。
   清不掉也无所谓: 本弹窗本来就不读这些值。 */
async function purgeGoalSaved() {
  lsSet(GOAL_LS_KEY_OLD, ''); lsSet(GOAL_MAX_LS_KEY_OLD, '');
  try {
    await loadUserSettings();
    const d = USER_SETTINGS.data || {};
    if (GOAL_SETTING_OLD in d) await saveUserSetting(GOAL_SETTING_OLD, null, true);
    if (GOAL_MAX_SETTING_OLD in d) await saveUserSetting(GOAL_MAX_SETTING_OLD, null, true);
  } catch (e) { /* 服务端清不掉就算了 */ }
}
/* Goal 弹窗的模型下拉: 候选与主界面一致, 默认跟随当前所选(不另存, 一次填一次用) */
function renderGoalModelOptions() {
  const sel = $('fGoalModel');
  if (!sel) return;
  const saved = selectedModel();
  sel.innerHTML = [''].concat(modelOptions()).map(n =>
    '<option value="' + esc(n) + '"' + (n === saved ? ' selected' : '') + '>'
    + (n ? esc(n) : '默认（跟随配置）') + '</option>').join('');
}
async function openSettings() {
  const dlg = $('dlgSettings');
  const fGoal = $('fGoal');
  const fMax = $('fGoalMaxIter');
  setGoalMsg('');
  // 每次都从空白开始: 不回填上次的目标, 迭代次数用默认值
  if (fGoal) fGoal.value = '';
  if (fMax) fMax.value = String(GOAL_MAX_DEFAULT);
  renderGoalModelOptions();
  if (typeof dlg.showModal === 'function') { if (!dlg.open) dlg.showModal(); }
  else dlg.setAttribute('open', '');
  purgeGoalSaved();   // 顺手删老版本记录(不阻塞弹窗)
}
function closeSettings() {
  const dlg = $('dlgSettings');
  if (typeof dlg.close === 'function') dlg.close(); else dlg.removeAttribute('open');
}
let GOAL_LOCK = false;
async function saveSettings() {
  const fGoal = $('fGoal');
  const fMax = $('fGoalMaxIter');
  const fModel = $('fGoalModel');
  const goal = fGoal ? fGoal.value.trim() : '';
  if (!goal) { setGoalMsg('请先填写 Goal 目标'); if (fGoal) fGoal.focus(); return; }
  if (!AG.id) { setGoalMsg('还没有选中 agent'); return; }
  const n = fMax ? parseInt(fMax.value, 10) : GOAL_MAX_DEFAULT;
  if (!isFinite(n) || n < 1) { setGoalMsg('最大迭代次数必须是 >= 1 的整数'); if (fMax) fMax.focus(); return; }
  const maxIter = Math.min(n, 100);
  if (GOAL_LOCK) return;
  GOAL_LOCK = true;
  const btn = $('btnSetSave');
  if (btn) btn.disabled = true;
  // Goal 目标和迭代次数都不保存(一次填一次用), 直接下发任务
  try {
    // Goal 继续本任务: 有选中任务就追加到它(不新建), 新建态才开新任务。
    const r = await sendMessage({
      agentId: AG.id,
      prompt: goal,
      modelName: fModel ? (fModel.value || '').trim() : selectedModel(),
      verifyMode: 'llm',
      maxVerifyRounds: maxIter,
      rootDir: workdir(),
      taskId: AG.sel || '',
      contextId: AG.sel ? '' : ctxMem(AG.id)
    });
    if (!r.ok) {
      setGoalMsg('启动 Goal 失败：' + (r.error || '下发失败'));
      if (window.JzUI) JzUI.toast('启动 Goal 失败', 'fail');
      return;
    }
    closeSettings();
    const msg = $('msg');
    if (msg) msg.textContent = '';
    if (window.JzUI) JzUI.toast('Goal 已启动（最多 ' + maxIter + ' 次迭代）', 'ok');
    // 与提交一致: 不主动切视图; 新建态把哨兵换成真任务 id(首次选中)
    if (!AG.sel && r.id) syncTaskUrl(r.id);
    await loadTasks();
  } catch (e) {
    setGoalMsg('启动 Goal 失败：' + ((e && e.message) || e));
    if (window.JzUI) JzUI.toast('启动 Goal 失败', 'fail');
  } finally {
    GOAL_LOCK = false;
    if (btn) btn.disabled = false;
  }
}

/* ---- 主区 tab ----
   「对话」常驻且不可关; 点左侧文件树里的文件就多开一个, 标题是文件名。
   tab 内容存在对象里, 切回来直接塞进 DOM —— chat 那一屏的 DOM **从不销毁**
   (几十条消息、滚动位置、正在拼的流式文本都在里面), 重建一次就全废了。 */
/* 这一屏叫「会话」: 它本质就是一次和 agent 的会话(多轮指令 + 它的思考/工具/回复),
   「对话」太口语, 「任务」又只剩派活那一下, 丢了来回交流的意思。
   为了不重名, 侧栏那个列队列表的视图改叫「任务」—— 那里面本来就是一条条任务。 */
const ED = { list: [{ id: 'chat', kind: 'chat', title: '会话' }], act: 'chat' };
const edById = (id) => ED.list.filter(t => t.id === id)[0];
const edFileId = (p) => 'f:' + p;

function renderTabs() {
  const box = $('tabs');
  if (!box) return;
  box.innerHTML = ED.list.map(t => `<button class="jz-tab${t.id === ED.act ? ' is-active' : ''}"
      type="button" data-tab-id="${esc(t.id)}" title="${esc(t.path || t.title)}"
      ><span class="tab__t">${esc(t.title)}</span>${t.kind === 'chat' ? ''
        : `<span class="tab__x" data-close="${esc(t.id)}" title="关闭">×</span>`}</button>`).join('');
  box.querySelectorAll('button[data-tab-id]').forEach(b => {
    b.onclick = (ev) => {
      const x = ev.target && ev.target.closest ? ev.target.closest('[data-close]') : null;
      if (x) { ev.stopPropagation(); closeTab(x.getAttribute('data-close')); return; }
      activateTab(b.getAttribute('data-tab-id'));
    };
  });
  ensureTabCtxDelegate(box);
}
/* tab 右键菜单: 委托到 #tabs 上一次绑定, renderTabs 重建后无需重绑 */
function ensureTabCtxDelegate(box) {
  if (box.__jzCtx) return;
  box.__jzCtx = true;
  box.addEventListener('contextmenu', (e) => {
    const b = e.target.closest && e.target.closest('button[data-tab-id]');
    if (!b) return;
    showTabCtxMenu(e, b.getAttribute('data-tab-id'));
  });
}
function activateTab(id) {
  const t = edById(id) || ED.list[0];
  ED.act = t.id;
  // 两个内容区互斥: 对话 / 文件
  VIEW.querySelectorAll('.pane').forEach(p => {
    const on = t.kind === 'chat' ? p.dataset.pane === 'chat' : p.dataset.pane === 'preview';
    p.classList.toggle('hidden', !on);
  });
  if (t.kind === 'file') paintFileTab(t);
  renderTabs();
  // 手机: 代码预览去掉会话顶栏, 顶部只留面包屑 + 返回目录
  if (IS_MOBILE) document.body.classList.toggle('in-preview', t.kind === 'file');
}
function closeTab(id) {
  const i = ED.list.findIndex(t => t.id === id);
  if (i < 0 || ED.list[i].kind === 'chat') return;      // 对话不给关
  ED.list.splice(i, 1);
  if (ED.act === id) activateTab((ED.list[i] || ED.list[i - 1] || ED.list[0]).id);
  else renderTabs();
}
/* 关掉除 keepId 外的所有文件 tab(会话 tab 常驻); keepId 为空 = 关全部 */
function closeFileTabsExcept(keepId) {
  const next = ED.list.filter(t => t.kind === 'chat' || t.id === keepId);
  if (next.length === ED.list.length) return;
  ED.list = next;
  if (ED.act !== 'chat' && !next.some(t => t.id === ED.act))
    activateTab((next[next.length - 1] || next[0]).id);
  else renderTabs();
}
/* 工作区/agent 换了: 文件 tab 是全局的, 留着会把上一个工作区的内容继续显示。
   对话 tab 常驻, 文件 tab 全关并回到会话 —— 和 IDE 切 workspace 的预期一致。 */
function closeFileTabs() {
  const had = ED.list.some(t => t.kind === 'file');
  if (!had) return false;
  ED.list = ED.list.filter(t => t.kind === 'chat');
  const pp = $('prevPath'), meta = $('prevMeta'), body = $('prevBody');
  if (pp) { pp.textContent = ''; pp.title = ''; }
  if (meta) meta.textContent = '';
  if (body) body.innerHTML = '';
  if (ED.act !== 'chat') activateTab('chat');
  else renderTabs();
  return true;
}
/* 删除文件/目录后, 关掉对应已打开的文件 tab(目录递归关掉其下所有文件 tab)。
   路径统一分隔符并去尾部斜杠, 大小写不敏感(与 Windows 工作区路径语义一致)。 */
function closeFileTabsForPath(path, isDir) {
  const norm = (p) => String(p || '').replace(/\\/g, '/').replace(/\/+$/, '').toLowerCase();
  const target = norm(path);
  if (!target) return false;
  const doomed = ED.list.filter(t => {
    if (t.kind !== 'file' || !t.path) return false;
    const p = norm(t.path);
    return p === target || (isDir && p.indexOf(target + '/') === 0);
  });
  if (!doomed.length) return false;
  const ids = new Set(doomed.map(t => t.id));
  ED.list = ED.list.filter(t => !ids.has(t.id));
  if (ids.has(ED.act)) activateTab((ED.list[ED.list.length - 1] || ED.list[0]).id);
  else renderTabs();
  return true;
}
/* 语法高亮: 语言按扩展名给, **不用** hljs 的自动检测 —— 它会把 .h 猜成 C、
   短 Python 猜成 Ruby, 这些文件恰恰是我们天天看的。 */
const HLJS_LANG = {
  js: 'javascript', mjs: 'javascript', cjs: 'javascript', jsx: 'javascript',
  ts: 'typescript', tsx: 'typescript',
  cpp: 'cpp', cc: 'cpp', cxx: 'cpp', hpp: 'cpp', hh: 'cpp', h: 'cpp', inl: 'cpp',
  c: 'c',
  py: 'python', pyw: 'python',
  json: 'json', css: 'css', scss: 'scss', less: 'less',
  html: 'xml', htm: 'xml', xml: 'xml', svg: 'xml', vue: 'xml',
  md: 'markdown', markdown: 'markdown',
  sh: 'bash', bash: 'bash', zsh: 'bash', bat: 'dos', cmd: 'dos', ps1: 'powershell',
  yml: 'yaml', yaml: 'yaml', toml: 'ini', ini: 'ini', conf: 'ini',
  sql: 'sql', go: 'go', rs: 'rust', java: 'java', lua: 'lua', php: 'php', rb: 'ruby',
};
/* 超过这个尺寸就不高亮: hljs 是同步的, 几百 KB 的文件会明显卡住切 tab */
const HLJS_MAX = 200 * 1024;

function fileExt(path) {
  const s = String(path || '');
  const i = s.lastIndexOf('.');
  return i < 0 ? '' : s.slice(i + 1).toLowerCase();
}

/* 行号: 在每行开头插一个 <span class="prev-ln">, 数字由 CSS 计数器打出来。
   为什么不用"按行 split 再包一层": hljs 的 token <span> 会跨行(多行字符串/注释),
   按文本切会切断标签, 结构就烂了。插占位 span 不碰已有标签, 安全。 */
function withLineNumbers(html) {
  const s = String(html || '').replace(/\r\n/g, '\n');
  return '<span class="prev-ln"></span>' + s.split('\n').join('\n<span class="prev-ln"></span>');
}

function paintFileTab(t) {
  const pp = $('prevPath');
  const meta = $('prevMeta');
  const body = $('prevBody');
  const copy = $('btnPrevCopy');
  if (pp) { pp.textContent = relPath(t.path); pp.title = t.path; }
  if (meta) meta.textContent = t.note || '';
  if (body) {
    // 无法预览(二进制/读取失败): 提示直接居中显示在预览正文区, 不再挤在顶栏 meta
    if (t.notice) {
      body.classList.add('is-empty');
      body.classList.remove('hljs');
      body.innerHTML = `<div class="jz-empty">${esc(t.notice)}</div>`;
    } else {
      body.classList.remove('is-empty');
      // 行号列宽度 = 最长行号的位数(单位 ch): 800 行就别按 4 位数的宽度留白
      const whole = String(t.text || '').replace(/\r\n/g, '\n').split('\n').length;
      body.style.setProperty('--ln-w', Math.max(2, String(whole).length) + 'ch');
      const lang = HLJS_LANG[fileExt(t.path)];
      if (window.hljs && lang && t.text && t.text.length <= HLJS_MAX) {
        // hljs 自己会把 <>& 转义掉, 这里可以直接 innerHTML; 语言名来自白名单
        body.innerHTML = withLineNumbers(
          hljs.highlight(t.text, { language: lang, ignoreIllegals: true }).value);
        body.classList.add('hljs');
      } else {
        body.innerHTML = withLineNumbers(esc(t.text || ''));
        body.classList.remove('hljs');
      }
    }
  }
  if (copy) copy.disabled = !t.text || !!t.notice;
}
/* ---- 新建文件夹 / 新建文件 ----
   边界在服务端判(与 cli 的区域模型一致: 工作区可写、外面只读) —— server 不知道
   网页当前切到哪个目录(那是浏览器的 localStorage), 所以 root 由这里带上去。 */
const NEW = { mode: 'create', dir: '', kind: 'dir', path: '' };

// 头部按钮用当前选中项定层级: 没选中 = 顶层; 选中目录 = 该目录; 选中文件 = 它的父目录。
// 右键菜单仍传 CTX.path(菜单只会对目录显示"新建")。
function newTargetDir() {
  const p = FS.sel || '';
  if (!p) return FS.root || workdir();   // 顶层也要给服务端一个绝对目录, 空串会被当缺参
  return FS.selIsDir ? p : dirOf(p);
}

function openNewDlg(kind, dir) {
  const dlg = $('dlgNew');
  if (!dlg) return;
  NEW.mode = 'create';
  NEW.dir = (dir === undefined) ? CTX.path : dir;
  NEW.kind = kind;
  const isDir = kind === 'dir';
  $('dlgNewTitle').textContent = isDir ? '新建文件夹' : '新建文件';
  $('lblNewName').textContent = isDir ? '文件夹名' : '文件名';
  // 顶层时 NEW.dir 就是工作区根, relPath 返回 "." —— 别显示"在 . 下创建"
  const where = NEW.dir ? relPath(NEW.dir) : '';
  $('newNote').textContent = (!where || where === '.')
    ? '在工作区根目录创建'
    : '在 ' + where + ' 下创建';
  const inp = $('fNewName');
  inp.value = '';
  inp.placeholder = isDir ? '例如 components' : '例如 notes.md';
  if (typeof dlg.showModal === 'function') { if (!dlg.open) dlg.showModal(); }
  else dlg.setAttribute('open', '');
  setTimeout(() => inp.focus(), 30);
}

/* 重命名: 复用同一个输入框, 预填当前名字(不用 prompt —— 它会被拦、样式也不受控) */
function openRenameDlg(path) {
  const dlg = $('dlgNew');
  if (!dlg) return;
  NEW.mode = 'rename';
  NEW.path = path;
  $('dlgNewTitle').textContent = '重命名';
  $('lblNewName').textContent = '新名字';
  $('newNote').textContent = relPath(path);
  const inp = $('fNewName');
  inp.value = baseName(path);
  inp.placeholder = '新名字';
  if (typeof dlg.showModal === 'function') { if (!dlg.open) dlg.showModal(); }
  else dlg.setAttribute('open', '');
  setTimeout(() => { inp.focus(); inp.select(); }, 30);
}

function closeNewDlg() {
  const dlg = $('dlgNew');
  if (!dlg) return;
  if (typeof dlg.close === 'function') { if (dlg.open) dlg.close(); }
  else dlg.removeAttribute('open');
}

/* 路径的父目录(前端侧, 与服务端 parentDirOf 同规则) */
function dirOf(p) {
  const s = String(p || '').replace(/\\/g, '/').replace(/\/+$/, '');
  const i = s.lastIndexOf('/');
  if (i < 0) return '';
  if (i === 2 && s[1] === ':') return s.slice(0, 3);
  return s.slice(0, i) || '/';
}

/* 作废某个目录的缓存再重画(增删改之后都要走一遍, 否则树上还是旧的) */
async function refreshTreeDir(dir) {
  if (dir) {
    delete FS.nodes[dir];
    await fsLoad(dir);
  }
  fsRender();
}

/* 工作区文件变更统一走 /api/fs/op: rename/delete/copy/move 只换 op 字段。
   远端 agent 也是同一个 fsReq 包(op 字段), 不为每种动作新增协议。 */
async function fsChange(op, fields) {
  const body = Object.assign({ agentId: AG.id, root: workdir(), op: op }, fields || {});
  return postJson(api('fs/op'), body);
}

async function submitNew() {
  const inp = $('fNewName');
  const name = (inp.value || '').trim();
  if (!name) {
    if (window.JzUI) JzUI.toast('名字不能为空', 'warn');
    inp.focus();
    return;
  }
  const btn = $('btnNewOk');
  btn.disabled = true;
  try {
    if (NEW.mode === 'rename') {
      const old = NEW.path;
      const r = await fsChange('rename', { path: old, name: name });
      if (!r.ok) {
        if (window.JzUI) JzUI.toast((r.json && r.json.error) || '重命名失败', 'fail');
        return;
      }
      closeNewDlg();
      FS.sel = (r.json && r.json.path) || old;
      await refreshTreeDir(dirOf(old));
      if (window.JzUI) JzUI.toast('已重命名为 ' + name, 'ok');
      return;
    }
    const parent = NEW.dir;
    const kind = NEW.kind;
    const r = await postJson(api('fs/create'), {
      agentId: AG.id, root: workdir(), dir: parent, name: name, kind: kind,
    });
    if (!r.ok) {
      if (window.JzUI) JzUI.toast((r.json && r.json.error) || '创建失败', 'fail');
      return;
    }
    closeNewDlg();
    const made = (r.json && r.json.path) || (parent + '/' + name);
    // 父目录缓存作废再重载并展开; 新建的是目录就顺手展开它, 不展开会以为没建成
    FS.open[parent] = true;
    delete FS.nodes[parent];
    await fsLoad(parent);
    if (kind === 'dir') {
      FS.open[made] = true;
      await fsLoad(made);
    }
    fsRender();
    if (window.JzUI) JzUI.toast('已创建 ' + name, 'ok');
  } catch (e) {
    if (window.JzUI) JzUI.toast('操作失败：' + (e && e.message ? e.message : e), 'fail');
  } finally {
    btn.disabled = false;
  }
}

/* 删除: 目录是**递归**删, 所以必须确认; 工作区根目录服务端也不让删 */
async function deleteEntry(path, isDir) {
  const name = baseName(path);
  const what = isDir ? ('目录「' + name + '」及其全部内容') : ('文件「' + name + '」');
  let ok = false;
  if (window.JzUI && JzUI.confirm) {
    ok = await JzUI.confirm('确定删除' + what + '？此操作不可撤销。',
                            { title: '删除', danger: true, okText: '删除' });
  } else {
    ok = window.confirm('确定删除' + what + '？');
  }
  if (!ok) return;
  try {
    const r = await fsChange('delete', { path: path });
    if (!r.ok) {
      if (window.JzUI) JzUI.toast((r.json && r.json.error) || '删除失败', 'fail');
      return;
    }
    FS.sel = '';
    delete FS.open[path];
    closeFileTabsForPath(path, isDir);
    await refreshTreeDir(dirOf(path));
    if (window.JzUI) JzUI.toast('已删除 ' + name, 'ok');
  } catch (e) {
    if (window.JzUI) JzUI.toast('删除失败：' + (e && e.message ? e.message : e), 'fail');
  }
}

/* 复制/剪切只记录一个条目(当前没有多选), 粘贴时由服务端按 path+dir 执行 copy/move。
   剪贴板带 agent/root, 切到别的 agent/工作区就不认, 免得把路径粘到错误的机器上。 */
function clipEntry(path, mode) {
  if (!path) { if (window.JzUI) JzUI.toast('先选一个文件或文件夹', 'warn'); return; }
  FS.clip = { path: path, mode: mode === 'move' ? 'move' : 'copy',
              agentId: AG.id, root: workdir() };
  if (window.JzUI) JzUI.toast((mode === 'move' ? '已剪切 ' : '已复制 ') + baseName(path), 'ok');
}

function clipReady() {
  const c = FS.clip;
  return !!(c && c.path && c.agentId === AG.id && c.root === workdir());
}

async function pasteInto(dir) {
  const c = FS.clip;
  if (!clipReady()) { if (window.JzUI) JzUI.toast('剪贴板里没有当前工作区的项目', 'warn'); return; }
  const dst = dir || workdir();
  if (!dst) { if (window.JzUI) JzUI.toast('先选一个目标文件夹', 'warn'); return; }
  const src = c.path;
  const name = baseName(src);
  try {
    const r = await fsChange(c.mode, { path: src, dir: dst, name: name });
    if (!r.ok) {
      if (window.JzUI) JzUI.toast((r.json && r.json.error) || '粘贴失败', 'fail');
      return;
    }
    const made = (r.json && r.json.path) || (dst + '/' + name);
    if (c.mode === 'move') {
      delete FS.open[src];
      FS.sel = '';
      FS.clip = null;
      delete FS.nodes[dirOf(src)];
      await fsLoad(dirOf(src));
    }
    delete FS.nodes[dst];
    await fsLoad(dst);
    fsRender();
    if (window.JzUI) JzUI.toast((c.mode === 'move' ? '已移动 ' : '已复制 ') + name, 'ok');
  } catch (e) {
    if (window.JzUI) JzUI.toast('粘贴失败：' + (e && e.message ? e.message : e), 'fail');
  }
}

/* 点文件树里的文件: 已经开着就切过去, 没开过才新建一个 tab */
async function openFileTab(path) {
  const id = edFileId(path);
  if (edById(id)) { activateTab(id); if (IS_MOBILE) setWorkspaceView('preview'); return; }
  const seg = String(path).replace(/[\\/]+$/, '').split(/[\\/]/);
  const t = { id, kind: 'file', path, title: seg[seg.length - 1] || path, text: '', note: '读取中…' };
  ED.list.push(t);
  activateTab(id);
  if (IS_MOBILE) setWorkspaceView('preview');   // 手机: 切到代码预览, 三段仍高亮「文件」
  await loadFileTab(t);
}

/* 真正去服务端读文件内容: 首次打开和 fileWatch 命中后的重读都走这里。
   重读期间保持旧 t.text 不动, 失败只改 note —— 不闪白屏。 */
async function loadFileTab(t) {
  const id = t.id;
  const show = () => { if (ED.act === id) paintFileTab(t); };
  let r = null;
  try {
    r = await fetchT(api('fs/raw') + '?path=' + encodeURIComponent(t.path) +
      (AG.id ? '&agentId=' + encodeURIComponent(AG.id) : ''), null, 15000);
  }
  catch (e) { t.notice = '读取失败：' + netReason(e); t.note = ''; show(); return; }
  if (!r || !r.ok) {
    let msg = 'HTTP ' + (r ? r.status : '?');
    try { msg = await r.text(); } catch (e) {}
    t.notice = msg; t.note = ''; show(); return;
  }
  const size = Number(r.headers.get('X-File-Size') || 0);
  const bytes = new Uint8Array(await r.arrayBuffer());
  const dec = decodeBytes(bytes);
  if (dec.binary) {
    t.note = `BINARY · ${fmtSize(size)}`;    // 和非二进制一样: <标签> · <大小> 放标题栏 meta
    t.notice = '二进制文件，不支持预览';     // 正文只显示不支持
    show(); return;
  }
  t.notice = '';
  t.text = dec.text;
  const truncated = size > bytes.length;
  t.note = `${dec.encoding.toUpperCase()} · ${fmtSize(size)}`
    + (truncated ? ' · 已截断（只显示前 1MB）' : '');
  show();
}

/* cli 报上来的 path 是相对工作区 root 的; 把已打开 tab 也折成相对路径再比对,
   命中的才重读, 不相关的 tab 不去打扰。只统一分隔符, 大小写原样保留。 */
function reloadChangedFileTabs(dir, changes) {
  const norm = (p) => String(p || '').replace(/\\/g, '/').replace(/\/+$/, '');
  const base = norm(dir);
  const relOf = (p) => (base && p.indexOf(base + '/') === 0) ? p.slice(base.length + 1) : p;
  const changed = {};
  (changes || []).forEach(c => {
    const p = norm(c && c.path);
    if (p) changed[relOf(p)] = true;
  });
  ED.list.forEach(t => {
    if (t.kind !== 'file' || !t.path) return;
    if (changed[relOf(norm(t.path))]) loadFileTab(t);
  });
}

/* 点弹窗背景关闭: 必须"按在背景 + 抬在背景"才算。
   只判 click 的 target 不够 —— 在弹窗里框选文字、把鼠标拖到外面再松开时,
   click 会被派发到"按下/抬起的共同祖先"(也就是 dialog 本身), 弹窗就被误关了。 */
function bindBackdropClose(dlg, closeFn) {
  if (!dlg) return;
  let downOnBackdrop = false;
  dlg.addEventListener('mousedown', (e) => { downOnBackdrop = (e.target === dlg); });
  dlg.addEventListener('click', (e) => {
    if (downOnBackdrop && e.target === dlg) closeFn();
    downOnBackdrop = false;
  });
}

/* 绑定 onclick 的 null 安全版本: 少一个元素不该把整页初始化打断
   (之前 btnVerify 被误删, 直接抛 TypeError, 后面所有绑定都没跑) */
function on(id, fn) {
  const el = $(id);
  if (el) el.onclick = fn;
  return el;
}

function initChatPage() {
  // 回车/点击发送统一由 JZ.composer 绑定, 这里不再单独 on('btnSend')
  on('btnJumpLatest', jumpToLatest);
  const threadBox = $('thread');
  if (threadBox) threadBox.addEventListener('scroll', updateJumpLatest, { passive: true });
  // 被截断的事件(内容过大): 点一行就按 seq 取回那一条完整内容
  document.addEventListener('click', (ev) => {
    const el = ev.target && ev.target.closest ? ev.target.closest('.cs-load') : null;
    if (!el) return;
    const seq = Number(el.getAttribute('data-seq'));
    if (AG.sel && seq) loadFullEvent(AG.sel, seq);
  });
  on('btnSettings', openSettings);
  // 网页提交验证链路临时下线: 验证标记已隐藏, 不再绑定点击
  // on('btnVerify', openSettings);
  on('btnSetSave', saveSettings);
  on('btnSetClose', closeSettings);
  bindBackdropClose($('dlgSettings'), closeSettings);

  // 工作目录选择(仿 VSCode Quick Open: 输入即筛选, ↑↓/Enter/Esc)
  on('btnDirUse', useDirDlg);
  const fDirPath = $('fDirPath');
  if (fDirPath) {
    fDirPath.addEventListener('input', () => {
      clearTimeout(DIR_TIMER);
      DIR_TIMER = setTimeout(refreshDirPick, 160);
    });
    fDirPath.addEventListener('keydown', (e) => {
      if (e.isComposing || e.keyCode === 229) return;   // 输入法组字中的回车不算
      if (e.key === 'ArrowDown') { e.preventDefault(); moveDirSel(1); return; }
      if (e.key === 'ArrowUp') { e.preventDefault(); moveDirSel(-1); return; }
      if (e.key !== 'Enter') return;
      e.preventDefault();
      // 回车 = 进入(与点击一致); 确认只走顶部按钮
      const it = DIR_ITEMS[DIR_SEL];
      dirPickEnter(it ? it.path : DIR_CUR);
    });
  }
  bindBackdropClose($('dlgDir'), closeDirDlg);
  on('btnDirCancel', closeDirDlg);      // 全屏后点不到 backdrop, 需要显式取消

  // Activity Bar: 文件 / 主机 / 会话
  VIEW.querySelectorAll('#rail .rail-btn[data-view]').forEach(b => {
    b.onclick = () => setSideView(b.dataset.view);
  });
  JZ.splitter({        // 侧栏宽度可拖(与群聊/管理台同一个组件)
    bar: $('agSplitter'), host: $('app'), cssVar: '--ag-side-w', target: $('agSide'),
    min: 200, max: 560, key: 'jz.sidew'
  });
  // rail 底部的 ⚙ 先只占位: 功能待定(设置目前仍从输入区上方的「⚙ 设置」进)
  on('railSettings', null);
  on('btnFsRefresh', () => fsEnter(true));
  on('btnSideCollapse', () => { FS.collapsed = !FS.collapsed; fsApplyCollapse(); });
  on('btnFsCollapse', () => { FS.open = {}; fsRender(); });
  on('btnPrevCopy', () => {
    const t = edById(ED.act);
    if (!t || !t.text || !navigator.clipboard) return;
    navigator.clipboard.writeText(t.text)
      .then(() => { if (window.JzUI) JzUI.toast('已复制', 'ok'); })
      .catch(() => {});
  });

  // 与群聊页共用同一个输入框控件: Enter 发送 / Ctrl+Enter 换行 /
  // 输入法组字不误发 / 自动增高 / 上传文件(下拉按钮、粘贴截图、拖拽)全在 JZ.composer 里。
  // 类型菜单(图片/音频/视频/文档/其他)的 DOM 由 JZ.fileMenuHtml() 生成, 与群聊页一致。
  const upPick = $('upPick');
  if (upPick) upPick.innerHTML = JZ.fileMenuHtml();
  COMPOSER = JZ.composer({
    root: VIEW.querySelector('.jz-composer.cs-composer'),
    input: $('fPrompt'),
    send: $('btnSend'),
    file: $('fUp'),
    imgList: $('imgList'),
    rich: true,
    placeholder: IS_MOBILE ? '说点什么…（点发送）' : '说一下要它做什么，Enter 发送',
    enterToSend: !IS_MOBILE,          // 手机输入法: Enter 只换行, 点按钮发送
    onSend: doSend,
    onFiles: (files) => {
      // 拖进来/粘贴/下拉选进来的可能是任一类文件 —— 按 MIME 分流:
      //   图片 → data URL(喂多模态模型看图)
      //   音频/视频 → 先传公共空间, 请求里只带相对路径
      //   文档 / 其他(zip、没后缀的…) → 认不出类型也照样收下, 不再挑
      const all = Array.from(files || []);
      const imgs = all.filter(f => f && /^image\//.test(f.type || ''));
      const medias = all.filter(f => f && !!mediaKindOf(f));
      const rest = all.filter(f => f && !/^image\//.test(f.type || '') && !mediaKindOf(f));
      if (imgs.length) addImageFiles(imgs);
      if (medias.length) addMediaFiles(medias);
      if (rest.length) addOtherFiles(rest);
      if (!imgs.length && !medias.length && !rest.length) {
        const msg = $('msg');
        if (msg) msg.textContent = '没有收到文件';
      }
    },
    // 粘贴的图片内联到光标处(不进上方缩略图条) —— 见 pasteImageInline
    onPasteImg: (file, done) => pasteImageInline(file, done),
    onDelImg: (i) => { PENDING_IMGS.splice(i, 1); renderImgs(); }
  });

  // 附件缩略块上的 × (媒体/文档块与图片的 data-del 分开: data-delm)
  (function () {
    const box = $('imgList');
    if (box) {
      box.addEventListener('click', (ev) => {
        const b = ev.target && ev.target.closest ? ev.target.closest('[data-delm]') : null;
        if (!b) return;
        PENDING_MEDIA.splice(Number(b.dataset.delm), 1);
        renderMedia();
      });
    }
  })();

  const btnModel = $('btnModel');
  if (btnModel) btnModel.onclick = toggleModelMenu;
  document.addEventListener('click', (ev) => {
    if (ev.target && ev.target.closest && ev.target.closest('.model-pick')) return;
    closeModelMenu();
  });

  // 左栏(窄屏是抽屉)
  const btnNew = $('btnNewTask');
  if (btnNew) btnNew.onclick = () => {
    activateTab('chat');
    AG.ctx = '';                       // 新建 = 另起会话, 不接上一条
    ctxMemSet(AG.id, '');
    startNewTask();
  };
  const btnSide = $('btnSide');
  if (btnSide) btnSide.onclick = openNav;
  const btnSideClose = $('btnSideClose');
  if (btnSideClose) btnSideClose.onclick = closeNav;
  const scrim = $('scrim');
  if (scrim) scrim.onclick = closeNav;

  // 文件树右键菜单: 点条目执行, 点别处 / Esc / 滚动都关掉
  const ctxMenu = $('ctxMenu');
  if (ctxMenu) {
    ctxMenu.querySelectorAll('button[data-act]').forEach(b => {
      b.onclick = (ev) => {
        ev.stopPropagation();
        const act = b.getAttribute('data-act');
        if (act === 'copy') copyPath(CTX.path, '路径');
        else if (act === 'copy-rel') copyPath(relPath(CTX.path), '相对路径');
        else if (act === 'copy-name') copyPath(baseName(CTX.path), '名称');
        else if (act === 'clip-copy') clipEntry(CTX.path, 'copy');
        else if (act === 'clip-cut') clipEntry(CTX.path, 'move');
        else if (act === 'paste') pasteInto(CTX.isDir ? CTX.path : dirOf(CTX.path));
        else if (act === 'new-dir') openNewDlg('dir');
        else if (act === 'new-file') openNewDlg('file');
        else if (act === 'rename') openRenameDlg(CTX.path);
        else if (act === 'delete') deleteEntry(CTX.path, CTX.isDir);
        else if (act === 'download') downloadWorkspaceFile(CTX.path);
        hideCtxMenu();
      };
    });
    document.addEventListener('click', (ev) => {
      if (!ctxMenu.contains(ev.target)) hideCtxMenu();
    });
    document.addEventListener('keydown', (ev) => { if (ev.key === 'Escape') hideCtxMenu(); });
    window.addEventListener('resize', hideCtxMenu);
    // 菜单是 fixed 的, 不跟内容滚: 任何容器一滚就关掉
    document.addEventListener('scroll', hideCtxMenu, true);
  }

  const recentMenu = $('recentCtxMenu');
  if (recentMenu) {
    const removeBtn = recentMenu.querySelector('[data-act="remove-recent"]');
    if (removeBtn) removeBtn.onclick = (ev) => {
      ev.stopPropagation();
      removeRecentDir(RECENT_CTX.agentId, RECENT_CTX.path);
      hideRecentMenu();
    };
    document.addEventListener('click', (ev) => {
      if (!recentMenu.contains(ev.target)) hideRecentMenu();
    });
    document.addEventListener('keydown', (ev) => { if (ev.key === 'Escape') hideRecentMenu(); });
    window.addEventListener('resize', hideRecentMenu);
    document.addEventListener('scroll', hideRecentMenu, true);
  }

  // 主区 tab 右键菜单: 点条目执行, 点别处 / Esc / 滚动都关掉
  const tabMenu = $('tabCtxMenu');
  if (tabMenu) {
    tabMenu.querySelectorAll('button[data-act]').forEach(b => {
      b.onclick = (ev) => {
        ev.stopPropagation();
        const act = b.getAttribute('data-act');
        const t = edById(TAB_CTX.id);
        if (act === 'close') closeTab(TAB_CTX.id);
        else if (act === 'close-others') closeFileTabsExcept(TAB_CTX.id);
        else if (act === 'close-all') closeFileTabsExcept('');
        else if (act === 'copy-path' && t && t.path) copyPath(t.path, '路径');
        hideTabCtxMenu();
      };
    });
    document.addEventListener('click', (ev) => {
      if (!tabMenu.contains(ev.target)) hideTabCtxMenu();
    });
    document.addEventListener('keydown', (ev) => { if (ev.key === 'Escape') hideTabCtxMenu(); });
    window.addEventListener('resize', hideTabCtxMenu);
    document.addEventListener('scroll', hideTabCtxMenu, true);
  }

  // F2 = 重命名当前选中的那一项(文件管理器里的通行手势)
  document.addEventListener('keydown', (ev) => {
    if (ev.key !== 'F2') return;
    const tag = (ev.target && ev.target.tagName) || '';
    if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') return;
    const path = FS.sel || (CTX.path || '');
    if (!path) return;
    ev.preventDefault();
    openRenameDlg(path);
  });

  // 侧栏头部两个新建图标: 层级按当前选中项(没选中就顶层), 与右键菜单同一套对话框
  const newFileBtn = $('btnFsNewFile'), newDirBtn = $('btnFsNewDir');
  if (newFileBtn) newFileBtn.onclick = () => openNewDlg('file', newTargetDir());
  if (newDirBtn) newDirBtn.onclick = () => openNewDlg('dir', newTargetDir());

  // 新建文件夹/文件 的输入框
  const dlgNew = $('dlgNew');
  if (dlgNew) {
    $('btnNewOk').onclick = submitNew;
    $('btnNewCancel').onclick = closeNewDlg;
    $('btnNewClose').onclick = closeNewDlg;
    $('fNewName').onkeydown = (ev) => {
      if (ev.key === 'Enter') { ev.preventDefault(); submitNew(); }
      else if (ev.key === 'Escape') { ev.preventDefault(); closeNewDlg(); }
    };
  }

  activateTab('chat');
  // 老书签带 #log / #card: 没有对应面板了, 一律回落到对话
  window.addEventListener('hashchange', () => { if (location.hash === '#chat') activateTab('chat'); });
  document.addEventListener('visibilitychange', () => {
    if (!document.hidden) loadTasks();   // 回到页面拉一次; 之后全靠 SSE 推送
  });

  // 一条常连(下行): 任务事件 + agent 快照 + 删除通知, 整页只开一次。
  openEvents();
  window.addEventListener('offline', () => setConn(false, '浏览器已离线'));
  window.addEventListener('online', () => { setConn(true); loadTasks(); });

  const termBox = $('termBox');
  if (termBox) termBox.addEventListener('toggle', () => { if (termBox.open) loadTerminal(); });

  // 桌面打开页面一律落在侧栏「会话」(任务页), 不沿用上次的文件 tab;
  // 手机落地是 L1 主机页, 进工作区后已是 chat 视图。
  if (IS_MOBILE) loadHosts(true);
  else setSideView('chats');

  loadInfo()
    .then(() => {
      document.title = AG.id + ' · JZAgent';
      if (SIDE.view === 'files') fsEnter(true);      // 工作区依赖 AG.info, 这时候才能读
      return loadTasks();
    })
    .then(() => { syncComposer(); loadTerminal(); })
    .catch((e) => {
      $('headSub').textContent = '读取失败: ' + e;
      $('thread').innerHTML =
        `<div class="jz-empty">拿不到这台 agent 的信息：${esc(String(e))}<br>
          server 上不存在这个 id，或者它已经被移除。</div>`;
    });
}

/* ============================ 侧栏视图(仿 VSCode Activity Bar) ============================ */
/* 最左侧一列按钮切三个视图: 文件 / 主机 / 会话。同一时间只显示一个 side-view。 */

const SIDE_KEY = 'jz.sideview';
const SIDE_TITLE = { files: '文件', hosts: '主机', chats: '任务' };
const SIDE = { view: 'files' };

function setSideView(name) {
  if (!SIDE_TITLE[name]) name = 'files';
  SIDE.view = name;
  lsSet(SIDE_KEY, name);
  VIEW.querySelectorAll('#rail .rail-btn[data-view]').forEach(b =>
    b.classList.toggle('is-on', b.dataset.view === name));
  VIEW.querySelectorAll('.side-view').forEach(v =>
    v.classList.toggle('hidden', v.dataset.view !== name));
  // 文件视图的标题栏另外一套: 折叠箭头 + 大写项目名 + 右侧图标组(刷新/折叠全部…)
  const isFiles = name === 'files';
  const t = $('sideTitle');
  const sub = $('sideSub');
  const toggle = $('btnSideCollapse');
  const acts = $('sideActs');
  if (t) {
    t.classList.toggle('is-file', isFiles);
    t.textContent = isFiles ? fsTitle() : SIDE_TITLE[name];
  }
  if (sub) sub.classList.toggle('hidden', isFiles);
  if (toggle) toggle.classList.toggle('is-on', isFiles);
  if (acts) acts.classList.toggle('is-on', isFiles);

  if (isFiles) fsEnter();
  else if (name === 'hosts') {
    if (HOSTS.loaded) renderHosts();     // 有缓存: 先画, 再后台刷新(不闪"读取中")
    loadHosts(true);
  }
  else renderSide();
  if (IS_MOBILE) markMobileTabs(name);
}

/* ---- 文件: 当前工作区的只读文件树(懒加载子目录) ---- */
const FS = { root: '', open: {}, nodes: {}, collapsed: false, sel: '', clip: null };

/* 记"当前选中的那一项": F2 和右键都靠它定位(没有多选, 就是最近点过的那行) */
function markTreeSel(btn) {
  VIEW.querySelectorAll('#fsTree .fs-row.is-sel').forEach(x => x.classList.remove('is-sel'));
  btn.classList.add('is-sel');
  FS.sel = btn.dataset.file || btn.dataset.dir || '';
  FS.selIsDir = !!btn.dataset.dir;
}

/* 标题栏显示的项目名: 目录末段, 大写(仿 VSCode) */
function fsTitle() {
  const p = workdir();
  return p ? String(projName(p) || p).toUpperCase() : '工作区';
}

/* 标题栏左边的 ⌄: 折叠整个文件树(标题栏保留) */
function fsApplyCollapse() {
  const tree = $('fsTree');
  const btn = $('btnSideCollapse');
  if (tree) tree.classList.toggle('hidden', !!FS.collapsed);
  if (btn) btn.classList.toggle('is-collapsed', !!FS.collapsed);
}

function fsEnter(force) {
  const root = workdir();
  if (force || FS.root !== root) { FS.root = root; FS.open = {}; FS.nodes = {}; }
  const title = $('sideTitle');
  if (title && SIDE.view === 'files') title.textContent = fsTitle();
  fsApplyCollapse();
  if (!root) {
    const box = $('fsTree');
    if (box) box.innerHTML = '<div class="jz-empty">还没有工作区：在「主机」里选一个目录</div>';
    return;
  }
  if (!FS.nodes[root]) { fsRender(); fsLoad(root).then(fsRender); return; }
  fsRender();
}

async function fsLoad(path) {
  if (FS.nodes[path]) return FS.nodes[path];
  const node = { dirs: [], files: [], error: '' };
  try {
    const j = await getJson(api('fs') + '?path=' + encodeURIComponent(path) +
      (AG.id ? '&agentId=' + encodeURIComponent(AG.id) : ''));
    node.dirs = j.dirs || [];
    node.files = j.files || [];
  } catch (e) {
    node.error = '读不到：' + (e && e.message ? e.message : e);
  }
  FS.nodes[path] = node;
  return node;
}

function fmtSize(n) {
  n = Number(n) || 0;
  if (n < 1024) return n + ' B';
  if (n < 1024 * 1024) return (n / 1024).toFixed(n < 10240 ? 1 : 0) + ' KB';
  return (n / 1024 / 1024).toFixed(1) + ' MB';
}

/* ---- 文件树右键菜单 ----
   不用浏览器原生菜单(在文件树上尽是"审查元素/另存为"), 换成只用得上的几项。
   全局只放一个节点, 每次右键把目标路径记下来再摆位置。 */
const CTX = { path: '', isDir: false };

function showCtxMenu(ev, path, isDir) {
  ev.preventDefault();
  hideTabCtxMenu(); hideRecentMenu();
  const m = $('ctxMenu');
  if (!m) return;
  CTX.path = path || '';
  CTX.isDir = !!isDir;
  // "新建"只对目录有意义(在文件上新建是没道理的); "下载"只对文件有意义
  m.querySelectorAll('[data-act="new-dir"],[data-act="new-file"],[data-sep]').forEach(el => {
    if (CTX.isDir) el.removeAttribute('hidden');
    else el.setAttribute('hidden', '');
  });
  const dlBtn = m.querySelector('[data-act="download"]');
  if (dlBtn) {
    if (CTX.isDir) dlBtn.setAttribute('hidden', '');
    else dlBtn.removeAttribute('hidden');
  }
  // 粘贴只在剪贴板有当前工作区项目时可用; 目标 = 右键的目录, 或右键文件的父目录
  const pasteBtn = m.querySelector('[data-act="paste"]');
  if (pasteBtn) {
    if (clipReady()) pasteBtn.removeAttribute('hidden');
    else pasteBtn.setAttribute('hidden', '');
  }
  // 先量尺寸再定位: 靠右下角右键时会超出视口, 往回收
  m.classList.remove('hidden');
  m.style.left = '0px'; m.style.top = '0px';
  const r = m.getBoundingClientRect();
  const x = Math.min(ev.clientX, window.innerWidth - r.width - 8);
  // 手机长按: 菜单贴触点上方, 别被手指挡住
  const cy = ev.above ? ev.clientY - r.height - 8 : ev.clientY;
  const y = Math.min(cy, window.innerHeight - r.height - 8);
  m.style.left = Math.max(8, x) + 'px';
  m.style.top = Math.max(8, y) + 'px';
}

function hideCtxMenu() {
  const m = $('ctxMenu');
  if (m) m.classList.add('hidden');
}

/* 工作区文件下载: 把文件绝对路径映射成 /api/fs/raw 的下载链接。
   服务端按 Range 经控制面发 fsReq read 给 cli 分块取回再下发, 不落中转文件;
   同一条路也支持 Range/预览(网页直接查看、音视频拖进度条天然可用)。 */
function downloadWorkspaceFile(path) {
  if (!path || CTX.isDir) return;
  const q = ['path=' + encodeURIComponent(path), 'download=1'];
  if (AG.id) q.push('agentId=' + encodeURIComponent(AG.id));
  q.push('name=' + encodeURIComponent(baseName(path)));
  const a = document.createElement('a');
  a.href = api('fs/raw') + '?' + q.join('&');
  a.rel = 'noopener';
  document.body.appendChild(a);
  a.click();
  a.remove();
}

/* 主机列表「最近目录」右键菜单 */
const RECENT_CTX = { agentId: '', path: '' };
function showRecentMenu(ev, agentId, path) {
  ev.preventDefault();
  hideTabCtxMenu(); hideCtxMenu();
  const m = $('recentCtxMenu');
  if (!m) return;
  RECENT_CTX.agentId = agentId || '';
  RECENT_CTX.path = path || '';
  m.classList.remove('hidden');
  m.style.left = '0px'; m.style.top = '0px';
  const r = m.getBoundingClientRect();
  const x = Math.min(ev.clientX, window.innerWidth - r.width - 8);
  const cy = ev.above ? ev.clientY - r.height - 8 : ev.clientY;
  const y = Math.min(cy, window.innerHeight - r.height - 8);
  m.style.left = Math.max(8, x) + 'px';
  m.style.top = Math.max(8, y) + 'px';
}
function hideRecentMenu() {
  const m = $('recentCtxMenu');
  if (m) m.classList.add('hidden');
}

/* 主区 tab 右键菜单: 会话 tab 不可关也无路径, 对应项隐藏 */
const TAB_CTX = { id: '' };
function showTabCtxMenu(ev, tabId) {
  ev.preventDefault();
  hideCtxMenu(); hideRecentMenu();
  const m = $('tabCtxMenu');
  if (!m) return;
  const t = edById(tabId);
  if (!t) return;
  TAB_CTX.id = tabId;
  const isChat = t.kind === 'chat';
  m.querySelectorAll('[data-act="close"],[data-act="copy-path"]').forEach(el => {
    if (isChat) el.setAttribute('hidden', '');
    else el.removeAttribute('hidden');
  });
  m.classList.remove('hidden');
  m.style.left = '0px'; m.style.top = '0px';
  const r = m.getBoundingClientRect();
  const x = Math.min(ev.clientX, window.innerWidth - r.width - 8);
  const y = Math.min(ev.clientY, window.innerHeight - r.height - 8);
  m.style.left = Math.max(8, x) + 'px';
  m.style.top = Math.max(8, y) + 'px';
}
function hideTabCtxMenu() {
  const m = $('tabCtxMenu');
  if (m) m.classList.add('hidden');
}

/* 相对路径: 相对当前工作区根(派活时写相对路径比绝对路径短, 模型也更好读) */
function relPath(p) {
  const root = String(workdir() || '').replace(/[\/\\]+$/, '');
  const s = String(p || '');
  if (root && (s === root || s.indexOf(root + '/') === 0 || s.indexOf(root + '\\') === 0))
    return s.slice(root.length + 1).replace(/\\/g, '/') || '.';
  return s.replace(/\\/g, '/');
}

function baseName(p) {
  const s = String(p || '').replace(/[\/\\]+$/, '');
  const i = Math.max(s.lastIndexOf('/'), s.lastIndexOf('\\'));
  return i < 0 ? s : s.slice(i + 1);
}

/* 复制路径(文件树右键用): 派活/命令行里要的常常是绝对路径,
   从页面上右键拿走比手抄快。cliboard 不可用时退回 execCommand。 */
function copyPath(p, label) {
  const s = String(p || '');
  if (!s) return;
  const done = (ok) => {
    if (window.JzUI) JzUI.toast(ok ? '已复制' + (label || '路径') : '复制失败(剪贴板不可用)', ok ? 'ok' : 'fail');
  };
  if (navigator.clipboard && navigator.clipboard.writeText) {
    navigator.clipboard.writeText(s).then(() => done(true)).catch(() => done(false));
    return;
  }
  try {
    const ta = document.createElement('textarea');
    ta.value = s;
    ta.style.position = 'fixed'; ta.style.opacity = '0';
    document.body.appendChild(ta);
    ta.select();
    const ok = document.execCommand('copy');
    document.body.removeChild(ta);
    done(ok);
  } catch (e) { done(false); }
}

/* 文件树 = 扁平的 keyed 行列表(数据来自 FS.nodes / FS.open / FS.sel), 铺平后交给
   JZ.patchChildren 做单向 diff: 删除/展开一个节点时只动变化的那几行, 不整树重建。
   交互事件委托到 #fsTree 上一次绑定, patch 后无需逐行重绑。 */
function fsRender() {
  const box = $('fsTree');
  if (!box) return;
  if (!FS.root) { box.innerHTML = '<div class="jz-empty">还没有工作区</div>'; return; }
  JZ.patchChildren(box, fsRowItems(FS.root, 0));
  ensureTreeDelegates(box);
}

/* 远端文件监视变动: 按变更路径精准失效受影响目录的缓存, 保留展开态与未变行。
   changes[].path 是相对工作区根的路径(见 JZAgentCli::onWorkspaceFileChanged),
   而 FS.nodes / FS.open 的 key 是绝对路径 —— 统一归一化到 '/' 再比对。
   取代原 workspace_files 里的 fsEnter(true)(那会清空整棵树的缓存和展开态)。 */
async function applyWorkspaceFileChanges(m) {
  const root = workdir();
  if (!root) return;
  const norm = p => String(p || '').replace(/\\/g, '/').replace(/\/+$/, '');
  const nroot = norm(root);
  // 缓存 key 的 归一化->原始 映射, 保证 delete / fsLoad 用回原来的 key(分隔符可能与归一化不同)
  const nodeKeys = Object.create(null), openKeys = Object.create(null);
  Object.keys(FS.nodes).forEach(k => { nodeKeys[norm(k)] = k; });
  Object.keys(FS.open).forEach(k => { openKeys[norm(k)] = k; });

  const dirty = Object.create(null);      // 需要重读的父目录(归一化路径)
  (m.changes || []).forEach(c => {
    const rel = norm(c && c.path);
    if (!rel) return;
    const abs = (rel.charAt(0) === '/' ? '' : nroot + '/') + rel;
    const parent = dirOf(abs);
    if (parent) dirty[parent] = true;
    // 删除/改名: 若该路径是已展开过的目录, 清掉它及子树的缓存与展开态
    if ((c.kind === 'removed' || c.kind === 'renamed') &&
        (nodeKeys[abs] || openKeys[abs])) {
      Object.keys(FS.nodes).forEach(k => {
        const nk = norm(k);
        if (nk === abs || nk.indexOf(abs + '/') === 0) delete FS.nodes[k];
      });
      Object.keys(FS.open).forEach(k => {
        const nk = norm(k);
        if (nk === abs || nk.indexOf(abs + '/') === 0) delete FS.open[k];
      });
    }
  });

  // 只重读已加载过的父目录(未展开的目录界面上没显示子行, 无需读)
  const loads = Object.keys(dirty).filter(d => nodeKeys[d]).map(d => {
    const real = nodeKeys[d];
    delete FS.nodes[real];
    return fsLoad(real);
  });
  await Promise.all(loads);
  fsRender();
}

function ensureTreeDelegates(box) {
  if (box.__jzDelegated) return;
  box.__jzDelegated = true;
  box.addEventListener('click', (e) => {
    const b = e.target.closest && e.target.closest('button[data-dir],button[data-file]');
    if (!b) return;
    markTreeSel(b);
    if (b.dataset.dir) {
      const path = b.dataset.dir;
      (async () => {
        if (FS.open[path]) { delete FS.open[path]; fsRender(); return; }
        FS.open[path] = true;
        fsRender();
        if (!FS.nodes[path]) { await fsLoad(path); fsRender(); }
      })();
    } else {
      openFileTab(b.dataset.file);
    }
  });
  // 右键 = 打开菜单(新建/重命名/删除/复制路径), 浏览器自己的菜单挡掉
  box.addEventListener('contextmenu', (e) => {
    const b = e.target.closest && e.target.closest('button[data-dir],button[data-file]');
    if (!b) return;
    markTreeSel(b);
    showCtxMenu(e, b.dataset.dir || b.dataset.file, !!b.dataset.dir);
  });
}

function fsRowItems(path, depth) {
  const n = FS.nodes[path];
  const ind = 6 + depth * 12;
  if (!n) return [{ key: 'e:' + path, html: `<div class="fs-empty" style="padding-left:${ind}px">读取中…</div>` }];
  if (n.error) return [{ key: 'e:' + path, html: `<div class="fs-empty" style="padding-left:${ind}px">${esc(n.error)}</div>` }];
  if (!n.dirs.length && !n.files.length)
    return [{ key: 'e:' + path, html: `<div class="fs-empty" style="padding-left:${ind}px">（空）</div>` }];
  let out = [];
  // 行统一由 common.js::JZ.fileRow() 生成(和群文件用同一个控件),
  // 样式在 web/ui/components.css 的 .fs-row —— 想改文件行的样子只改那份 CSS。
  n.dirs.forEach(d => {
    const open = !!FS.open[d.path];
    out.push({
      key: 'd:' + d.path,
      // 选中态由 FS.sel 生成, 不能只靠 markTreeSel 加 class —— 点目录/增删改都会重绘行
      html: JZ.fileRow({
        dir: true, path: d.path, indent: ind, cls: d.path === FS.sel ? 'is-sel' : '',
        icon: open ? '▾' : '▸', name: '📁 ' + d.name,
        title: d.path + '\n右键复制路径'
      })
    });
    if (open) out = out.concat(fsRowItems(d.path, depth + 1));
  });
  n.files.forEach(f => {
    out.push({
      key: 'f:' + f.path,
      html: JZ.fileRow({
        path: f.path, indent: ind + 14, cls: f.path === FS.sel ? 'is-sel' : '',
        name: f.name, meta: fmtSize(f.size),
        title: f.path + '\n右键复制路径'
      })
    });
  });
  return out;
}

/* ---- 文件内容(只读): 后端给原始字节, 这里判编码 ---- */
function decodeBytes(bytes) {
  if (!bytes.length) return { text: '', encoding: 'utf-8' };
  for (let i = 0; i < bytes.length && i < 8192; i++)
    if (bytes[i] === 0) return { binary: true };          // 含 \0 当二进制
  try { return { text: new TextDecoder('utf-8', { fatal: true }).decode(bytes), encoding: 'utf-8' }; }
  catch (e) { /* 不是合法 UTF-8 */ }
  try { return { text: new TextDecoder('gb18030').decode(bytes), encoding: 'gb18030' }; }
  catch (e) { return { binary: true }; }
}

/* ---- 主机: 所有 agent + 当前用户最近打开的目录(不显示 node) ---- */
/* 首次/手动刷新拉 /api/projects + 用户设置; 之后在线状态和工作目录由 SSE projects 帧推。 */
const HOSTS = { list: [], loaded: false, busy: false, collapsed: {}, sel: '', projects: null };

// 把服务端 projects 数组 + 本地 recentDirs 合成列表; SSE 帧和首次拉取共用。
function applyHostsProjects(arr) {
  HOSTS.projects = arr;
  if (!HOSTS.loaded || !Array.isArray(arr)) return;
  const box = $('hostsList');
  if (!box) return;

  const recent = (USER_SETTINGS.data.recentDirs || [])
    .filter(d => d && isAbsPath(d.path));
  const byId = {};
  arr.forEach(a => {
    if (!a || !a.agentId) return;
    byId[a.agentId] = { agentId: a.agentId, online: a.online !== false, rootDir: a.rootDir || '' };
  });
  recent.forEach(d => {
    if (!byId[d.agentId])
      byId[d.agentId] = { agentId: d.agentId, online: false, rootDir: '' };
  });

  // 最近目录只渲染服务端用户设置里的条目; 当前工作区/rootDir 不再混进来凑行数,
  // 当前那条由 renderHosts() 用 workdir() 高亮即可。
  HOSTS.list = Object.keys(byId).map(id => {
    const a = byId[id];
    const seen = Object.create(null);
    const dirs = [];
    recent.filter(d => d.agentId === a.agentId)
      .sort((x, y) => (y.lastMs || 0) - (x.lastMs || 0))
      .forEach(d => {
        if (seen[d.path]) return;
        seen[d.path] = 1;
        dirs.push({ path: d.path, lastMs: d.lastMs || 0, count: d.count || 0 });
      });
    return { agentId: a.agentId, online: a.online, rootDir: a.rootDir || '', dirs: dirs };
  }).sort((x, y) => (x.agentId === AG.id ? -1 : y.agentId === AG.id ? 1 : x.agentId.localeCompare(y.agentId)));

  renderHosts();
}

async function loadHosts(force) {
  const box = $('hostsList');
  if (!box) return;
  if (HOSTS.loaded && !force) { renderHosts(); return; }   // 有缓存: 立刻画
  if (HOSTS.busy) return;
  HOSTS.busy = true;
  if (!HOSTS.loaded) box.innerHTML = '<div class="jz-empty">读取中…</div>';

  let arr = null;
  try { arr = await getJson(api('projects')); } catch (e) { arr = HOSTS.projects; }
  await loadUserSettings();
  HOSTS.busy = false;
  if (!Array.isArray(arr)) {
    if (!HOSTS.loaded) box.innerHTML = '<div class="jz-empty">读不到主机列表</div>';
    return;
  }

  HOSTS.loaded = true;
  applyHostsProjects(arr);
}

function renderHosts() {
  const box = $('hostsList');
  if (!box) return;
  if (!HOSTS.list.length) { box.innerHTML = '<div class="jz-empty">没有可用的 agent</div>'; return; }
  const cur = workdir();
  box.innerHTML = HOSTS.list.map(h => {
    const open = !HOSTS.collapsed[h.agentId];
    return `
    <div class="host">
      <button class="host-row" type="button" data-agent="${esc(h.agentId)}">
        <span class="host-row__arrow">${open ? '▾' : '▸'}</span>
        <span class="host-row__dot${h.online ? '' : ' off'}"></span>
        <span class="host-row__name">${esc(h.agentId)}</span>
      </button>
      <button class="host-add" type="button" data-agent="${esc(h.agentId)}"
        title="在 ${esc(h.agentId)} 上打开文件夹（新目录 = 新会话的工作目录）">＋</button>
      ${open ? h.dirs.map(d => {
        const key = h.agentId + '|' + d.path;
        const cls = (d.path === cur && h.agentId === AG.id) ? ' is-on'
                  : (HOSTS.sel === key ? ' is-sel' : '');
        return `<button class="dir-row${cls}" type="button"
          data-agent="${esc(h.agentId)}" data-dir="${esc(d.path)}" title="${esc(d.path)}">
          <span class="dir-row__name">${esc(projName(d.path))}</span>
          <span class="dir-row__path">${esc(d.path)}</span>
          <span class="dir-row__go" title="在 ${esc(h.agentId)} 上打开">→</span>
        </button>`;
      }).join('') : ''}
    </div>`;
  }).join('');

  // 点主机行 = 展开/折叠(VSCode 的行为); 换 agent 点它下面的目录
  box.querySelectorAll('.host-row').forEach(b => {
    b.onclick = () => {
      const id = b.dataset.agent;
      if (HOSTS.collapsed[id]) delete HOSTS.collapsed[id];
      else HOSTS.collapsed[id] = true;
      renderHosts();
    };
  });
  // 点行只选中; 只有点行尾的 → 才真的打开(一律落到会话/任务页, 和直接打开网页一致)
  box.querySelectorAll('.dir-row[data-dir]').forEach(b => {
    b.onclick = (ev) => {
      const a = b.dataset.agent, d = b.dataset.dir;
      // 手机: 整行就是「进入这个工作区的会话」, 不要再点小箭头
      if (IS_MOBILE) { enterWorkspace(a, d); return; }
      if (!ev.target.closest('.dir-row__go')) {
        HOSTS.sel = a + '|' + d;
        renderHosts();
        return;
      }
      if (a === AG.id) { if (d !== workdir()) setWorkdir(d); setSideView('chats'); }
      else location.href = '?id=' + encodeURIComponent(a) + '&dir=' + encodeURIComponent(d);
    };
    b.oncontextmenu = (ev) => showRecentMenu(ev, b.dataset.agent, b.dataset.dir);
  });
  // 主机行右侧的 ＋：不展开也能直接打开文件夹（别的 agent 选完会跳过去）
  box.querySelectorAll('.host-add').forEach(b => {
    b.onclick = (ev) => { ev.stopPropagation(); openDirDlg(b.dataset.agent); };
  });
  const sub = $('sideSub');
  if (sub && SIDE.view === 'hosts') sub.textContent = HOSTS.list.length + ' 个 agent';
}

/* ============================ /tasks  Task 记录 ============================ */

/* SSE 帧只是"数据变了"的信号: 150ms 内的多帧合并成一次 detail 拉取, 且上一次没回来时
   不重复发。否则 150ms 一帧 × 全量 GetTask(默认 1000 条事件)会把下行放大到 MB/s,
   长任务还会并发堆一串同样的请求。 */
let DETAIL_TIMER = 0, DETAIL_BUSY = false, DETAIL_AGAIN = false;
let ES = null, DETAIL_ID = '', CURRENT_TASK = null;

function closeDetailWatch() {
  if (ES) { ES.close(); ES = null; }
  clearTimeout(DETAIL_TIMER); DETAIL_TIMER = 0; DETAIL_AGAIN = false;
}
function scheduleDetail(id) {
  DETAIL_AGAIN = true;
  if (DETAIL_TIMER || DETAIL_BUSY) return;
  DETAIL_TIMER = setTimeout(() => { DETAIL_TIMER = 0; flushDetail(id); }, 150);
}
function flushDetail(id) {
  if (DETAIL_BUSY || DETAIL_ID !== id) return;
  DETAIL_BUSY = true;
  DETAIL_AGAIN = false;
  loadDetail(id, true).catch(() => {}).then(() => {
    DETAIL_BUSY = false;
    if (DETAIL_AGAIN && DETAIL_ID === id) scheduleDetail(id);
  });
}
function openStream(id) {
  if (typeof EventSource === 'undefined') return;
  // slim=1: 网页只要信号帧, 首帧/终态帧不发完整 Task(长任务会是大包甚至撑爆连接)。
  const es = new EventSource(api('tasks/subscribe?id=' + encodeURIComponent(id) + '&slim=1'));
  ES = es;
  const onAny = () => { if (DETAIL_ID === id) scheduleDetail(id); };
  ['task', 'status_update', 'artifact_update'].forEach(n => es.addEventListener(n, onAny));
}
function taskRows(list) {
  if (!list.length) return `<tr><td colspan="7" style="color:var(--jz-muted)">没有符合条件的任务</td></tr>`;
  return list.map(t => `<tr data-task="${esc(taskId(t))}" data-agent="${esc(taskAgent(t))}" style="cursor:pointer">
      <td data-label="提交时间">${fmtTime(meta(t).startMs)}</td>
      <td data-label="指令" style="color:var(--jz-muted);font-size:var(--jz-fs-1)">${esc(taskListPrompt(t).slice(0, 60))}</td>
      <td data-label="agent">${esc(taskAgent(t))}</td>
      <td data-label="状态">${badge(t)}</td>
      <td data-label="耗时" class="hide-sm">${taskCost(t)}</td>
      <td data-label="用量" class="hide-sm">${esc(taskUsageText(t))}</td>
      <td data-label="操作"><button class="jz-btn jz-btn--sm jz-btn--ghost" type="button" data-del="${esc(taskId(t))}"
        title="${isRunning(t) ? '取消并删除' : '删除记录'}">删除</button></td>
    </tr>`).join('');
}
function eventHtml(events) {
  if (!events || !events.length) return '<div class="timeline__empty">还没有过程事件</div>';
  return events.map(e => {
    let d = e.data == null ? '' : (typeof e.data === 'string' ? e.data : JSON.stringify(e.data));
    if (d.length > 240) d = d.slice(0, 240) + '…';
    return `<div class="timeline__item"><span class="timeline__seq">${esc(e.seq || '')}</span>
      <span class="timeline__type">${esc(e.type || 'event')}</span>
      <span class="timeline__at">${fmtTime(e.at)}</span>
      <div class="timeline__data">${esc(d)}</div></div>`;
  }).join('');
}
function artifactHtml(arts) {
  if (!arts || !arts.length) return '<div class="timeline__empty">还没有产物</div>';
  return arts.map(a => `<div class="artifact"><div class="artifact__head">${esc(a.name || a.artifactId || 'artifact')}
      <span class="muted">${esc(a.artifactId || '')}</span></div>
      <pre class="jz-log">${esc(partText(a.parts))}</pre></div>`).join('');
}
function historyHtml(hist) {
  if (!hist || !hist.length) return '';
  return hist.map(m => `<div class="msg ${m.role === 'ROLE_USER' ? 'msg--user' : 'msg--agent'}">
      <div class="bubble">${esc(partText(m.parts))}</div>
      <div class="msg__meta">${esc(m.role === 'ROLE_USER' ? '下发指令' : 'agent')}</div>
    </div>`).join('');
}
function renderDetail(t) {
  CURRENT_TASK = t;
  const detailBox = $('detail');
  if (!detailBox) return;                       // 页面模板里没有详情面板就什么也不做
  detailBox.classList.remove('hidden');
  $('detailHead').innerHTML = `<div class="task-head">
      <div><span class="task-head__id">${esc(taskId(t))}</span> ${badge(t)}</div>
      <div class="muted">${esc(taskAgent(t))} · ${taskCost(t)} · ${taskRounds(t)} 轮 · ${fmtTime(meta(t).startMs)} → ${fmtTime(meta(t).endMs)} ${taskContextRing(t)}</div>
      <div class="muted">contextId: <code>${esc(t.contextId || '-')}</code>
        ${meta(t).parentTaskId ? ' · 父任务 <code>' + esc(meta(t).parentTaskId) + '</code>' : ''}</div>
    </div>`;
  const acts = $('detailActs');
  acts.innerHTML = `
    ${isRunning(t) ? `<button class="jz-btn jz-btn--sm" id="btnCancelTask">取消 Task</button>` : ''}
    <button class="jz-btn jz-btn--sm" id="btnDeleteTask">删除记录</button>
    <a class="jz-btn jz-btn--sm" href="?id=${encodeURIComponent(taskAgent(t))}">该 agent 对话</a>
    <button class="jz-btn jz-btn--sm" id="btnRefreshDetail">刷新</button>
    <button class="jz-btn jz-btn--sm jz-btn--ghost" id="btnCloseDetail">关闭</button>
    <span class="logbar__hint" id="detailMsg"></span>`;
  const cancelBtn = $('btnCancelTask');
  if (cancelBtn) cancelBtn.onclick = async () => {
    cancelBtn.disabled = true;
    const r = await cancelTask(taskId(t));
    $('detailMsg').textContent = r.ok ? '已请求取消' : '取消失败：' + r.error;
    loadDetail(taskId(t), true);
  };
  const delBtn = $('btnDeleteTask');
  if (delBtn) delBtn.onclick = async () => {
    delBtn.disabled = true;
    const r = await deleteTaskRecords([taskId(t)], { running: isRunning(t) });
    if (!r.ok) {
      delBtn.disabled = false;
      if (!r.cancelled && window.JzUI) JzUI.toast(r.error || '删除失败', 'fail');
      return;
    }
    closeDetail();
    refreshListOnly();           // 成功不弹: 详情已关、列表里那条已消失
  };
  $('btnRefreshDetail').onclick = () => loadDetail(taskId(t), true);
  $('btnCloseDetail').onclick = closeDetail;

  $('detailEvents').innerHTML = eventHtml(taskEvents(t));
  $('detailArtifacts').innerHTML = artifactHtml(t.artifacts);
  const hist = $('detailHistory');
  hist.innerHTML = historyHtml(t.history);
  hist.style.display = (t.history && t.history.length) ? '' : 'none';
  const err = statusMessage(t);
  $('detailBody').innerHTML = `
    <div class="kv"><span class="k">指令</span><span class="v"><pre class="jz-log" style="max-height:180px">${esc(taskPrompt(t))}</pre></span></div>
    <div class="kv"><span class="k">验证命令</span><span class="v">${meta(t).verifyCmd ? '<code>' + esc(meta(t).verifyCmd) + '</code>' : '<span class="muted">(无)</span>'}</span></div>
    <div class="kv"><span class="k">状态说明</span><span class="v">${err ? '<span style="color:var(--jz-fail)">' + esc(err) + '</span>' : '<span class="muted">(无)</span>'}</span></div>
    <div class="kv"><span class="k">agent 回复</span><span class="v"><pre class="jz-log" style="max-height:220px">${esc(replyText(t))}</pre></span></div>`;
}
async function loadDetail(id, fromStream) {
  if (DETAIL_ID !== id) { closeDetailWatch(); DETAIL_ID = id; CURRENT_TASK = null; }
  let t;
  try { t = await getJson(api('tasks/detail?id=' + encodeURIComponent(id))); }
  catch (e) {
    const box = $('detail');
    if (box) box.classList.remove('hidden');
    const body = $('detailBody');
    if (body) body.innerHTML = `<span style="color:var(--jz-fail)">读取失败: ${esc(e)}</span>`;
    return;
  }
  renderDetail(t);
  if (isTerminal(t)) { closeDetailWatch(); if (fromStream) refreshListOnly(); }
  else if (!fromStream && !ES) openStream(id);
}
function closeDetail() {
  closeDetailWatch();
  DETAIL_ID = ''; CURRENT_TASK = null;
  const box = $('detail');
  if (box) box.classList.add('hidden');
  history.replaceState(null, '', 'tasks' + location.search);
}
/* project 就是工作区根目录; 下拉里显示末段目录名, value 是完整路径 */
function projName(p) {
  const s = String(p || '').replace(/[\\/]+$/, '');
  const i = Math.max(s.lastIndexOf('/'), s.lastIndexOf('\\'));
  return i >= 0 ? s.slice(i + 1) : s;
}
/* 按 project 过滤(服务端暂无该参数): 下拉里只列当前结果里出现过的 project,
   没选 = 全部任务。任务详情不受影响 —— 点进去看到的是这条任务自己的历史。 */
function filterByProject(list) {
  const sel = $('fProject');
  if (!sel) return list;
  const projects = Array.from(new Set(list.map(t => (meta(t) || {}).project).filter(Boolean))).sort();
  const cur = sel.value;
  sel.innerHTML = '<option value="">全部</option>' +
    projects.map(p => `<option value="${esc(p)}" title="${esc(p)}">${esc(projName(p))}</option>`).join('');
  sel.value = projects.indexOf(cur) >= 0 ? cur : '';
  const pj = sel.value;
  return pj ? list.filter(t => (meta(t) || {}).project === pj) : list;
}
async function refreshListOnly() {
  try {
    const data = await getJson(api(listQuery()));
    $('listBody').innerHTML = taskRows(filterByProject(data.tasks || []));
    bindTaskRows();
  } catch (e) { /* 列表刷新失败不影响详情 */ }
}
function listQuery() {
  const agent = $('fAgent').value;
  const state = $('fState').value;
  const limit = $('fLimit').value || 50;
  const all = $('fAllOrigin') && $('fAllOrigin').checked;
  return 'tasks?limit=' + encodeURIComponent(limit) +
    (agent ? '&agentId=' + encodeURIComponent(agent) : '') +
    (state ? '&state=' + encodeURIComponent(state) : '') +
    (all ? '' : '&origin=user');
}
function bindTaskRows() {
  VIEW.querySelectorAll('#listBody tr[data-task]').forEach(tr => {
    tr.onclick = () => {
      // 任务详情统一去控制台: 打开 /agent?id=<agent>&task=<taskId>, 管理员可继续说
      const id = tr.dataset.task;
      const agentId = tr.dataset.agent || '';
      const q = agentId ? '?id=' + encodeURIComponent(agentId) + '&task=' : '?task=';
      window.open('/agent' + q + encodeURIComponent(id), '_blank', 'noopener');
    };
  });
  VIEW.querySelectorAll('#listBody [data-del]').forEach(btn => {
    btn.onclick = async (ev) => {
      ev.preventDefault(); ev.stopPropagation();
      const id = btn.dataset.del;
      const r = await deleteTaskRecords([id]);
      if (r.cancelled) return;
      if (!r.ok) { if (window.JzUI) JzUI.toast(r.error || '删除失败', 'fail'); return; }
      if (DETAIL_ID === id) closeDetail();
      refreshListOnly();           // 成功不弹: 行消失就是结果
    };
  });
}
async function loadTasksPage() {
  const fAgent = $('fAgent');
  if (fAgent.options.length <= 1) {
    let ids = [];
    try { const s = await getJson(api('status')); ids = (s.known || s.online || []).map(a => a.agentId); }
    catch (e) { /* ignore */ }
    ids.forEach(id => fAgent.insertAdjacentHTML('beforeend', `<option value="${esc(id)}">${esc(id)}</option>`));
  }
  const url = new URL(location.href);
  if (url.searchParams.get('agentId')) fAgent.value = url.searchParams.get('agentId');
  if (url.searchParams.get('state')) $('fState').value = url.searchParams.get('state');
  let data;
  try { data = await getJson(api(listQuery())); }
  catch (e) { $('meta').textContent = '读取失败: ' + e; return; }
  const list = data.tasks || [];
  const shown = filterByProject(list);
  $('meta').textContent =
    `共 ${data.totalSize || 0} 条记录，当前显示 ${shown.length} 条`;
  $('hint').textContent = '点击任务行，在控制台里继续对话';
  $('listBody').innerHTML = taskRows(shown);
  bindTaskRows();
  // 旧书签 ?id=<taskId>: 直接打开控制台对话
  const id = url.searchParams.get('id');
  if (id) {
    const t = list.filter(x => taskId(x) === id)[0];
    const agentId = t ? taskAgent(t) : '';
    const q = agentId ? '?id=' + encodeURIComponent(agentId) + '&task=' : '?task=';
    window.open('/agent' + q + encodeURIComponent(id), '_blank', 'noopener');
  }
}

/* ============================ 手机端(mobile.html) ============================
   只加交互与壳的映射: 同一份数据、同一套渲染函数、同一批 /api 接口。
   <640 的底部 tab / 全宽抽屉 / 长按 / 软键盘 / 返回键都在这里。 */

/* ---- 手机导航: L1 主机页 → L2 工作区(会话/文件/历史/代码预览) ---- */
function showPane(name) {
  VIEW.querySelectorAll('.pane').forEach(p => {
    p.classList.toggle('hidden', p.dataset.pane !== name);
  });
}

/* 三段高亮: 代码预览仍算「文件」 */
function markSeg(view) {
  const seg = $('mSeg');
  if (!seg) return;
  const cur = (view === 'preview') ? 'files' : view;
  seg.querySelectorAll('button[data-ws]').forEach(b => {
    b.classList.toggle('is-on', b.dataset.ws === cur);
  });
}

/* 工作区内切视图: 只用 replaceState 记状态, 不压返回栈 */
function setWorkspaceView(view) {
  if (!IS_MOBILE || MOBILE.screen !== 'workspace') return;
  const v = ['chat', 'files', 'history', 'preview'].indexOf(view) >= 0 ? view : 'chat';
  MOBILE.view = v;
  if (v === 'chat') { activateTab('chat'); showPane('chat'); }
  else if (v === 'files') { showPane('files'); fsEnter(true); }
  else if (v === 'history') { showPane('history'); renderSide(); }
  else { showPane('preview'); }
  document.body.classList.toggle('in-preview', v === 'preview');
  markSeg(v);
  const u = new URL(location.href);
  u.searchParams.set('view', v);
  history.replaceState({ ws: 1, view: v }, '', u);
}

/* 点工作区行 → 进工作区会话(压一层历史, 返回键回主机) */
// fresh = 新会话(打开另一个文件夹时用): 不要自动选中上一条任务。
// 从主机列表进工作区仍传 false —— 那时用户想看的是这台 agent 最近的任务。
function enterWorkspace(agentId, dir, fresh) {
  if (!IS_MOBILE) return;
  const prevAgent = AG.id;
  const prevDir = workdir();
  MOBILE.screen = 'workspace';
  MOBILE.agentId = agentId || AG.id;
  MOBILE.dir = dir || workdir();
  AG.id = MOBILE.agentId;
  QS.set('id', AG.id);                 // QS 是启动时的快照, 跨 agent 时要同步
  if (prevAgent !== AG.id || normDir(prevDir) !== normDir(MOBILE.dir)) closeFileTabs();
  workdirMemSet(AG.id, MOBILE.dir);
  notifyWorkspace(AG.id, MOBILE.dir);
  const u = new URL(location.href);
  u.searchParams.set('id', AG.id);
  u.searchParams.delete('dir');
  u.searchParams.delete('task');    // 新会话: 别让 URL 里的旧任务把对话拉回来
  history.pushState({ ws: 1 }, '', u);
  const box = $('hostsScreen');
  if (box) box.classList.add('hidden');
  loadInfo()
    .then(() => loadTasks(!!fresh))
    .then(() => { syncComposer(); fsEnter(true); loadTerminal(); })
    .catch((e) => { if (window.JzUI) JzUI.toast('读取失败：' + e, 'fail'); });
  setWorkspaceView('chat');
}

/* 回主机页 */
function leaveWorkspace() {
  if (!IS_MOBILE) return;
  MOBILE.screen = 'hosts';
  MOBILE.view = 'chat';
  document.body.classList.remove('in-preview');
  const box = $('hostsScreen');
  if (box) box.classList.remove('hidden');
  const u = new URL(location.href);
  u.searchParams.delete('view');
  history.replaceState(null, '', u);
  markSeg('chat');
  loadHosts(true);
}

function initMobile() {
  const hosts = $('hostsScreen');
  const seg = $('mSeg');
  if (!hosts || !seg) return;

  // L1: 刷新 / 设置 / 选工作区
  on('btnHostsRefresh', () => loadHosts(true));
  on('btnHostsMore', openSettings);

  // L2: 返回主机 / 三段切换 / 代码预览返回文件树
  on('btnBackHosts', () => { if (MOBILE.screen === 'workspace') history.back(); });
  seg.querySelectorAll('button[data-ws]').forEach(b => {
    b.onclick = () => setWorkspaceView(b.dataset.ws);
  });
  on('btnBackToDir', () => setWorkspaceView('files'));
  on('btnMore', openSettings);
  on('btnLineNums', () => document.body.classList.toggle('no-ln'));
  if (window.innerWidth <= 480) document.body.classList.add('no-ln');

  // 历史里点某条任务 → 自动切回会话(renderSide 的 onclick 先选中, 这里冒泡补切视图)
  const hist = $('taskList');
  if (hist) hist.addEventListener('click', (e) => {
    if (e.target.closest && e.target.closest('[data-task]')) setWorkspaceView('chat');
  });

  markSeg('chat');

  // 长按 500ms = 右键(位移 >10px 或滚动取消); 复用同一个 showCtxMenu
  const tree = $('fsTree');
  if (tree) {
    let lpTimer = 0, lpStart = null, lpFired = false;
    const cancelLp = () => { clearTimeout(lpTimer); lpTimer = 0; lpStart = null; };
    tree.addEventListener('touchstart', (e) => {
      if (e.touches.length !== 1) { cancelLp(); return; }
      const b = e.target.closest && e.target.closest('button[data-dir],button[data-file]');
      if (!b) { cancelLp(); return; }
      const t = e.touches[0];
      lpStart = { x: t.clientX, y: t.clientY };
      lpTimer = setTimeout(() => {
        lpFired = true;
        showCtxMenu({
          clientX: lpStart.x, clientY: lpStart.y, above: true,
          preventDefault() {}
        }, b.dataset.dir || b.dataset.file, !!b.dataset.dir);
        setTimeout(() => { lpFired = false; }, 700);
      }, 500);
    }, { passive: true });
    tree.addEventListener('touchmove', (e) => {
      if (!lpStart || !lpTimer || !e.touches[0]) return;
      const t = e.touches[0];
      if (Math.abs(t.clientX - lpStart.x) > 10 || Math.abs(t.clientY - lpStart.y) > 10) cancelLp();
    }, { passive: true });
    tree.addEventListener('touchend', cancelLp, { passive: true });
    tree.addEventListener('touchcancel', cancelLp, { passive: true });
    tree.addEventListener('click', (e) => {
      // 长按后浏览器还会补一个 click, 别顺手把文件打开了
      if (lpFired) { e.preventDefault(); e.stopPropagation(); lpFired = false; return; }
      // 点文件由 openFileTab → setWorkspaceView('preview') 负责切视图
    }, true);
  }

  // 任务列表: 下拉 60px 刷新(只做这一处, 会话页靠 SSE 自动更新)
  const list = $('taskList');
  if (list) {
    let y0 = 0, pulling = false;
    list.addEventListener('touchstart', (e) => {
      pulling = (list.scrollTop <= 0 && MOBILE.view === 'history' && !!e.touches[0]);
      y0 = pulling ? e.touches[0].clientY : 0;
    }, { passive: true });
    list.addEventListener('touchmove', (e) => {
      if (!pulling || !e.touches[0]) return;
      if (e.touches[0].clientY - y0 > 60) {
        pulling = false;
        AG.sig = '';
        loadTasks();
      }
    }, { passive: true });
    list.addEventListener('touchend', () => { pulling = false; }, { passive: true });
  }

  // 软键盘: 高度差写进 --kb, .cs-thread 用它撑底部 padding
  const vv = window.visualViewport;
  if (vv) {
    const syncKb = () => {
      const h = Math.max(0, window.innerHeight - vv.height - vv.offsetTop);
      document.documentElement.style.setProperty('--kb', h + 'px');
    };
    vv.addEventListener('resize', syncKb);
    vv.addEventListener('scroll', syncKb);
    syncKb();
  }

  // 返回键: 代码预览 → 文件树; 其它工作区视图 → 回主机(左边缘右滑不接管)
  window.addEventListener('popstate', () => {
    if (MOBILE.screen !== 'workspace') return;
    if (MOBILE.view === 'preview') setWorkspaceView('files');
    else leaveWorkspace();
  });
}

/* ============================ 启动 ============================ */

if (PAGE === 'agent') {
  initChatPage();
  if (IS_MOBILE) initMobile();
} else if (PAGE === 'tasks') {
  loadTasksPage();
  ['fAgent', 'fState', 'fLimit', 'fAllOrigin'].forEach(key => {
    const el = $(key);
    if (el) el.onchange = loadTasksPage;
  });
  $('btnReload').onclick = loadTasksPage;
  $('btnClose').onclick = closeDetail;
}
