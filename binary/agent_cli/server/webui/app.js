/* ===========================================================================
   app.js —— JZAgent 控制台通用核心层（桌面 / 手机共用，不含端 UI）
   职责：A2A 数据形状访问、状态、HTTP/SSE 常连与事件合并、任务队列、工作目录/文件 API。
   端 UI 通过 window.__JZ_UI__ / UI 注入渲染与交互实现：
     桌面 -> desktop-ui.js    手机 -> mobile-ui.js
   展示组件（消息/工具块/编辑器/附件/模型/Goal）在 shared-view.js。
   ========================================================================== */
window.__JZ_UI__ = window.__JZ_UI__ || {};
const UI = window.__JZ_UI__;

// 视图脚本: 元素查询限定在本视图片段内(spa.js 在加载脚本前设 window.__JZ_VIEW__)。
const VIEW = window.__JZ_VIEW__ || document;
const $ = function (id) {
  const el = VIEW.querySelector('#' + id);
  return el || document['getElementById'](id);
};

const api = (p) => '/api/' + p;
const QS = new URLSearchParams(location.search);
// URL 里的这个哨兵表示"当前是新建任务态", 刷新/窗口隐藏恢复都不能被历史任务顶掉。
const NEW_TASK_MARK = '__new__';
// 与群聊页共用的输入控件(common.js::JZ.composer), 由端 UI 赋值
let COMPOSER = null;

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
function selectedModel() { return MODEL_MEM; }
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
  if (UI.showFatal) UI.showFatal(text);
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
// Goal 任务进入 LLM 验证阶段时, cli 推 verify_start 并带上 server 分配的独立验证子任务 id;
// 直到 verify 事件回来, 主任务的 lastEventType 都停在 verify_start —— 据此显示「验证中」
// 而不是「执行中」, 并给出跳转验证上下文的入口。
const verifyTaskOf = (t) => meta(t).verifyTaskId || '';
const isVerifying = (t) => !!(isRunning(t) && meta(t).lastEventType === 'verify_start' && verifyTaskOf(t));
const stateText = (t) => (isVerifying(t) ? '验证中' : (STATE_LABEL[stateOf(t)] || stateOf(t)));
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
  if (m.costMs > 0) return JZ.fmtDuration(m.costMs);
  if (isRunning(t) && m.startMs) return JZ.fmtDuration(Math.max(0, Date.now() - m.startMs), 0);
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
  if (start && m.endMs && m.endMs >= start) return JZ.fmtDuration(m.endMs - start);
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
function hhmm(ms) {
  const d = new Date(ms);
  return String(d.getHours()).padStart(2, '0') + ':' + String(d.getMinutes()).padStart(2, '0');
}
function setConn(ok, reason) {
  if (ok) {
    CONN.fails = 0;
    if (!CONN.lost) return;
    CONN.lost = false; CONN.reason = '';
    if (UI.setConn) UI.setConn(CONN);
    return;
  }
  const why = reason || '网络中断';
  // 浏览器 offline 事件是权威的, 一次就算断; 其它(请求失败/超时)要连续 2 次。
  CONN.fails = (why === '浏览器已离线') ? 2 : CONN.fails + 1;
  if (CONN.fails < 2) return;
  if (CONN.lost && CONN.reason === why) return;   // 同一个原因不重复刷
  CONN.lost = true; CONN.reason = why; CONN.since = Date.now();
  if (UI.setConn) UI.setConn(CONN);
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
async function sendMessage({ agentId, prompt, contextId, taskId, rootDir, images, media, uploads, modelName, verifyMode, maxVerifyRounds, url }) {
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
  // 附件同步落盘到 cli 工作区的 .jzagent/upload/<server 分配的 taskId>/
  if (uploads && uploads.length) body.uploads = uploads;
  // 「接着说」: 复用这条任务的 taskId, 后端把这一轮追加进同一条记录
  if (taskId) body.taskId = taskId;
  // 插话: 服务端直接取 text 下发 HubPack_taskInput(cli addPendingRequest)
  if (url === 'tasks/interject') body.text = prompt;
  const r = await postJson(api(url || 'tasks'), body);
  if (!r.ok) return { ok: false, error: r.json.error || '下发失败' };
  return { ok: true, id: r.json.id, contextId: r.json.contextId,
           interjected: !!(r.json && r.json.interjected) };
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
  if (gone[AG.sel]) { AG.sel = ''; AG.sig = ''; UI.syncTaskUrl(NEW_TASK_MARK); }
  UI.renderSide(); UI.renderHead(); UI.renderTask(true, 'top'); UI.renderSendQueue();
  if ($('fPrompt')) UI.syncComposer();   // 删的正是那条在跑的: 输入框要立刻解锁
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
  const HIDDEN_EVENTS = ['submitted', 'start', 'task_start', 'task_end', 'system_prompt', 'context_compress'];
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
                 output: v.output || '',
                 verifyTaskId: v.verify_task_id || d.verify_task_id || '',
                 key: key || ('s' + e.seq) });
      continue;
    }
    if (type === 'verify_start') {
      // 验证进行中的可点击入口: 跳到 server 分配的独立验证子任务上下文
      out.push({ kind: 'verify_start',
                 verifyTaskId: d.verify_task_id || '',
                 key: key || ('s' + e.seq) });
      continue;
    }
    // 取消在底层就是一条 error(error 分类 = "cancel"), 显示成"取消"。
    // 实时事件的 canceled 嵌在 d.error.canceled(EventErrorData), ctx 历史重建则是扁平 d.canceled;
    // 两处都要认, 否则「任务已被 server 取消」这类实时取消会漏判、仍显示成「错误」。
    const isCancel = !!(d && (d.canceled || (d.error && d.error.canceled)));
    const et = (type === 'error' && isCancel) ? 'canceled' : type;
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
    UI.renderModel();
  }
}

