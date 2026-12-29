/* ===========================================================================
   desktop-ui.js —— 桌面控制台 UI（布局、导航、侧栏/文件树、事件绑定）
   与手机 UI 完全分离；通用数据与协议在 app.js，展示组件在 shared-view.js。
   ========================================================================== */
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
  // 正在运行的永远排最前(不受日期分组限制), 组内也按提交时间倒序;
  // 其余每个分组里按"用户最后一次发请求的时间"倒序; 只看用户请求, 回复不顶帖。
  const bySubmit = (a, b) => lastMs(b) - lastMs(a);
  const runningTasks = AG.tasks.filter(isRunning).sort(bySubmit);
  const buckets = [[], [], [], []];
  AG.tasks.filter(t => !isRunning(t)).sort(bySubmit)
    .forEach(t => buckets[dayBucket(lastMs(t))].push(t));
  let html = '';
  if (runningTasks.length) {
    html += `<div class="ag-group">运行中 <span class="ag-group__n">${runningTasks.length}</span></div>`
      + runningTasks.map(sideItemHtml).join('');
  }
  buckets.forEach((arr, i) => {
    if (!arr.length) return;
    html += `<div class="ag-group">${DAY_BUCKETS[i]} <span class="ag-group__n">${arr.length}</span></div>`
      + arr.map(sideItemHtml).join('');
  });
  // 首次拉取还没回来时别急着说"还没有任务"——那只是还没拿到, 不是真的空
  box.innerHTML = html || (AG.tasksLoading
    ? '<div class="jz-empty">读取中…</div>'
    : `<div class="jz-empty">还没有任务。<br>写一句，Enter 发送。</div>`);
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
// 抽屉只属于桌面/平板侧栏; 手机端是 L1/L2 两级页面, 不用 is-nav
function openNav() { const el = $('app'); if (el) el.classList.add('is-nav'); }
function closeNav() { const el = $('app'); if (el) el.classList.remove('is-nav'); }


