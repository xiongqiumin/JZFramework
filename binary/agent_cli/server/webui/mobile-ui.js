/* ===========================================================================
   mobile-ui.js —— 手机控制台 UI（与桌面 UI 完全分离）
   底部 tab「消息 / 控制台」由 app.html + spa.js 管；控制台内两级：
     L1 主机（选择主机与工作区） → L2 会话（该工作区的任务与对话）
   通用数据在 app.js，对话流/编辑器/附件/弹窗等端无关组件在 shared-view.js。
   ========================================================================== */
const MOBILE = { screen: 'hosts', agentId: '', dir: '' };
const HOSTS = { list: [], loaded: false, busy: false, collapsed: {}, sel: '', projects: null };

function on(id, fn) {
  const el = $(id);
  if (el) el.onclick = fn;
  return el;
}
function sideView() { return MOBILE.screen === 'workspace' ? 'chats' : 'hosts'; }

/* ---- L1 主机列表: 数据来自 /api/projects + 用户设置里的 recentDirs ---- */
function applyHostsProjects(arr) {
  HOSTS.projects = arr;
  if (!HOSTS.loaded || !Array.isArray(arr)) return;
  const recent = (USER_SETTINGS.data.recentDirs || []).filter(d => d && isAbsPath(d.path));
  const byId = {};
  arr.forEach(a => {
    if (!a || !a.agentId) return;
    byId[a.agentId] = { agentId: a.agentId, online: a.online !== false, rootDir: a.rootDir || '' };
  });
  recent.forEach(d => {
    if (!byId[d.agentId]) byId[d.agentId] = { agentId: d.agentId, online: false, rootDir: '' };
  });
  const seenAll = Object.create(null);
  HOSTS.list = Object.keys(byId).map(id => {
    const a = byId[id];
    const seen = Object.create(null);
    const dirs = [];
    recent.filter(d => d.agentId === a.agentId)
      .sort((x, y) => (y.lastMs || 0) - (x.lastMs || 0))
      .forEach(d => {
        if (seen[d.path] || seenAll[id + '|' + d.path]) return;
        seen[d.path] = 1; seenAll[id + '|' + d.path] = 1;
        dirs.push({ path: d.path, lastMs: d.lastMs || 0, count: d.count || 0 });
      });
    if (!dirs.length && a.rootDir) dirs.push({ path: a.rootDir });
    return { agentId: a.agentId, online: a.online, rootDir: a.rootDir || '', dirs: dirs };
  }).sort((x, y) => (y.online ? 1 : 0) - (x.online ? 1 : 0)
    || x.agentId.localeCompare(y.agentId));
  renderHosts();
}