/* ---- 工作目录: 每条任务都带着它(不改进程配置), 每个 agent 各记一份 ---- */
function isAbsPath(p) { return /^([A-Za-z]:[\\/]|\/)/.test(String(p || '')); }
/* project 就是工作区根目录; 下拉/标题显示末段目录名 */
function projName(p) {
  const s = String(p || '').replace(/[\\/]+$/, '');
  const i = Math.max(s.lastIndexOf('/'), s.lastIndexOf('\\'));
  return i >= 0 ? s.slice(i + 1) : s;
}
function normDir(p) { return String(p || '').replace(/\\/g, '/').replace(/\/+$/, ''); }
// 真正换工作区才关文件 tab; 同一目录换个写法不算。
function changeWorkdir(p) {
  const next = p || '';
  const changed = normDir(workdir()) !== normDir(next);
  workdirMemSet(AG.id, next);
  if (changed) UI.closeFileTabs();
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
  UI.syncComposer();
  UI.renderHead();
  if (UI.sideView() === 'files') UI.fsEnter(true);         // 文件树跟着工作区走
  else if (UI.sideView() === 'hosts') UI.loadHosts(true);  // 主机列表要更新"当前"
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
  if (UI.sideView() === 'hosts') UI.loadHosts(true);
}

async function removeRecentDir(agentId, p) {
  if (!agentId || !p) return;
  await loadUserSettings();
  const list = (USER_SETTINGS.data.recentDirs || [])
    .filter(d => !(d && d.agentId === agentId && d.path === p));
  try { await saveUserSetting('recentDirs', list); } catch (e) { return; }
  HOSTS.loaded = false;
  UI.loadHosts(true);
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
  // 深链 ?task=<id>(管理台「去控制台」/群聊「去控制台继续」/查看验证上下文): 目标任务
  // 可能属于与当前记住的不同的工作区。控制台按 workdir() 过滤列表, 不先对齐就把目标滤掉,
  // 落地后选不中它(看着像"没把任务显示出来")。先查一次详情拿它的工作区, 对齐到那个目录。
  const deepId = QS.get('task');
  if (deepId && deepId !== NEW_TASK_MARK) {
    try {
      const t = await getJson(api('tasks/detail?id=' + encodeURIComponent(deepId)));
      if (t && taskId(t) === deepId) AG.deepTask = t;
      const p = (t && (meta(t) || {}).project) || '';
      if (isAbsPath(p)) {
        workdirMemSet(AG.id, p);
        noteRecentDir(AG.id, p);
      }
    } catch (e) { /* 详情拿不到就按原工作区落地, 不阻断打开 */ }
  }
  // 打开控制台就把(对齐后的)工作区告诉 cli, 不必等用户再切一次
  const savedWd = workdirMem(AG.id);
  if (savedWd) notifyWorkspace(AG.id, savedWd);
}