function renderHead() {
  const info = AG.info || {};
  const title = $('headTitle');
  const sub = $('headSub');
  const acts = $('headActs');
  const online = info.online !== false;
  // 手机没有全站抬头(品牌由 site-header.css 隐藏), 控制台自己要有标题:
  // 主机列表页显示「控制台」, 进了工作区显示 agent / 工作区名。
  title.textContent = AG.id || 'agent';
  // 工作区 = 这条任务要跑的目录(侧栏可切换); 完整路径放 title
  // 模型不放这里: 它是每条任务可换的, 只在输入区底部的模型胶囊里显示/切换。
  const proj = workdir() || info.rootDir || info.project || '';
  const curTask = AG.sel ? taskById(AG.sel) : null;
  const verifying = curTask && isVerifying(curTask);
  const vHref = verifying ? ('/agent?id=' + encodeURIComponent(AG.id || '') +
      '&task=' + encodeURIComponent(verifyTaskOf(curTask))) : '';
  let busyBadge = '<span class="jz-badge jz-badge--info">执行中</span>';
  if (verifying) {
    busyBadge = `<a class="jz-badge jz-badge--info cs-verify__link" href="${esc(vHref)}" `
      + 'target="_blank" rel="noopener" title="点击查看验证上下文">验证中 ↗</a>';
  }
  sub.innerHTML = `${esc(info.name || '')}${proj ? ' · 工作区 <code title="' + esc(proj) + '">' + esc(projName(proj)) + '</code>' : ''}`
    + ' · ' + (online ? (AG.busy ? busyBadge
                                : '<span class="jz-badge jz-badge--ok">空闲</span>')
                      : '<span class="jz-badge">离线</span>');

  // 对话上方只留"当前选中的这条任务正在跑, 要不要停": 取消跟着 AG.sel 走,
  // 切换任务时按钮显隐与目标都跟着变; 删除走左栏每条任务的 ×,
  // 全部任务走管理后台「任务记录」页(不占对话的地方)。
  const cur = AG.sel ? taskById(AG.sel) : null;
  const running = cur && isRunning(cur) ? cur : null;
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
    : running ? '任务执行中 · 写下一条进队列，返回后自动提交（Enter 入队）'
    : '说一下要它做什么，Enter 发送';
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

/* Goal 提示跟随当前选中任务(AG.sel): 只有它是一条在跑的 Goal 任务才显示,
   切换任务时随之消失, 与「取消任务」按钮同口径。 */
function syncGoalHint() {
  const el = $('goalHint');
  if (!el) return;
  const cur = AG.sel ? taskById(AG.sel) : null;
  const on = !!(cur && isRunning(cur) && (meta(cur) || {}).verifyMode === 'llm');
  el.classList.toggle('hidden', !on);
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
    return;
  }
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
}
function closeTab(id) {
  const i = ED.list.findIndex(t => t.id === id);
  if (i < 0 || ED.list[i].kind === 'chat') return;      // 对话不给关
  revokeTabImg(ED.list[i]);
  ED.list.splice(i, 1);
  if (ED.act === id) activateTab((ED.list[i] || ED.list[i - 1] || ED.list[0]).id);
  else renderTabs();
}
/* 关掉除 keepId 外的所有文件 tab(会话 tab 常驻); keepId 为空 = 关全部 */
function closeFileTabsExcept(keepId) {
  const next = ED.list.filter(t => t.kind === 'chat' || t.id === keepId);
  if (next.length === ED.list.length) return;
  ED.list.filter(t => !next.includes(t)).forEach(revokeTabImg);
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
  ED.list.filter(t => t.kind === 'file').forEach(revokeTabImg);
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
  doomed.forEach(revokeTabImg);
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
/* 图片文件: 预览区用 <img> 直接渲染, 不再当文本解码。
   /api/fs/raw 带 download=1 时服务端不截断(可拿全量字节), 前端自己包 Blob 交给 <img>。 */
const IMAGE_MIME = {
  png: 'image/png', jpg: 'image/jpeg', jpeg: 'image/jpeg', gif: 'image/gif',
  webp: 'image/webp', svg: 'image/svg+xml', bmp: 'image/bmp', ico: 'image/x-icon',
  avif: 'image/avif',
};
function imageMime(path) { return IMAGE_MIME[fileExt(path)] || ''; }
function revokeTabImg(t) {
  if (t && t.imgUrl) { try { URL.revokeObjectURL(t.imgUrl); } catch (e) {} t.imgUrl = ''; }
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
    // 图片: 用 <img> 显示, 居中等比缩放(见 .prev-body.is-image)
    if (t.imgUrl) {
      body.classList.add('is-image');
      body.classList.remove('hljs', 'is-empty');
      body.style.removeProperty('--ln-w');
      body.innerHTML = `<img class="prev-img" src="${esc(t.imgUrl)}" alt="${esc(t.title || '')}">`;
    }
    // 无法预览(二进制/读取失败): 提示直接居中显示在预览正文区, 不再挤在顶栏 meta
    else if (t.notice) {
      body.classList.add('is-empty');
      body.classList.remove('hljs', 'is-image');
      body.innerHTML = `<div class="jz-empty">${esc(t.notice)}</div>`;
    } else {
      body.classList.remove('is-empty', 'is-image');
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
  if (copy) copy.disabled = !t.text || !!t.notice || !!t.imgUrl;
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
  if (edById(id)) { activateTab(id); return; }
  const seg = String(path).replace(/[\\/]+$/, '').split(/[\\/]/);
  const t = { id, kind: 'file', path, title: seg[seg.length - 1] || path, text: '', note: '读取中…' };
  ED.list.push(t);
  activateTab(id);
  await loadFileTab(t);
}

/* 真正去服务端读文件内容: 首次打开和 fileWatch 命中后的重读都走这里。
   重读期间保持旧 t.text 不动, 失败只改 note —— 不闪白屏。 */
async function loadFileTab(t) {
  const id = t.id;
  const show = () => { if (ED.act === id) paintFileTab(t); };
  const mime = imageMime(t.path);
  let r = null;
  try {
    // 图片带 download=1: 服务端不按首段 512KB 截断, 拿全量再包 Blob 渲染
    r = await fetchT(api('fs/raw') + '?path=' + encodeURIComponent(t.path) +
      (AG.id ? '&agentId=' + encodeURIComponent(AG.id) : '') +
      (mime ? '&download=1' : ''), null, 15000);
  }
  catch (e) { t.notice = '读取失败：' + netReason(e); t.note = ''; show(); return; }
  if (!r || !r.ok) {
    let msg = 'HTTP ' + (r ? r.status : '?');
    try { msg = await r.text(); } catch (e) {}
    t.notice = msg; t.note = ''; show(); return;
  }
  const size = Number(r.headers.get('X-File-Size') || 0);
  const bytes = new Uint8Array(await r.arrayBuffer());
  if (mime) {
    revokeTabImg(t);
    t.imgUrl = URL.createObjectURL(new Blob([bytes], { type: mime }));
    t.text = '';
    t.notice = '';
    t.note = `IMAGE · ${fmtSize(size)}`;
    show(); return;
  }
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
    placeholder: '说一下要它做什么，Enter 发送',
    enterToSend: true,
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
        else if (act === 'upload') uploadInto(CTX.isDir ? CTX.path : dirOf(CTX.path));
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
  setSideView('chats');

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
  m.querySelectorAll('[data-act="new-dir"],[data-act="new-file"],[data-act="upload"],[data-sep]').forEach(el => {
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

/* 文件树右键「上传文件…」: 把本地文件直接传到目标 cli 的工作区目录。
   走 /api/fs/upload(与 /api/fs/raw 下载对称), 服务端经 fsReq write 在 cli 本机落盘。
   单次上限 7MB(控制面单包 10MB 留余量); 同名文件覆盖前先确认。 */
async function uploadInto(dir) {
  if (!dir) return;
  const inp = document.createElement('input');
  inp.type = 'file';
  inp.multiple = true;
  inp.style.display = 'none';
  document.body.appendChild(inp);
  inp.onchange = async () => {
    const files = Array.from(inp.files || []);
    inp.remove();
    if (!files.length) return;
    const MAX = 7 * 1024 * 1024;
    const existing = ((FS.nodes[dir] || {}).files || []).map(f => f.name);
    let ok = 0, fail = 0;
    for (const f of files) {
      if (f.size > MAX) {
        if (window.JzUI) JzUI.toast('「' + f.name + '」超过 7MB，暂不支持单次上传', 'warn');
        fail++;
        continue;
      }
      const name = String(f.name || 'file').replace(/[\\/:*?"<>|]/g, '_');
      if (existing.indexOf(name) >= 0) {
        let yes = true;
        if (window.JzUI && JzUI.confirm)
          yes = await JzUI.confirm('「' + name + '」已存在，覆盖吗？',
                                   { title: '上传文件', okText: '覆盖' });
        if (!yes) { fail++; continue; }
      }
      try {
        const b64 = await readFileBase64(f);
        const r = await postJson(api('fs/upload'), {
          agentId: AG.id, root: workdir(), path: dir + '/' + name, data: b64
        }, 60000);
        if (!r.ok) throw new Error((r.json && r.json.error) || '上传失败');
        ok++;
      } catch (e) {
        fail++;
        if (window.JzUI) JzUI.toast('「' + name + '」上传失败：' + (e && e.message ? e.message : e), 'fail');
      }
    }
    if (ok > 0) {
      delete FS.nodes[dir];
      await fsLoad(dir);
      fsRender();
    }
    if (window.JzUI) JzUI.toast('上传完成：成功 ' + ok + (fail ? '，失败/跳过 ' + fail : ''),
                                ok > 0 ? 'ok' : 'warn');
  };
  inp.click();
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


/* ============================ UI 适配注入与启动 ============================ */
Object.assign(UI, {
  isMobile: false,
  setConn(c) {
    const bar = $('connBar');
    if (!bar) return;
    if (!c.lost) { bar.classList.add('hidden'); return; }
    const t = $('connText');
    if (t) t.textContent = '连接断开：' + c.reason + '（' + hhmm(c.since) + '）· 正在自动重连…';
    bar.classList.remove('hidden');
  },
  showFatal(text) { const el = $('msg'); if (el) el.textContent = text; },
  sideView() { return SIDE.view; },
  renderSide, renderHead, renderTask, syncComposer, syncTaskUrl, renderSendQueue,
  renderModel, loadHosts, loadTerminal, fsEnter, closeFileTabs,
  applyHostsProjects, applyWorkspaceFileChanges, reloadChangedFileTabs,
  clearImgs, clearMedia, richEditorText, splitImageMarkers
});

initChatPage();