async function loadHosts(force) {
  const box = $('hostsList');
  if (!box) return;
  if (HOSTS.loaded && !force) { renderHosts(); return; }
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
      ${open ? h.dirs.map(d => {
        const on = (d.path === cur && h.agentId === AG.id) ? ' is-on' : '';
        return `<button class="dir-row${on}" type="button"
          data-agent="${esc(h.agentId)}" data-dir="${esc(d.path)}" title="${esc(d.path)}">
          <span class="dir-row__name">${esc(projName(d.path))}</span>
          <span class="dir-row__path">${esc(d.path)}</span>
        </button>`;
      }).join('') : ''}
    </div>`;
  }).join('');

  // 点主机行 = 展开/折叠它下面的工作区
  box.querySelectorAll('.host-row').forEach(b => {
    b.onclick = () => {
      const id = b.dataset.agent;
      if (HOSTS.collapsed[id]) delete HOSTS.collapsed[id];
      else HOSTS.collapsed[id] = true;
      renderHosts();
    };
  });
  // 点工作区整行 = 直接进入该主机的会话
  box.querySelectorAll('.dir-row[data-dir]').forEach(b => {
    b.onclick = () => enterWorkspace(b.dataset.agent, b.dataset.dir, false);
  });
}

/* ---- L1 → L2: 进入某主机某工作区的会话 ---- */
function enterWorkspace(agentId, dir, fresh) {
  if (!agentId) return;
  const prevAgent = AG.id, prevDir = workdir();
  MOBILE.screen = 'workspace';
  MOBILE.agentId = agentId;
  MOBILE.dir = dir || workdir();
  AG.id = agentId;
  QS.set('id', agentId);
  if (prevAgent !== agentId || normDir(prevDir) !== normDir(MOBILE.dir)) UI.closeFileTabs();
  workdirMemSet(agentId, MOBILE.dir);
  notifyWorkspace(agentId, MOBILE.dir);

  const u = new URL(location.href);
  u.searchParams.set('id', agentId);
  u.searchParams.delete('dir');
  if (fresh) u.searchParams.delete('task');
  history.pushState({ ws: 1 }, '', u);

  $('hostsScreen').hidden = true;
  $('workScreen').hidden = false;
  showChatPane();
  loadInfo()
    .then(() => loadTasks(!!fresh))
    .then(() => { syncComposer(); })
    .catch((e) => {
      const sub = $('headSub'); if (sub) sub.textContent = '读取失败: ' + e;
      const box = $('thread');
      if (box) box.innerHTML = `<div class="jz-empty">拿不到这台 agent 的信息：${esc(String(e))}</div>`;
    });
}

/* ---- L2 → L1: 返回主机 ---- */
function leaveWorkspace() {
  MOBILE.screen = 'hosts';
  MOBILE.agentId = '';
  MOBILE.dir = '';
  document.body.classList.remove('in-preview');
  $('workScreen').hidden = true;
  $('hostsScreen').hidden = false;
  const u = new URL(location.href);
  u.searchParams.delete('id');
  u.searchParams.delete('dir');
  u.searchParams.delete('task');
  u.searchParams.delete('view');
  history.replaceState(null, '', u);
  loadHosts(true);
}

function showHistory() {
  $('chatPane').hidden = true;
  $('historyScreen').hidden = false;
  renderSide();
}
function showChatPane() {
  $('historyScreen').hidden = true;
  $('chatPane').hidden = false;
}

/* ---- 头部 / 输入区 / 历史列表（手机布局） ---- */
function renderHead() {
  const info = AG.info || {};
  const online = info.online !== false;
  const title = $('headTitle');
  if (title) title.textContent = AG.id || '控制台';
  document.body.dataset.state = !online ? 'offline'
    : (AG.busy || AG.tasks.some(isRunning)) ? 'busy' : 'idle';

  // 取消跟着当前选中的任务(AG.sel)走, 切换任务时按钮显隐与目标都跟着变
  const cur = AG.sel ? taskById(AG.sel) : null;
  const running = cur && isRunning(cur) ? cur : null;
  const acts = $('headActs');
  if (acts) {
    acts.innerHTML = running
      ? '<button class="jz-btn jz-btn--sm jz-btn--ghost" id="btnCancelTask" type="button">取消</button>'
      : '';
    const c = $('btnCancelTask');
    if (c) c.onclick = async () => {
      c.disabled = true;
      const r = await cancelTask(taskId(running));
      if (window.JzUI) JzUI.toast(r.ok ? '已请求取消' : '取消失败：' + r.error, r.ok ? 'warn' : 'fail');
      loadTasks();
    };
  }
}

function syncGoalHint() {
  const el = $('goalHint');
  if (!el) return;
  // 跟随当前选中任务(AG.sel), 切任务时随之消失, 与「取消任务」按钮同口径
  const cur = AG.sel ? taskById(AG.sel) : null;
  const on = !!(cur && isRunning(cur) && (meta(cur) || {}).verifyMode === 'llm');
  el.classList.toggle('hidden', !on);
}

function syncComposer() {
  const ta = $('fPrompt');
  const send = $('btnSend');
  const msg = $('msg');
  if (!ta || !send || !msg) return;
  const running = AG.tasks.some(isRunning);
  const online = !AG.info || AG.info.online !== false;
  ta.disabled = false;
  send.disabled = !online;
  const ph = !online ? '该 agent 已离线，只能看历史'
    : running ? '任务执行中 · 写下一条进队列'
    : '说点什么…（点发送）';
  if (COMPOSER) COMPOSER.placeholder(ph); else ta.setAttribute('data-ph', ph);
  if (!online) {
    msg.dataset.blocked = '1';
    msg.textContent = '该 agent 已离线，只能查看历史';
  } else if (msg.dataset.blocked === '1') {
    msg.dataset.blocked = ''; msg.textContent = '';
  }
  renderModel();
  syncGoalHint();
}

function renderSide() {
  const box = $('taskList');
  if (!box) return;
  const list = AG.tasks || [];
  if (!list.length) {
    box.innerHTML = '<div class="jz-empty">还没有任务。<br>写一句，点「发送」。</div>';
    return;
  }
  // 正在运行的置顶(不受日期分组限制), 其余按天分组: 今天 / 昨天 / 更早, 组内按提交时间倒序
  const now = new Date();
  const startOf = (d) => new Date(d.getFullYear(), d.getMonth(), d.getDate()).getTime();
  const today = startOf(now), yest = today - 86400000;
  const groups = { '运行中': [], '今天': [], '昨天': [], '更早': [] };
  const bySubmit = (a, b) => (Number(meta(b).startMs) || 0) - (Number(meta(a).startMs) || 0);
  list.filter(isRunning).sort(bySubmit).forEach(t => groups['运行中'].push(t));
  list.filter(t => !isRunning(t)).sort(bySubmit).forEach(t => {
    const ms = Number(meta(t).startMs) || 0;
    const key = ms >= today ? '今天' : ms >= yest ? '昨天' : '更早';
    groups[key].push(t);
  });
  box.innerHTML = Object.keys(groups).filter(k => groups[k].length).map(k => `
    <div class="ag-group">${k} <span class="ag-group__n">${groups[k].length}</span></div>
    ${groups[k].map(t => {
      const id = taskId(t);
      const sel = id === AG.sel ? ' is-sel' : '';
      const prompt = esc(taskListPrompt(t) || stateText(t));
      return `<div class="ag-item${sel}" data-task="${esc(id)}">
        <button class="ag-item__text" type="button" data-open="${esc(id)}">${prompt}</button>
        <span class="ag-item__time">${shortTime(meta(t).startMs)}</span>
        <button class="ag-del" type="button" data-del="${esc(id)}" title="删除">×</button>
      </div>`;
    }).join('')}`).join('');

  box.querySelectorAll('[data-open]').forEach(b => {
    b.onclick = () => { selectTask(b.dataset.open, true); showChatPane(); };
  });
  box.querySelectorAll('[data-del]').forEach(b => {
    b.onclick = async () => {
      const ok = await JzUI.confirm('删除这条任务记录？', { danger: true, title: '删除任务', okText: '删除' });
      if (ok) deleteTaskRecords([b.dataset.del]);
    };
  });
}

/* ---- 通用控件与页面绑定 ---- */
function initMobileUI() {
  on('btnHostsRefresh', () => loadHosts(true));
  on('btnHostsMore', openSettings);
  on('btnMore', openSettings);
  on('btnSettings', openSettings);
  on('btnSetClose', closeSettings);
  on('btnSetSave', saveSettings);
  on('btnBackHosts', leaveWorkspace);
  on('btnHistory', showHistory);
  on('btnNewTask', () => { startNewTask(); showChatPane(); });
  on('btnJumpLatest', jumpToLatest);

  const dlg = $('dlgSettings');
  if (dlg) dlg.addEventListener('click', (ev) => { if (ev.target === dlg) closeSettings(); });

  const threadBox = $('thread');
  if (threadBox) threadBox.addEventListener('scroll', updateJumpLatest, { passive: true });
  document.addEventListener('click', (ev) => {
    const el = ev.target && ev.target.closest ? ev.target.closest('.cs-load') : null;
    if (el) {
      const seq = Number(el.getAttribute('data-seq'));
      if (AG.sel && seq) loadFullEvent(AG.sel, seq);
    }
  });

  const upPick = $('upPick');
  if (upPick) upPick.innerHTML = JZ.fileMenuHtml();
  COMPOSER = JZ.composer({
    root: VIEW.querySelector('.jz-composer.cs-composer'),
    input: $('fPrompt'),
    send: $('btnSend'),
    file: $('fUp'),
    imgList: $('imgList'),
    rich: true,
    placeholder: '说点什么…（点发送）',
    enterToSend: false,          // 手机输入法: Enter 只换行, 点按钮发送
    onSend: doSend,
    onFiles: (files) => {
      const all = Array.from(files || []);
      const imgs = all.filter(f => f && /^image\//.test(f.type || ''));
      const medias = all.filter(f => f && !!mediaKindOf(f));
      const rest = all.filter(f => f && !/^image\//.test(f.type || '') && !mediaKindOf(f));
      if (imgs.length) addImageFiles(imgs);
      if (medias.length) addMediaFiles(medias);
      if (rest.length) addOtherFiles(rest);
      if (!imgs.length && !medias.length && !rest.length) {
        const msg = $('msg'); if (msg) msg.textContent = '没有收到文件';
      }
    },
    onPasteImg: (file, done) => pasteImageInline(file, done),
    onDelImg: (i) => { PENDING_IMGS.splice(i, 1); renderImgs(); }
  });

  const imgList = $('imgList');
  if (imgList) imgList.addEventListener('click', (ev) => {
    const b = ev.target && ev.target.closest ? ev.target.closest('[data-delm]') : null;
    if (!b) return;
    PENDING_MEDIA.splice(Number(b.dataset.delm), 1);
    renderMedia();
  });

  on('btnModel', toggleModelMenu);
  document.addEventListener('click', (ev) => {
    if (ev.target && ev.target.closest && ev.target.closest('.model-pick')) return;
    closeModelMenu();
  });

  // 历史列表: 下拉 60px 刷新
  const hist = $('taskList');
  if (hist) {
    let y0 = 0, pulling = false;
    hist.addEventListener('touchstart', (e) => {
      pulling = (hist.scrollTop <= 0 && !!e.touches[0]);
      y0 = pulling ? e.touches[0].clientY : 0;
    }, { passive: true });
    hist.addEventListener('touchmove', (e) => {
      if (!pulling || !e.touches[0]) return;
      if (e.touches[0].clientY - y0 > 60) { pulling = false; AG.sig = ''; loadTasks(); }
    }, { passive: true });
    hist.addEventListener('touchend', () => { pulling = false; }, { passive: true });
  }

  // 软键盘: 高度差写进 --kb, 会话区用它撑底部 padding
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

  // 返回键: 历史/会话 → 回主机
  window.addEventListener('popstate', () => {
    if (MOBILE.screen === 'workspace') leaveWorkspace();
  });
  document.addEventListener('visibilitychange', () => {
    if (!document.hidden && MOBILE.screen === 'workspace') loadTasks();
  });

  // 一条常连(下行): 任务事件 + agent 快照 + 删除通知
  openEvents();
  window.addEventListener('offline', () => setConn(false, '浏览器已离线'));
  window.addEventListener('online', () => { setConn(true); if (MOBILE.screen === 'workspace') loadTasks(); });

  // 落地 L1 主机页; 带 ?id= 的书签直达该主机的会话
  loadHosts(true);
  const id = QS.get('id');
  if (id) enterWorkspace(id, QS.get('dir') || '', false);
}

/* ============================ UI 适配注入 ============================ */
Object.assign(UI, {
  isMobile: true,
  setConn(c) {
    const bar = $('connBar');
    if (!bar) return;
    if (!c.lost) { bar.classList.add('hidden'); return; }
    const t = $('connText');
    if (t) t.textContent = '连接断开：' + c.reason + '（' + hhmm(c.since) + '）· 正在自动重连…';
    bar.classList.remove('hidden');
  },
  showFatal(text) { const el = $('msg'); if (el) el.textContent = text; },
  sideView,
  renderHead, syncComposer, renderSide, renderHosts, loadHosts, applyHostsProjects,
  renderTask, syncTaskUrl, startNewTask, selectTask,
  updateJumpLatest, jumpToLatest, threadAtBottom, ensureThreadDelegates,
  loadOlderEvents, observeOlder,
  renderSendQueue, renderModel, toggleModelMenu, closeModelMenu,
  openSettings, closeSettings, saveSettings,
  clearImgs, clearMedia, richEditorText, splitImageMarkers,
  closeNav() {},
  activateTab(name) { if (name === 'chat') showChatPane(); },
  // 手机端不做文件树/代码预览/终端, 空实现接住 core 的刷新信号
  fsEnter() {}, closeFileTabs() {}, applyWorkspaceFileChanges() {},
  reloadChangedFileTabs() {}, loadTerminal() {}
});

initMobileUI();