async function loadTasks(fresh) {
  const wasEmpty = !AG.tasks.length;
  AG.tasksLoading = true;
  if (wasEmpty) UI.renderSide();     // 从"读取中"开始, 不要先闪一下"还没有任务"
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
    // 列表只回摘要(标题/状态/时间/用量), 不带事件/详情。已加载详情的任务保留
    // 本地事件表、上拉展开的更早页与 open 残片, 免得定时刷新把正在看的对话冲掉;
    // 其余任务等选中时按需 loadChatDetail 拉详情。
    AG.tasks = (data.tasks || [])
      .filter(t => !wd || (meta(t) || {}).project === wd)
      .map(t => {
        const id = taskId(t);
        const p = prev[id];
        if (p && AG.detailLoaded[id] === true) {
          const pf = meta(p), nf = meta(t);
          nf.events = pf.events || [];
          nf.eventsOffset = pf.eventsOffset || 0;
          nf.eventsTotal = pf.eventsTotal || 0;
          if (pf.open) nf.open = pf.open;
          AG.renderedSeq[id] = Math.max(Number(AG.renderedSeq[id]) || 0, maxEventSeq(t));
        }
        return t;
      });
  } catch (e) {
    AG.tasksLoading = false;
    if (wasEmpty) UI.renderSide();     // 失败时也把"读取中"撤掉, 交回"还没有任务"
    $('msg').textContent = '读取任务失败: ' + e;
    return;
  }
  AG.tasksLoading = false;
  AG.busy = AG.tasks.some(isRunning);
  // 深链兜底: 目标任务的 project 为空、或超出本页 limit=50 时, 它不在按工作区筛出的列表里。
  // 用 loadInfo 已拉到的详情补进列表一次, 保证深链一定能选中它; 选中后清掉避免反复插入。
  const deepWant = QS.get('task');
  if (AG.deepTask && deepWant && taskId(AG.deepTask) === deepWant &&
      !AG.tasks.some(t => taskId(t) === deepWant)) {
    AG.tasks.push(AG.deepTask);
    delete AG.deepTask;
  }
  if (fresh) {
    // 切换工作区 = 新会话: 不把上一条任务捡回来(否则聊天区还是旧目录的对话)
    AG.sel = '';
    AG.sig = null;
    UI.syncTaskUrl(NEW_TASK_MARK);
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

  UI.renderHead(); UI.renderTask(false, scrollMode); UI.renderSide(); UI.renderSendQueue(); UI.syncComposer();
  // 选中任务的详情(事件页)按需拉, 列表瘦身不带它们。
  if (AG.sel && AG.detailLoaded[AG.sel] !== true) loadChatDetail(AG.sel);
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
    UI.renderHead(); UI.renderSide(); UI.syncComposer();
    if (id === AG.sel) UI.renderTask(false, isRunning(t) ? 'bottom' : '');
    if (isTerminal(t)) { unwatch(); loadTasks(); UI.loadTerminal(); }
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
    if (AG.sel) UI.renderTask(false, '');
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
    UI.renderTask(true, '');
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
    UI.renderHead(); UI.renderSide(); UI.syncComposer();
    if (id === AG.sel) { AG.sig = ''; UI.renderTask(true, ''); }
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
  if (!m.chunk) { UI.renderHead(); UI.renderSide(); }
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
      } else if (id === AG.sel) UI.renderTask(false, '');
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
  UI.renderHead(); UI.syncComposer();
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
    if (m.taskId === AG.sel) { AG.sel = ''; UI.renderTask(true); }
    if (window.JzUI && known) JzUI.toast('这条任务已被删除', 'warn');
  });
  EVT.addEventListener('projects', (e) => {
    evtBeat();
    try { UI.applyHostsProjects(JSON.parse(e.data).projects); } catch (_) { /* 忽略坏帧 */ }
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
    UI.reloadChangedFileTabs(wd, m.changes);
    // 按变更路径精准失效受影响目录, 保留展开态与其余行(不再 fsEnter(true) 全清整树)
    if (UI.sideView() === 'files') UI.applyWorkspaceFileChanges(m);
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

function enqueueSend(item, owner) {
  SEND_QUEUE.push(Object.assign({ id: 'q' + (++SEND_QUEUE_SEQ), owner: owner }, item));
  UI.renderSendQueue();
  const box = $('sendQueue');
  if (box) box.open = true;
}

/* 某任务结束后调用(owner = 那条任务的 id): 只消费属于它的首项, 不碰别的任务的队列。 */
async function pumpSendQueue(owner) {
  const idx = SEND_QUEUE.findIndex(q => q.owner === owner);
  if (idx < 0 || SUBMIT_LOCK) return;
  // 若当前跑的不是这个 owner 的任务, 说明它已切走; 终态帧到来时该任务已结束, 直接发它的下一条。
  const q = SEND_QUEUE.splice(idx, 1)[0];
  UI.renderSendQueue();
  await submitOne(q);
}

/* 控制台对话上传: 把本次图片(同时直传多模态)与文件组装成 [{name, data}] 随任务提交,
   由 server 分配 taskId 后经控制面让 cli 落到 <工作区>/.jzagent/upload/<taskId>/,
   任务开跑前落盘完成。客户端不预分配 id, 也不单独发上传请求。 */
function taskUploads(item) {
  const files = [];
  (item.images || []).forEach((src, i) => {
    if (typeof src !== 'string' || src.indexOf(',') < 0) return;
    const mime = (src.slice(0, src.indexOf(',')).match(/data:image\/([a-zA-Z0-9.+-]+)/) || [])[1] || 'png';
    const ext = mime.toLowerCase().replace('jpeg', 'jpg').replace(/[^a-z0-9]/g, '') || 'png';
    files.push({ name: 'img-' + (i + 1) + '.' + ext, data: src.slice(src.indexOf(',') + 1) });
  });
  (item.media || []).forEach(m => {
    if (m && m.b64) files.push({ name: String(m.name || 'file').replace(/[\\/:*?"<>|]/g, '_'), data: m.b64 });
  });
  return files;
}

/* 真正把一条请求发出去(直接发送 / 队列消费都走这里)。
   item 是入队时快照的参数, 不用当前 UI 状态 —— 队列里每条保持提交时的模型/目录/会话。 */
async function submitOne(item) {
  const msg = $('msg');
  const ta = $('fPrompt');
  if (SUBMIT_LOCK) return false;
  // 附件必须能完整随任务落到 cli 工作区; 缺 b64 = 超过单次上限, 直接拒收, 不回退到公共空间
  const big = (item.media || []).find(m => m && !m.b64);
  if (big) {
    msg.textContent = '「' + big.name + '」超过 7MB，不能上传';
    return false;
  }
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
      uploads: taskUploads(item),
      modelName: item.modelName,
      taskId: item.taskId || '',
      contextId: item.contextId || '',
      rootDir: item.rootDir
    });
    (item.media || []).forEach(m => { if (m) delete m.b64; });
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
    UI.syncComposer();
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
  if (!item.taskId && r.id) UI.syncTaskUrl(r.id);   // 新建态: 哨兵 __new__ 换成真任务 id(首次选中)
  await loadTasks();
  if (r.id && (!viewId || viewId === r.id)) {
    await loadChatDetail(r.id, true);            // 强拉详情: 用户消息立刻出现在 chat view
    if (AG.sel === r.id) UI.renderTask(true, 'bottom');
  }
  return true;
}

/* 队列项「插话」: 直接下发 HubPack_taskInput -> cli 的 JZAgent::addPendingRequest,
   不等当前任务结束再 POST 一轮。刚好 cli 结束时服务端会自动降级成同 taskId 的普通「接着说」,
   连服务端都没接住也兜底走 submitOne —— 不弹插话失败。 */
async function interjectSend(item) {
  const text = String(item.text || '');
  if (!text) return await submitOne(item);
  let r = null;
  try {
    r = await sendMessage({
      agentId: item.agentId,
      prompt: text,
      images: (item.images || []).map(i => typeof i === 'string' ? i : i.dataUrl),
      media: item.media || [],
      uploads: taskUploads(item),
      modelName: item.modelName,
      taskId: item.owner || item.taskId || '',
      contextId: item.contextId || '',
      rootDir: item.rootDir,
      url: 'tasks/interject'
    });
    (item.media || []).forEach(m => { if (m) delete m.b64; });
  } catch (e) {
    if (window.console) console.warn('插话未送达, 改走普通提交', e);
  }
  if (!r || !r.ok) return await submitOne(item);
  if (r.contextId) ctxMemSet(item.agentId, r.contextId);
  AG.ctx = r.contextId || '';
  if (window.JzUI) JzUI.toast(r.interjected ? '已插话' : '已提交', 'ok');
  await loadTasks();
  if (r.id && (!AG.sel || AG.sel === r.id)) {
    await loadChatDetail(r.id, true);
    if (AG.sel === r.id) UI.renderTask(true, 'bottom');
  }
  return true;
}

async function doSend() {
  const ta = $('fPrompt');
  const msg = $('msg');
  // 富文本编辑器里的内联 chip -> 按出现顺序收集 dataUrl, chip 换成 [图N] 给模型看。
  // (底层 JZAgent::request(text, images) 把文字和图片拆成两个 part, 文字里没编号它就只能猜。)
  const rich = UI.richEditorText(ta);
  const split = UI.splitImageMarkers(rich.text, rich.images);
  const text = split.text;
  const imgs = split.images;
  const media = PENDING_MEDIA.slice();
  // 只发附件不发字也允许（后端 images / media 都单独认）
  if (!text && !imgs.length && !media.length) {
    msg.textContent = '先写点要它做的事，或加一个附件';
    ta.focus(); return;
  }
  if (!AG.id) { msg.textContent = '还没有 agent'; return; }
  const big = media.find(m => m && !m.b64);
  if (big) { msg.textContent = '「' + big.name + '」超过 7MB，不能上传'; return; }

  const item = {
    agentId: AG.id,
    text: text,
    images: imgs,
    media: media,
    modelName: selectedModel(),
    // 选中了哪条任务, 这一轮就追加到那条任务里(同一个 taskId, 聊天区连续);
    // 新建态由 server 分配 taskId, 附件随任务一起下发落盘。
    taskId: AG.sel || '',
    contextId: AG.sel ? '' : ctxMem(AG.id),
    rootDir: workdir()
  };

  // 有任务在跑 / 正在发: 只缓存到网页队列, 不直接 POST。当前任务返回后自动依次提交。
  if (queueRunning() || SUBMIT_LOCK) {
    enqueueSend(item, queueOwner());
    ta.innerHTML = ''; ta.style.height = '';
    UI.clearImgs();
    UI.clearMedia();
    msg.textContent = '已加入队列，当前任务返回后自动提交';
    if (window.JzUI) JzUI.toast('已加入队列', 'ok');
    return;
  }

  // 立刻发送
  const ok = await submitOne(item);
  if (ok) {
    ta.innerHTML = ''; ta.style.height = '';
    UI.clearImgs();                                 // 附件已经随请求发出去了, 清空待发队列
    UI.clearMedia();
    ta.focus();
  }
}

/* ---- 上下文窗口（任务卡片圆环用） ----
   默认模型来自 /api/agent 的 info.modelName; info.modelWindows 是 模型名 -> 窗口。 */
function modelContextWindow(name) {
  const info = AG.info || {};
  return Number((info.modelWindows || {})[name || ''] || 0) || 0;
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

