/* ===========================================================================
   mobile-ui.js —— 手机控制台 UI（与桌面 UI 完全分离）
   底部 tab「消息 / 控制台」由 app.html + spa.js 管；控制台内两级：
     L1 主机（选择主机与工作区） → L2 会话（该工作区的任务与对话）
   通用数据在 app.js，对话流/编辑器/附件/弹窗等端无关组件在 shared-view.js。
   ========================================================================== */
const MOBILE = { screen: 'hosts', agentId: '', dir: '', histOpen: false };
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
      <!-- ＋ 新增工作区: 首次使用时 recentDirs 是空的, 只有 rootDir 一项 ——
           没有这个按钮就再也加不出第二个目录(桌面有, 手机端以前漏了)。 -->
      <button class="host-add" type="button" data-add="${esc(h.agentId)}"
        title="在 ${esc(h.agentId)} 上打开文件夹" aria-label="新增工作区">＋</button>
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
  // ＋ 新增工作区: 手机端没有桌面的目录选择弹窗(输入路径 + 候选列表), 用最省事的办法 ——
  // 直接问一句路径。留空/取消就不动。存进 recentDirs, 下次这台主机就有它了。
  box.querySelectorAll('.host-add[data-add]').forEach(b => {
    b.onclick = async (ev) => {
      ev.stopPropagation();
      const id = b.dataset.add;
      const p = (window.prompt ? window.prompt('在 ' + id + ' 上打开哪个文件夹？\n输入绝对路径，例如 C:/work/pro', '') : '');
      const path = String(p || '').trim();
      if (!path || !isAbsPath(path)) {
        if (path) JzUI.toast('不是绝对路径：' + path, 'warn');
        return;
      }
      b.disabled = true;
      try { await noteRecentDir(id, path.replace(/[\/\\]+$/, '')); } catch (e) {}
      enterWorkspace(id, path.replace(/[\/\\]+$/, ''), false);
    };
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
  // ⚠ 压一条历史项: 不然系统返回键会跳过"会话记录"直接回主机(用户以为返回键坏了)。
  //   已经开着历史时再点一次不重复压。
  if (!MOBILE.histOpen) {
    MOBILE.histOpen = true;
    history.pushState({ hist: 1 }, '', location.href);
  }
}
function showChatPane() {
  const wasHist = MOBILE.histOpen;
  $('historyScreen').hidden = true;
  $('chatPane').hidden = false;
  MOBILE.histOpen = false;
  // 从历史页回到对话: showHistory 压的那条要退掉, 否则下一次返回先退一条看不见的
  // 历史项(按了像没反应)。back() 会再触发一次 popstate —— 那时 histOpen 已是 false,
  // 不会绕圈。
  if (wasHist) history.back();
}
/* 顶栏「新建」: 清空选中 → 输入框写新任务。与历史页里的「＋ 新建」同一件事,
   但常用流程(看完一个任务顺手开新的)不该逼用户先绕进历史页。 */
function newTaskHere() {
  startNewTask();
  showChatPane();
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

/* ---- ⋯ 更多菜单(底部抽屉) ----------------------------------------------
   手机隐藏了顶部页头(app.html 的 #siteHeader 在 is-mobile 下不显示), 于是
   「退出 / 管理后台 / 我是谁」在手机上没有入口 —— 这些收进顶栏的 ⋯。
   以前 ⋯ 直接开 Goal 弹窗: 图标写着"更多"、内容只有一个功能, 语义也不对。
   两个 section 各有一份 sheet(#moreSheet / #moreSheet2), bindMoreSheet 各自绑。 */
function bindMoreSheet(btnId, sheetId, nameId) {
  const btn = $(btnId), sheet = $(sheetId);
  if (!btn || !sheet) return;
  // 当前用户来自 spa.js 拿到的 /api/auth/me(window.JZ_ME)。
  // ⚠ 视图是懒加载的: me 请求可能还没回来脚本就跑了 —— 所以 paint 要能在
  //   JZ_ME 到位后再调一次(openMoreSheet 里也调), 否则菜单里一直写着"当前用户"。
  const paint = () => {
    const me = window.JZ_ME;
    const n = $(nameId);
    if (!n) return;
    n.textContent = (me && me.name)
      ? (me.name + (me.role === 'superadmin' ? ' · 超级管理员'
                      : (me.role === 'admin' ? ' · 管理员' : '')))
      : '当前用户';
    const mg = sheet.querySelector('[data-more="manage"]');
    if (mg) mg.hidden = !(me && (me.role === 'admin' || me.role === 'superadmin'));
  };
  const open = () => { paint(); sheet.classList.remove('hidden'); btn.setAttribute('aria-expanded', 'true'); };
  const close = () => { sheet.classList.add('hidden'); btn.setAttribute('aria-expanded', 'false'); };
  btn.onclick = () => { sheet.classList.contains('hidden') ? open() : close(); };
  sheet.addEventListener('click', (ev) => {
    const it = ev.target && ev.target.closest ? ev.target.closest('[data-more]') : null;
    if (it) {
      close();
      const act = it.dataset.more;
      if (act === 'goal') openSettings();
      else if (act === 'manage') navTo('/manage');
      else if (act === 'logout') logout();
      return;
    }
    if (ev.target && ev.target.closest && ev.target.closest('[data-more-close]')) close();
  });
  paint();
}
async function logout() {
  try { await fetch('/api/auth/logout', { method: 'POST', credentials: 'same-origin' }); } catch (e) {}
  location.replace('/login');
}
/* 站内跳转: spa.js 在 window 上挂了 JZNavigate(客户端路由, 不重载文档);
   它没就绪(或将来改名)就退回整页导航 —— 别点了没反应。 */
function navTo(p) {
  if (window.JZNavigate) window.JZNavigate(p);
  else location.href = p;
}

/* ---- 通用控件与页面绑定 ---- */
function initMobileUI() {
  on('btnHostsRefresh', () => loadHosts(true));
  bindMoreSheet('btnHostsMore', 'moreSheet', 'moreUserName');
  bindMoreSheet('btnMore', 'moreSheet2', 'moreUserName2');
  on('btnSettings', openSettings);
  on('btnSetClose', closeSettings);
  on('btnSetSave', saveSettings);
  on('btnBackHosts', leaveWorkspace);
  on('btnHistory', showHistory);
  on('btnNewTask', newTaskHere);
  on('btnNewTaskHead', newTaskHere);   // 会话页顶栏的「＋」: 不必先进历史页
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

  // 返回键: 会话记录 → 回对话; 会话 → 回主机。
  // ⚠ 顺序不能反: 会话页开着历史时, 返回键要先把历史收回去(showChatPane),
  //   不能一路跳到主机 —— 那是用户没想到的。
  window.addEventListener('popstate', () => {
    if (MOBILE.histOpen) { MOBILE.histOpen = false; showChatPane(); return; }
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
