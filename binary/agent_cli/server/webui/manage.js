// 管理后台: 用户 / 群聊(成员+上下文) / 任务记录 / 计费 / bot
(function () {
  'use strict';

  // 与 chat.js 同款: 查询限定在本视图片段内(views/manage.frag.html), 避免拿到别的视图的同名 id。
  const VIEW = window.__JZ_VIEW__ || document;
  const $ = function (id) {
    const el = VIEW.querySelector('#' + id);
    return el || document['getElementById'](id);
  };
  const isAdminRole = function (role) { return role === 'admin' || role === 'superadmin'; };
  const roleLabel = function (role) {
    if (role === 'bot') return '助手';        // 兜底: bot 行不该出现在用户表里
    return role === 'superadmin' ? '超级管理员' : (role === 'admin' ? '管理员' : '成员');
  };

  const TASK_STATE_LABEL = {
    TASK_STATE_SUBMITTED: '排队中', TASK_STATE_WORKING: '执行中',
    TASK_STATE_COMPLETED: '已完成', TASK_STATE_FAILED: '失败',
    TASK_STATE_CANCELED: '已取消', TASK_STATE_REJECTED: '已拒绝',
    TASK_STATE_INPUT_REQUIRED: '需要补充输入'
  };
  const TASK_STATE_BADGE = {
    TASK_STATE_SUBMITTED: 'info', TASK_STATE_WORKING: 'info',
    TASK_STATE_COMPLETED: 'ok', TASK_STATE_FAILED: 'fail',
    TASK_STATE_CANCELED: 'warn', TASK_STATE_REJECTED: 'warn',
    TASK_STATE_INPUT_REQUIRED: 'warn'
  };
  const taskMeta = function (t) { return (t && t.metadata) || {}; };
  const taskState = function (t) { return (t && t.status && t.status.state) || ''; };
  const taskAgent = function (t) { return taskMeta(t).agentId || ''; };
  const taskId = function (t) { return (t && t.id) || ''; };
  function taskPrompt(t) {
    // 列表只回摘要(无 history), 首句走 firstPrompt; 老数据兜底查 history。
    const first = taskMeta(t).firstPrompt;
    if (first) return String(first).trim();
    const history = (t && t.history) || [];
    for (let i = 0; i < history.length; i++) {
      const m = history[i];
      if (!m || (m.role !== 'ROLE_USER' && m.role !== 'user')) continue;
      const parts = (m.parts || []).map(function (p) { return p.text || ''; }).join('');
      if (parts.trim()) return parts.trim();
    }
    return taskMeta(t).prompt || '';
  }
  function taskCost(t) {
    const ms = Number(taskMeta(t).costMs) || 0;
    if (ms > 0) return JZ.fmtDuration(ms);
    const st = Number(taskMeta(t).startMs) || 0;
    if (st && taskState(t) === 'TASK_STATE_WORKING') return JZ.fmtDuration(Math.max(0, Date.now() - st), 0);
    return '—';
  }
  const S = { me: null, users: [], invites: [], bots: [], clis: [], schedules: [],
    spaceId: '', channelId: '', channelName: '' };

  // ---------------------------------------------------------------- 弹窗
  function dialog(title, bodyHtml, footHtml) {
    $('dlgTitle').textContent = title;
    $('dlgBody').innerHTML = bodyHtml;
    $('dlgFoot').innerHTML = footHtml || '<button class="jz-btn jz-btn--ghost" data-close="1">关闭</button>';
    $('dlg').hidden = false;
    Array.prototype.forEach.call($('dlg').querySelectorAll('[data-close]'), function (el) {
      el.addEventListener('click', function () { $('dlg').hidden = true; });
    });
  }
  $('dlgX').addEventListener('click', function () { $('dlg').hidden = true; });
  // 弹窗内"删一行"(远端节点列表等动态行): 统一在 dlgBody 上代理一次, 不随弹窗重复绑定
  $('dlgBody').addEventListener('click', function (e) {
    if (!e.target || !e.target.getAttribute || !e.target.getAttribute('data-row-del')) return;
    const row = e.target.closest ? e.target.closest('.jz-dyn-row') : null;
    if (row && row.parentNode) row.parentNode.removeChild(row);
  });

  // 复制到剪贴板: https 走 clipboard(), 内网 http 里 navigator.clipboard 可能不存在, 退回临时 textarea
  function copyText(text) {
    if (navigator.clipboard && window.isSecureContext) {
      navigator.clipboard.writeText(text);
      return;
    }
    const ta = document.createElement('textarea');
    ta.value = text;
    ta.style.position = 'fixed';
    ta.style.opacity = '0';
    document.body.appendChild(ta);
    ta.select();
    try { document.execCommand('copy'); } catch (e) { /* 复制失败就让用户手动选中 */ }
    document.body.removeChild(ta);
  }

  function passwordDialog(title, password, extra) {
    dialog(title,
      (extra ? '<div class="kv" style="margin-bottom:8px">' + extra + '</div>' : '') +
      '<div class="jz-label">新密码（只显示这一次，请立即复制）</div>' +
      '<div class="token-box" id="pwBox">' + JZ.esc(password) + '</div>',
      '<button class="jz-btn jz-btn--primary" id="pwCopy">复制</button>' +
      '<button class="jz-btn jz-btn--ghost" data-close="1">关闭</button>');
    $('pwCopy').addEventListener('click', function () {
      copyText($('pwBox').textContent);
      JZ.toast('已复制', 'ok');
    });
  }

  // ---------------------------------------------------------------- 注册邀请
  // 账号只有一条创建路径: 管理员生成一次性链接, 用户打开 /register?invite=code 自己填名字+密码。
  // 用户页「注册邀请」子 tab: 「+ 生成邀请链接」→ 选有效期 → 弹窗显示本次链接 + 复制;
  // 子 tab 内表格列出全部链接（状态/有效期/复制链接）。
  function inviteStateLabel(s) {
    if (s === 'used') return '<span class="jz-badge jz-badge--info">已使用</span>';
    if (s === 'expired') return '<span class="jz-badge jz-badge--warn">已过期</span>';
    return '<span class="jz-badge jz-badge--ok">可用</span>';
  }

  function renderInvites() {
    const tb = $('inviteTable').querySelector('tbody');
    tb.innerHTML = S.invites.map(function (inv) {
      return '<tr>' +
        '<td class="jz-table__mono" style="max-width:420px;overflow:hidden;text-overflow:ellipsis">' +
        JZ.esc(inv.url) + '</td>' +
        '<td>' + inviteStateLabel(inv.state) + '</td>' +
        '<td class="jz-table__mono">' + (inv.expiresAt ? JZ.fmtTime(inv.expiresAt) : '不过期') + '</td>' +
        '<td class="jz-table__num">' +
        (inv.state === 'active'
          ? '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-copy="' + JZ.esc(inv.url) + '">复制链接</button>'
          : '<span style="opacity:.4">—</span>') +
        '</td></tr>';
    }).join('') || '<tr><td colspan="4" class="empty">还没有邀请链接</td></tr>';

    Array.prototype.forEach.call(tb.querySelectorAll('[data-copy]'), function (el) {
      el.addEventListener('click', function () {
        copyText(el.dataset.copy);
        JZ.toast('链接已复制, 发给对方即可', 'ok');
      });
    });
  }

  function loadInvites() {
    return JZ.api('/api/admin/invites').then(function (j) {
      S.invites = j.invites || [];
      renderInvites();
    });
  }

  $('btnNewInvite').addEventListener('click', function () {
    dialog('生成邀请链接',
      '<div class="jz-field"><label class="jz-label">有效期</label>' +
      '<select class="jz-input" id="invDays">' +
      '<option value="1">1 天</option>' +
      '<option value="7" selected>7 天</option>' +
      '<option value="30">30 天</option>' +
      '<option value="0">永不过期</option>' +
      '</select></div>' +
      '<div class="kv" style="color:var(--jz-text-dim)">一条链接只能注册一个账号，用掉即作废。</div>',
      '<button class="jz-btn jz-btn--primary" id="invOk">生成</button>' +
      '<button class="jz-btn jz-btn--ghost" data-close="1">取消</button>');
    $('invOk').addEventListener('click', function () {
      const days = parseInt($('invDays').value, 10) || 0;
      JZ.api('/api/admin/invites', { method: 'POST', body: { expiresDays: days } })
        .then(function (j) {
          dialog('邀请链接已生成',
            '<div class="token-box" id="invUrl">' + JZ.esc(j.url) + '</div>' +
            '<div class="kv" style="color:var(--jz-text-dim)">把这条链接发给对方，他自己填名字就能注册。</div>',
            '<button class="jz-btn jz-btn--primary" id="invCopy">复制链接</button>' +
            '<button class="jz-btn jz-btn--ghost" data-close="1">关闭</button>');
          $('invCopy').addEventListener('click', function () {
            copyText($('invUrl').textContent);
            JZ.toast('已复制', 'ok');
          });
          return loadInvites();
        })
        .catch(function (e) { JZ.toast(e.message, 'fail'); });
    });
  });

  // ---------------------------------------------------------------- 用户
  function renderUsers() {
    const tb = $('userTable').querySelector('tbody');
    // 用户表只列真人账号; bot(role='bot')在「bot」页管理, 不混进来
    const users = S.users.filter(function (u) { return u.role !== 'bot'; });
    tb.innerHTML = users.map(function (u) {
      const superAdmin = u.role === 'superadmin';
      const self = !!(S.me && S.me.id === u.id);
      const lockedStatus = superAdmin || self;
      // 自己那行给「修改密码」(要旧密码, 不踢自己); 别人的行才是管理员「重置密码」(随机 + 踢线)。
      // 超级管理员密码只能本人改, 别人的行只显示 —。
      return '<tr>' +
        '<td>' + JZ.esc(u.name) + '</td>' +
        '<td>' + roleLabel(u.role) + '</td>' +
        '<td>' + (u.status === 'active'
          ? '<span class="jz-badge jz-badge--ok">正常</span>'
          : '<span class="jz-badge jz-badge--fail">禁用</span>') + '</td>' +
        '<td class="jz-table__mono">' + JZ.fmtTime(u.createdAt) + '</td>' +
        '<td class="jz-table__mono">' + (u.lastLoginAt ? JZ.fmtTime(u.lastLoginAt) : '—') + '</td>' +
        '<td class="jz-table__num">' +
        (self
          ? '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-changepw="1">修改密码</button>'
          : (superAdmin
            ? '<span title="超级管理员密码只能本人修改" style="opacity:.4">—</span>'
            : '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-resetpw="' + JZ.esc(u.id) + '">重置密码</button>')) + ' ' +
        (lockedStatus
          ? '<span title="超级管理员不可禁用；也不能操作自己" style="opacity:.4">—</span>'
          : '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-toggle="' + JZ.esc(u.id) +
            '" data-status="' + JZ.esc(u.status) + '">' +
            (u.status === 'active' ? '禁用' : '启用') + '</button>') +
        '</td></tr>';
    }).join('') || '<tr><td colspan="6" class="empty">还没有用户</td></tr>';

    Array.prototype.forEach.call(tb.querySelectorAll('[data-resetpw]'), function (el) {
      el.addEventListener('click', function () {
        if (!confirm('重置密码? 该用户的所有会话会立即失效。')) return;
        JZ.api('/api/admin/user/update', {
          method: 'POST', body: { id: el.dataset.resetpw, resetPassword: true }
        }).then(function (j) {
          passwordDialog('密码已重置', j.password);
          return loadUsers();
        }).catch(function (e) { JZ.toast(e.message, 'fail'); });
      });
    });
    // 自己那行: 复用页头的改密弹窗(site-header.js 暴露的 JZPassword), 不再复制一份表单
    Array.prototype.forEach.call(tb.querySelectorAll('[data-changepw]'), function (el) {
      el.addEventListener('click', function () {
        if (window.JZPassword) window.JZPassword.open();
        else JZ.toast('改密码面板未加载，请刷新页面', 'warn');
      });
    });
    Array.prototype.forEach.call(tb.querySelectorAll('[data-toggle]'), function (el) {
      el.addEventListener('click', function () {
        const next = el.dataset.status === 'active' ? 'disabled' : 'active';
        JZ.api('/api/admin/user/update', {
          method: 'POST', body: { id: el.dataset.toggle, status: next }
        }).then(loadUsers).catch(function (e) { JZ.toast(e.message, 'fail'); });
      });
    });
  }

  function loadUsers() {
    return JZ.api('/api/admin/users').then(function (j) {
      S.users = j.users || [];
      renderUsers();
    });
  }

  // ---------------------------------------------------------------- 群成员(底层仍是空间, UI 不再暴露这个概念)
  function openSpace(id) {
    S.spaceId = id;
    JZ.api('/api/admin/space/detail?id=' + encodeURIComponent(id)).then(function (sp) {
      S.spaceMembers = sp.members || [];
      const members = S.spaceMembers.map(function (m) {
        return '<span class="chip">' + JZ.esc(m.name || m.userId) +
          (m.kind === 'bot' ? ' <span style="opacity:.6">BOT</span>' : '') +
          '<span class="x" data-rm="' + JZ.esc(m.kind) + '|' + JZ.esc(m.userId) + '">×</span></span>';
      }).join('') || '<span class="empty">还没有成员</span>';

      $('spaceDetail').innerHTML =
        '<div class="bar"><b style="font-size:14px">' + JZ.esc(sp.name) + '</b><span class="sp"></span>' +
        '<button class="jz-btn jz-btn--ghost jz-btn--sm" id="btnInvite">邀请成员 / bot</button></div>' +
        '<div class="chips">' + members + '</div>';

      Array.prototype.forEach.call($('spaceDetail').querySelectorAll('[data-rm]'), function (el) {
        el.addEventListener('click', function () {
          const parts = el.dataset.rm.split('|');
          JZ.api('/api/admin/space/members', {
            method: 'POST',
            body: { spaceId: id, remove: [{ kind: parts[0], id: parts[1] }] }
          }).then(function () { openSpace(id); }).catch(function (e) { JZ.toast(e.message, 'fail'); });
        });
      });
      $('btnInvite').addEventListener('click', function () { inviteDialog(id); });
    }).catch(function (e) {
      $('spaceDetail').innerHTML = '<div class="empty">' + JZ.esc(e.message) + '</div>';
    });
  }

  function showChannelList() {
    $('channelListWrap').hidden = false;
    $('memberDetail').hidden = true;
    $('ctxDetail').hidden = true;
    S.channelId = '';
    S.channelName = '';
  }

  function openMembers(spaceId, name) {
    S.spaceId = spaceId;
    S.channelName = name;
    $('channelListWrap').hidden = true;
    $('memberDetail').hidden = false;
    $('ctxDetail').hidden = true;
    $('memberDetailName').textContent = '# ' + name;
    openSpace(spaceId);
  }

  function openCtx(spaceId, channelId, name) {
    S.spaceId = spaceId;
    S.channelId = channelId;
    S.channelName = name;
    $('channelListWrap').hidden = true;
    $('memberDetail').hidden = true;
    $('ctxDetail').hidden = false;
    $('ctxDetailName').textContent = '# ' + name;
    loadCtx(channelId);
  }

  Array.prototype.forEach.call(VIEW.querySelectorAll('[data-back-channels]'), function (el) {
    el.addEventListener('click', showChannelList);
  });

  function inviteDialog(spaceId) {
    JZ.api('/api/admin/bots').then(function (bj) {
      const bots = bj.bots || [];
      const inSpace = (S.spaceMembers || []).map(function (m) { return m.kind + '|' + m.userId; });
      const candidates = [];
      S.users.forEach(function (u) {
        if (u.status === 'active' && inSpace.indexOf('user|' + u.id) < 0) {
          candidates.push({ kind: 'user', id: u.id, name: u.name });
        }
      });
      bots.forEach(function (b) {
        if (inSpace.indexOf('bot|' + b.userId) < 0) {
          candidates.push({ kind: 'bot', id: b.userId, name: b.name + (b.online ? '' : '（离线）') });
        }
      });
      const opts = candidates.map(function (c) {
        return '<option value="' + c.kind + ':' + JZ.esc(c.id) + '">' + JZ.esc(c.name) + '</option>';
      }).join('') || '<option value="">（没有可邀请的对象）</option>';

      dialog('邀请进群聊',
        '<div class="jz-field"><label class="jz-label">选择成员</label>' +
        '<select class="jz-input" id="invTarget">' + opts + '</select></div>',
        '<button class="jz-btn jz-btn--primary" id="invOk">加入</button>' +
        '<button class="jz-btn jz-btn--ghost" data-close="1">取消</button>');

      $('invOk').addEventListener('click', function () {
        const value = $('invTarget').value;
        const at = value.indexOf(':');
        if (at <= 0) { JZ.toast('没有可邀请的对象', 'warn'); return; }
        const add = [{ kind: value.slice(0, at), id: value.slice(at + 1) }];
        JZ.api('/api/admin/space/members', { method: 'POST', body: { spaceId: spaceId, add: add } })
          .then(function () {
            $('dlg').hidden = true;
            openSpace(spaceId);
            loadChannelsAdmin();
          })
          .catch(function (e) { JZ.toast(e.message, 'fail'); });
      });
    });
  }

  // ---------------------------------------------------------------- bot
  // 定义在 server(bots 表), 管理台直接增删改; cli 只在派活时收下定义并执行。
  // bot 表格里"这一轮由谁做"那一格: 前台接待 / 委托给某人 / 它自己干活。
  function botRouteCell(b) {
    const rt = b.route || '';
    if (rt === 'bot')
      return '<span class="jz-badge jz-badge--ok">前台接待</span>' +
        '<div style="font-size:10.5px;color:var(--jz-muted)">只路由，要动手的交给后台</div>';
    if (rt.indexOf('user:') === 0)
    {
      const uid = rt.slice(5);
      const u = (S.users || []).find(function (x) { return x.id === uid; });
      return '<span class="jz-badge jz-badge--warn">委托后台</span>' +
        '<div style="font-size:10.5px;color:var(--jz-muted)">→ ' +
        JZ.esc(u ? u.name : uid) + '</div>';
    }
    return '<span style="font-size:10.5px;color:var(--jz-muted)">它自己干活</span>';
  }

  function renderBots() {
    const tb = $('botTable').querySelector('tbody');
    tb.innerHTML = S.bots.map(function (b, i) {
      return '<tr>' +
        '<td>' + JZ.esc(b.name) + '</td>' +
        '<td class="jz-table__mono">' + JZ.esc(b.userId) + '</td>' +
        '<td>' + JZ.esc(b.agentName || b.agentId) + '</td>' +
        '<td class="jz-table__mono">' + JZ.esc(b.dir || '—') + '</td>' +
        '<td class="jz-table__mono">' + JZ.esc(b.model || '—') + '</td>' +
        '<td class="jz-table__mono">' + JZ.esc((b.tools || []).join(', ') || '（无工具）') + '</td>' +
        '<td>' + botRouteCell(b) + '</td>' +
        '<td>' + (!b.enabled
          ? '<span class="jz-badge jz-badge--warn">已停用</span>'
          : (b.online
            ? '<span class="jz-badge jz-badge--ok">在线</span>'
            : '<span class="jz-badge jz-badge--warn">离线</span>')) + '</td>' +
        '<td class="jz-table__num">' +
          '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-bot-edit="' + i + '">编辑</button> ' +
          '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-bot-del="' + i + '">删除</button>' +
        '</td>' +
        '</tr>';
    }).join('') || '<tr><td colspan="9" class="empty">还没有 bot，点右上「+ 新建 bot」创建</td></tr>';
  }

  function loadBots() {
    return JZ.api('/api/admin/bots').then(function (j) {
      S.bots = j.bots || [];
      renderBots();
      if (!$('botTable').dataset.bound) {
        $('botTable').dataset.bound = '1';
        $('botTable').addEventListener('click', function (e) {
          const ed = e.target.getAttribute && e.target.getAttribute('data-bot-edit');
          const del = e.target.getAttribute && e.target.getAttribute('data-bot-del');
          if (ed !== null && ed !== undefined) {
            const b = S.bots[Number(ed)];
            if (b) botDialog(b);
          } else if (del !== null && del !== undefined) {
            const b = S.bots[Number(del)];
            if (!b) return;
            if (!confirm('删除 bot「' + b.name + '」？定义会删掉，历史消息保留。')) return;
            JZ.api('/api/admin/bots', { method: 'POST', body: { action: 'delete', userId: b.userId } })
              .then(function () { loadBots(); JZ.toast('已删除', 'ok'); })
              .catch(function (err) { JZ.toast(err.message, 'fail'); });
          }
        });
      }
    });
  }

  function botDialog(bot) {
    const isNew = !bot;
    // bot 不继承 cli: 新建时给一个独立目录的默认值( bots/<随机后缀> ), 让用户改;
    // 模型没有默认值, 必须自己填(填 cli llm.models 里的名字)。
    const b = bot || {
      name: '', agentId: '', description: '', tools: [], memory: false, enabled: true,
      dir: 'bots/bot-' + Date.now().toString(36), model: '', route: ''
    };
    const tools = (b.tools || []).join(', ');
    const mem = b.memory === true ? '1' : '0';
    // 已存 bot 用过的模型名做候选(手填也允许 —— cli 可能配了多个模型)
    const modelHint = (S.bots || []).map(function (x) { return x.model; })
      .filter(Boolean).filter(function (v, i, a) { return a.indexOf(v) === i; });
    // 路由候选: 前台接待(只路由, 不挂工具) / 自己干活 / 委托给某个人。
    // 「委托给…」的候选 = 企业内的**人**(不含 bot): 用户列表这时多半已加载(管理台先读用户)。
    const route = b.route || '';
    const routeSelf = (route === '' || route === 'bot') ? 'bot' : (route.indexOf('user:') === 0 ? 'user' : 'self');
    const userOpts = (S.users || []).filter(function (u) { return u.role !== 'bot'; })
      .map(function (u) {
        return '<option value="user:' + JZ.esc(u.id) + '"' +
          (route === 'user:' + u.id ? ' selected' : '') + '>' +
          JZ.esc(u.name) + (u.role === 'admin' || u.role === 'superadmin' ? '（管理员）' : '') +
          '</option>';
      }).join('');
    const body =
      '<div class="jz-field"><label class="jz-label">名字</label>' +
      '<input class="jz-input" id="botName" value="' + JZ.esc(b.name) + '"></div>' +
      '<div class="jz-field"><label class="jz-label">所属 cli（agentId）</label>' +
      '<input class="jz-input" id="botAgent" value="' + JZ.esc(b.agentId) + '" placeholder="例: cli-test"></div>' +
      '<div class="jz-field"><label class="jz-label">人格 / 提示词</label>' +
      '<textarea class="jz-input" id="botDesc" rows="3">' + JZ.esc(b.description) + '</textarea></div>' +
      '<div class="jz-field"><label class="jz-label">产物目录（必填，相对 cli rootDir）</label>' +
      '<input class="jz-input" id="botDir" value="' + JZ.esc(b.dir) + '" placeholder="例: bots/mybot"></div>' +
      '<div class="jz-field"><label class="jz-label">固定模型（必填，不继承 cli）</label>' +
      '<input class="jz-input" id="botModel" value="' + JZ.esc(b.model) + '" list="botModelList" placeholder="例: jz-ai-model">' +
      '<datalist id="botModelList">' +
      modelHint.map(function (m) { return '<option value="' + JZ.esc(m) + '">'; }).join('') +
      '</datalist></div>' +
      // 路由: bot 在群里被 @ 时这一轮由谁承接。前台 = 只路由不做任务(不挂终端/文件/联网工具)。
      '<div class="jz-field"><label class="jz-label">这一轮由谁做</label>' +
      '<select class="jz-input" id="botRouteMode">' +
        '<option value="bot"' + (routeSelf === 'bot' ? ' selected' : '') + '>' +
          '前台接待（只路由：能答就答，要动手的活交给后台的 bot）</option>' +
        '<option value="self"' + (routeSelf === 'self' ? ' selected' : '') + '>' +
          '它自己干活（挂全套工具，和以前一样）</option>' +
        '<option value="user"' + (routeSelf === 'user' ? ' selected' : '') + '>' +
          '委托给某个人（由那个人在那台 cli 上做）</option>' +
      '</select>' +
      '<select class="jz-input" id="botRouteUser" hidden style="margin-top:6px">' +
        '<option value="">（选人）</option>' + userOpts +
      '</select>' +
      '<div class="jz-label" id="botRouteHint" ' +
        'style="margin-top:4px;font-size:11.5px;color:var(--jz-muted)"></div></div>' +
      '<div class="jz-field"><label class="jz-label">工具白名单（逗号分隔，空 = 不给任何工具）</label>' +
      '<input class="jz-input" id="botTools" value="' + JZ.esc(tools) + '"></div>' +
      '<div class="jz-field"><label class="jz-label">记忆（1 = 开，0 / 空 = 关）</label>' +
      '<input class="jz-input" id="botMem" value="' + JZ.esc(mem) + '"></div>';
    dialog(isNew ? '新建 bot' : '编辑 bot：' + b.name, body,
      '<button class="jz-btn jz-btn--primary" id="botOk">保存</button>' +
      '<button class="jz-btn jz-btn--ghost" data-close="1">取消</button>');
    // 选「委托给某个人」时才露出选人下拉, 并把已存的那个人的名字显示出来。
    const modeSel = $('botRouteMode');
    const userSel = $('botRouteUser');
    const syncRoute = function () {
      const isUser = modeSel.value === 'user';
      userSel.hidden = !isUser;
      if (isUser && route.indexOf('user:') === 0) userSel.value = route;
      $('botRouteHint').textContent =
        modeSel.value === 'bot'
          ? '前台 bot 不挂终端/文件/联网工具：一句话能答的直接答，要动手的用 call_bot 交给后台的 bot；还能查任务进度、中止当前这一轮。'
          : (isUser
             ? '群里显示的仍是 bot 的名字，实际由选中的那个人做（带全套工具）。'
             : 'bot 自己做任务：按下面的工具白名单挂工具。');
    };
    modeSel.addEventListener('change', syncRoute);
    syncRoute();
    $('botOk').addEventListener('click', function () {
      const payload = {
        action: isNew ? 'create' : 'update',
        name: $('botName').value.trim(),
        agentId: $('botAgent').value.trim(),
        description: $('botDesc').value,
        dir: $('botDir').value.trim(),
        model: $('botModel').value.trim(),
        memory: false
      };
      if (!isNew) payload.userId = b.userId;
      if (!payload.name) { JZ.toast('名字不能为空', 'warn'); return; }
      if (!payload.dir) { JZ.toast('产物目录不能为空（每个 bot 一个独立目录）', 'warn'); return; }
      if (!payload.model) { JZ.toast('固定模型不能为空（bot 不继承 cli）', 'warn'); return; }
      payload.memory = $('botMem').value.trim() === '1';
      payload.tools = $('botTools').value.split(',')
        .map(function (s) { return s.trim(); })
        .filter(function (s) { return s; });
      // 路由: 前台 = 'bot'(cli 只给它挂路由类工具); 自己干活 = ''(不写这一项, 服务端按空处理);
      //       委托 = 'user:<id>'(必须选人)。
      if (modeSel.value === 'bot') payload.route = 'bot';
      else if (modeSel.value === 'user')
      {
        if (!userSel.value) { JZ.toast('选一位承接这件事的人', 'warn'); return; }
        payload.route = userSel.value;
      }
      else payload.route = '';
      JZ.api('/api/admin/bots', { method: 'POST', body: payload })
        .then(function () {
          $('dlg').hidden = true;
          loadBots();
          JZ.toast('已保存', 'ok');
        })
        .catch(function (err) { JZ.toast(err.message, 'fail'); });
    });
  }

  $('btnRefreshBots').addEventListener('click', function () {
    loadBots().then(function () { JZ.toast('已刷新', 'ok'); });
  });
  $('btnNewBot').addEventListener('click', function () { botDialog(null); });

  // ---------------------------------------------------------------- CLI / 远端节点
  // 节点(link 模式 agent_node)的定义真源在 server: agents.json + 这个页面。
  // cli 配置文件里没有 nodes[], 连上控制面后按这份清单建连接; 保存即对在线 cli 下发。
  function cliNodeCell(c) {
    const rt = {};
    (c.runtime || []).forEach(function (n) { rt[n.name] = n; });
    const nodes = c.nodes || [];
    if (!nodes.length) return '<span style="opacity:.6">（无，纯本地执行）</span>';
    return nodes.map(function (n) {
      const r = rt[n.name];
      let badge = '';
      if (r) {
        badge = r.online
          ? '<span class="jz-badge jz-badge--ok">在线</span>'
          : '<span class="jz-badge jz-badge--warn">离线</span>';
      } else if (c.online) {
        badge = '<span class="jz-badge jz-badge--warn">未生效</span>';
      }
      return '<div class="jz-table__mono">' + JZ.esc(n.name) + ' → ' +
        JZ.esc(n.host + ':' + n.port) + ' ' + badge + '</div>';
    }).join('');
  }

  function cliRuntimeCell(c) {
    const rt = c.runtime || [];
    if (!c.online) return '<span style="opacity:.6">—</span>';
    if (!rt.length) return '<span style="opacity:.6">（没有节点）</span>';
    return rt.map(function (n) {
      const state = n.error
        ? JZ.esc(n.error)
        : JZ.esc((n.shell || '') + (n.busy ? ' · 忙' : ''));
      return '<div class="jz-table__mono">' + JZ.esc(n.name) + '：' +
        (n.online ? state : ('离线 ' + (n.error ? JZ.esc(n.error) : ''))) + '</div>';
    }).join('');
  }

  // 状态: 在线/离线 + 停用。表里没有的 cli 连不上, 所以这里列出来的都是已注册的。
  function cliStatusCell(c) {
    let s = c.online
      ? '<span class="jz-badge jz-badge--ok">' + (c.busy ? '在线（忙）' : '在线') + '</span>'
      : '<span class="jz-badge jz-badge--warn">离线</span>';
    if (!c.enabled) s += ' <span class="jz-badge jz-badge--warn">已停用</span>';
    return s;
  }

  function cliActionsHtml(c, i) {
    return '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-cli-nodes="' + i + '">节点</button> ' +
      '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-cli-reset="' + i + '">重置 token</button> ' +
      '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-cli-toggle="' + i + '">' +
        (c.enabled ? '停用' : '启用') + '</button> ' +
      '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-cli-del="' + i + '">注销</button>';
  }

  function renderClis() {
    const tb = $('cliTable').querySelector('tbody');
    tb.innerHTML = S.clis.map(function (c, i) {
      return '<tr>' +
        '<td class="jz-table__mono">' + JZ.esc(c.agentId) +
          (c.name && c.name !== c.agentId ? ' / ' + JZ.esc(c.name) : '') + '</td>' +
        '<td>' + cliStatusCell(c) + '</td>' +
        '<td class="jz-table__mono">' + JZ.esc(c.modelName || '—') + '</td>' +
        '<td class="jz-table__mono" style="max-width:230px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap" title="' +
          JZ.esc(c.rootDir || '') + '">' + JZ.esc(c.rootDir || '—') + '</td>' +
        '<td>' + cliNodeCell(c) + '</td>' +
        '<td>' + cliRuntimeCell(c) + '</td>' +
        '<td class="jz-table__num">' + cliActionsHtml(c, i) + '</td></tr>';
    }).join('') || '<tr><td colspan="7" class="empty">还没有注册过 cli。点右上角「+ 注册 CLI」' +
      '填一个 id（= cli 配置里的 server.agentId），把发下来的 token 写进那台 cli 的 server.token，' +
      'server.hubToken 填 server config 的 hub.token</td></tr>';
  }

  function cliPost(payload) {
    return JZ.api('/api/admin/clis', { method: 'POST', body: payload });
  }

  function loadClis() {
    return JZ.api('/api/admin/clis').then(function (j) {
      S.clis = j.clis || [];
      renderClis();
      if (!$('cliTable').dataset.bound) {
        $('cliTable').dataset.bound = '1';
        $('cliTable').addEventListener('click', function (e) {
          const attr = e.target.getAttribute;
          if (!attr) return;
          const pick = function (name) {
            const v = attr.call(e.target, name);
            return (v === null || v === undefined) ? null : Number(v);
          };
          let i;
          if ((i = pick('data-cli-nodes')) !== null) {
            const c = S.clis[i];
            if (c) cliNodesDialog(c);
          } else if ((i = pick('data-cli-reset')) !== null) {
            const c = S.clis[i];
            if (c && confirm('重置 ' + c.agentId + ' 的 token？\n旧 token 立刻失效，那台 cli 要改成新 token 才能再上线。')) {
              const tok = randomCliToken();
              cliPost({ action: 'reset', agentId: c.agentId, token: tok })
                .then(function (r) { cliTokenDialog(c.agentId, c.name, r.token); loadClis(); })
                .catch(function (err) { JZ.toast(err.message, 'fail'); });
            }
          } else if ((i = pick('data-cli-toggle')) !== null) {
            const c = S.clis[i];
            if (c) {
              cliPost({ action: c.enabled ? 'disable' : 'enable', agentId: c.agentId })
                .then(function () {
                  JZ.toast(c.enabled ? '已停用（在线连接已断开）' : '已启用', 'ok');
                  loadClis();
                })
                .catch(function (err) { JZ.toast(err.message, 'fail'); });
            }
          } else if ((i = pick('data-cli-del')) !== null) {
            const c = S.clis[i];
            if (c && confirm('注销 ' + c.agentId + '？\n它的 token 立即作废、在线连接被断开；重新接入要再注册一次。')) {
              cliPost({ action: 'delete', agentId: c.agentId })
                .then(function () { JZ.toast('已注销', 'ok'); loadClis(); })
                .catch(function (err) { JZ.toast(err.message, 'fail'); });
            }
          }
        });
      }
    });
  }

  // token 是握手派生密钥的密码串, 不要求十六进制: 任意 8~256 位可见 ASCII(不含空格)即可
  const TOKEN_RE = /^[\x21-\x7e]{8,256}$/;

  // 随机 token: 32 字节 -> 64 位十六进制(只是"随手给一个够长的串", 不是格式要求)
  function randomCliToken() {
    const n = 32;
    const buf = new Uint8Array(n);
    if (window.crypto && window.crypto.getRandomValues) {
      window.crypto.getRandomValues(buf);
    } else {
      for (let i = 0; i < n; i++) buf[i] = Math.floor(Math.random() * 256);
    }
    let out = '';
    for (let i = 0; i < n; i++) out += (buf[i] < 16 ? '0' : '') + buf[i].toString(16);
    return out;
  }

  // 注册一台 cli: 填 id(= cli 配置里的 server.agentId) + 名称 + token(页面随机生成, 也可自己改)
  function cliRegisterDialog() {
    dialog('注册 CLI',
      '<p class="jz-label" style="margin-top:0">注册后这台 cli 才有接入 token；' +
      '把 id 与 token 一起写进那台机器配置的 <code>server.agentId</code> / <code>server.token</code>，' +
      '再填 <code>server.hubToken</code> = server config 的 <code>hub.token</code>（传输口令，所有 cli 共用）才能上线。' +
      'token 只显示这一次，丢了就重置。</p>' +
      '<div class="fld"><div class="jz-label">CLI ID（= server.agentId）</div>' +
        '<input class="jz-input" id="cliId" placeholder="如 tencent-1 / win-exec-1（字母/数字/.-_）"></div>' +
      '<div class="fld"><div class="jz-label">名称（显示名）</div>' +
        '<input class="jz-input" id="cliName" placeholder="可空，默认与 id 相同"></div>' +
      '<div class="fld"><div class="jz-label">Token</div>' +
        '<div class="fld-row">' +
          '<input class="jz-input" id="cliToken" style="flex:1;font-family:var(--jz-mono)" ' +
            'placeholder="8~256 位字符，可点「随机」重摇">' +
          '<button class="jz-btn jz-btn--ghost" id="cliTokenRand">随机</button>' +
        '</div></div>',
      '<button class="jz-btn jz-btn--primary" id="cliRegOk">注册</button>' +
      '<button class="jz-btn jz-btn--ghost" data-close="1">取消</button>');

    $('cliToken').value = randomCliToken();
    $('cliTokenRand').addEventListener('click', function () {
      $('cliToken').value = randomCliToken();
    });
    $('cliRegOk').addEventListener('click', function () {
      const id = ($('cliId').value || '').trim();
      const nm = ($('cliName').value || '').trim();
      const tk = ($('cliToken').value || '').trim();
      if (!id) { JZ.toast('cli id 不能为空', 'fail'); return; }
      if (!tk) { JZ.toast('token 不能为空（点「随机」生成一个）', 'fail'); return; }
      if (!TOKEN_RE.test(tk)) {
        JZ.toast('token 只能 8~256 位可见 ASCII 字符（不含空格/中文）', 'fail');
        return;
      }
      cliPost({ action: 'register', agentId: id, name: nm, token: tk })
        .then(function (r) { cliTokenDialog(r.agentId, nm || r.agentId, r.token); loadClis(); })
        .catch(function (err) { JZ.toast(err.message, 'fail'); });
    });
  }

  // 只显示一次的 token: 复制走剪贴板(和邀请链接同一个 copyText)
  function cliTokenDialog(agentId, name, token) {
    dialog('cli 接入 token',
      '<div class="kv" style="margin-bottom:6px">' +
        '<div><b>ID</b>' + JZ.esc(agentId) + '</div>' +
        '<div><b>名称</b>' + JZ.esc(name || agentId) + '</div>' +
      '</div>' +
      '<div class="jz-label">Token</div>' +
      '<div class="token-box" id="cliTokBox">' + JZ.esc(token) + '</div>' +
      '<div class="kv" style="color:var(--jz-text-dim)">填进这台机器配置的 <code>server.token</code>，然后重启 agent_cli。' +
      '<b>关掉就看不到了</b>（丢了就重置）。</div>',
      '<button class="jz-btn jz-btn--primary" id="cliTokCopy">复制</button>' +
      '<button class="jz-btn jz-btn--ghost" data-close="1">关闭</button>');
    $('cliTokCopy').addEventListener('click', function () {
      copyText($('cliTokBox').textContent);
      JZ.toast('已复制', 'ok');
    });
  }

  function cliNodeRowHtml(n) {
    n = n || {};
    return '<div class="jz-dyn-row" style="display:flex;gap:6px;margin-bottom:6px;align-items:center">' +
      '<input class="jz-input" data-f="name" value="' + JZ.esc(n.name || '') +
        '" placeholder="节点名(host 参数)" style="width:120px">' +
      '<input class="jz-input" data-f="host" value="' + JZ.esc(n.host || '') +
        '" placeholder="127.0.0.1" style="width:130px">' +
      '<input class="jz-input" data-f="port" value="' + (n.port || 7500) +
        '" placeholder="7500" style="width:74px">' +
      '<input class="jz-input" data-f="rootDir" value="' + JZ.esc(n.rootDir || '') +
        '" placeholder="节点工作目录(可空)" style="flex:1">' +
      '<input class="jz-input" data-f="token" value="" placeholder="' +
        (n.hasToken ? '已设置（留空不改）' : 'token') + '" style="flex:1">' +
      '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-row-del="1">删</button></div>';
  }

  function cliNodesDialog(c) {
    const body =
      '<p class="jz-label" style="margin-top:0">' + JZ.esc(c.agentId) +
      ' 要连的远端节点（link 模式 agent_node）。空 = 纯本地执行。' +
      'token 必须与 node 侧配置一致；保存后对在线 cli 立即下发，下一个任务生效。</p>' +
      '<div id="cliNodeRows">' + (c.nodes || []).map(cliNodeRowHtml).join('') + '</div>' +
      '<button class="jz-btn jz-btn--ghost jz-btn--sm" id="cliNodeAdd">+ 加一个节点</button>';
    dialog('远端节点：' + (c.name || c.agentId), body,
      '<button class="jz-btn jz-btn--primary" id="cliNodeOk">保存</button>' +
      '<button class="jz-btn jz-btn--ghost" data-close="1">取消</button>');

    $('cliNodeAdd').addEventListener('click', function () {
      const host = $('cliNodeRows');
      const div = document.createElement('div');
      div.innerHTML = cliNodeRowHtml({});
      host.appendChild(div.firstChild);
    });

    $('cliNodeOk').addEventListener('click', function () {
      const rows = Array.prototype.slice.call($('cliNodeRows').querySelectorAll('.jz-dyn-row'));
      const out = rows.map(function (r) {
        const val = function (f) {
          const el = r.querySelector('[data-f="' + f + '"]');
          return el ? el.value.trim() : '';
        };
        return {
          name: val('name'), host: val('host'),
          port: parseInt(val('port'), 10) || 0,
          rootDir: val('rootDir'), token: val('token')
        };
      }).filter(function (n) { return n.name || n.host; });
      JZ.api('/api/admin/clis', { method: 'POST', body: { agentId: c.agentId, nodes: out } })
        .then(function (r) {
          $('dlg').hidden = true;
          loadClis();
          JZ.toast(r.pushed ? '已保存并下发' : '已保存（cli 离线，上线后生效）', 'ok');
        })
        .catch(function (err) { JZ.toast(err.message, 'fail'); });
    });
  }

  $('btnRefreshClis').addEventListener('click', function () {
    loadClis().then(function () { JZ.toast('已刷新', 'ok'); });
  });
  $('btnNewCli').addEventListener('click', function () { cliRegisterDialog('', ''); });

  // ---------------------------------------------------------------- 定时任务
  // server 侧机制: chat.db.schedules + 5s 巡检; 到点以 origin='schedule' 向群里的 bot 派活,
  // 回复由 ChatRun 落回同一个群。网页只做增删改查 + 立即执行。
  // weekday 用 Qt 口径(与 JZDateTime::dayOfWeek 一致): 1=周一 … 7=周日
  const SCHED_WEEK = ['日', '一', '二', '三', '四', '五', '六'];   // 下标 = weekday - 1
  const SCHED_KIND = [['daily', '每天'], ['weekly', '每周'], ['interval', '固定间隔'], ['once', '一次性']];

  function specText(spec) {
    if (!spec || !spec.kind) return '—';
    const p = function (n) { return (n < 10 ? '0' : '') + n; };
    if (spec.kind === 'interval') return '每 ' + (spec.minutes || 1) + ' 分钟';
    if (spec.kind === 'daily') return '每天 ' + p(spec.hour || 0) + ':' + p(spec.minute || 0);
    if (spec.kind === 'weekly')
      return '每周' + (SCHED_WEEK[(spec.weekday || 2) - 1] || '一') + ' ' +
        p(spec.hour || 0) + ':' + p(spec.minute || 0);
    if (spec.kind === 'once') return '一次性 ' + JZ.fmtTime(spec.atMs);
    return '—';
  }

  function renderSchedules() {
    const tb = $('scheduleTable').querySelector('tbody');
    tb.innerHTML = S.schedules.map(function (s, i) {
      const onceDone = !s.enabled && s.spec && s.spec.kind === 'once' && !s.nextRunMs;
      const st = onceDone
        ? '<span class="jz-badge jz-badge--info">已完成</span>'
        : (!s.enabled
          ? '<span class="jz-badge jz-badge--warn">已停用</span>'
          : (s.agentOnline
            ? '<span class="jz-badge jz-badge--ok">启用</span>'
            : '<span class="jz-badge jz-badge--warn">cli 离线</span>'));
      const last = s.lastRunMs
        ? JZ.fmtTime(s.lastRunMs) + (s.lastError ? '（' + s.lastError + '）' : '')
        : '—';
      return '<tr>' +
        '<td>' + st + '</td>' +
        '<td>' + JZ.esc(s.channelName || s.channelId) + '</td>' +
        '<td>' + JZ.esc((s.botName || s.userId) + (s.agentOnline ? '' : '（离线）')) + '</td>' +
        '<td>' + JZ.esc(s.title || '—') + '</td>' +
        '<td class="jz-table__mono">' + JZ.esc(specText(s.spec)) + '</td>' +
        '<td class="jz-table__mono">' + (s.nextRunMs ? JZ.fmtTime(s.nextRunMs) : '—') + '</td>' +
        '<td>' + JZ.esc(last) + '</td>' +
        '<td class="jz-table__mono" style="max-width:240px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap">' +
          JZ.esc(s.prompt || '') + '</td>' +
        '<td class="jz-table__num">' +
          '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-sch-run="' + i + '">立即</button> ' +
          '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-sch-toggle="' + i + '">' +
            (s.enabled ? '停用' : '启用') + '</button> ' +
          '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-sch-edit="' + i + '">编辑</button> ' +
          '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-sch-del="' + i + '">删除</button>' +
        '</td></tr>';
    }).join('') || '<tr><td colspan="9" class="empty">还没有定时任务，点右上「+ 新建定时任务」</td></tr>';
  }

  function loadSchedules() {
    return JZ.api('/api/admin/schedules').then(function (j) {
      S.schedules = j.schedules || [];
      renderSchedules();
    });
  }

  function scheduleAction(body, okText) {
    return JZ.api('/api/admin/schedules', { method: 'POST', body: body })
      .then(function () { loadSchedules(); if (okText) JZ.toast(okText, 'ok'); })
      .catch(function (err) { JZ.toast(err.message, 'fail'); });
  }

  function bindScheduleTable() {
    if ($('scheduleTable').dataset.bound) return;
    $('scheduleTable').dataset.bound = '1';
    $('scheduleTable').addEventListener('click', function (e) {
      const attr = function (n) { return e.target.getAttribute && e.target.getAttribute(n); };
      const run = attr('data-sch-run');
      const tg = attr('data-sch-toggle');
      const ed = attr('data-sch-edit');
      const del = attr('data-sch-del');
      if (run != null) {
        const s = S.schedules[Number(run)];
        if (s) scheduleAction({ action: 'run', id: s.id }, '已排入，5 秒内触发');
      } else if (tg != null) {
        const s = S.schedules[Number(tg)];
        if (s) scheduleAction({ action: 'toggle', id: s.id, enabled: !s.enabled }, '已更新');
      } else if (ed != null) {
        const s = S.schedules[Number(ed)];
        if (s) scheduleDialog(s);
      } else if (del != null) {
        const s = S.schedules[Number(del)];
        if (!s) return;
        if (!confirm('删除定时任务「' + (s.title || s.prompt) + '」？')) return;
        scheduleAction({ action: 'delete', id: s.id }, '已删除');
      }
    });
  }

  function scheduleDialog(sch) {
    const isNew = !sch;
    const spec = (sch && sch.spec) || { kind: 'daily', hour: 9, minute: 0 };
    const p = function (n) { return (n < 10 ? '0' : '') + n; };
    // 群和 bot 清单: 网页的 /api/channels(管理员=全部空间) + /api/admin/bots
    Promise.all([
      JZ.api('/api/channels'),
      (S.bots && S.bots.length) ? Promise.resolve({ bots: S.bots }) : JZ.api('/api/admin/bots')
    ]).then(function (r) {
      const spaces = (r[0] && r[0].spaces) || [];
      const bots = (r[1] && r[1].bots) || [];
      const chOpts = [];
      spaces.forEach(function (sp) {
        (sp.channels || []).forEach(function (c) {
          chOpts.push('<option value="' + JZ.esc(c.id) + '"' +
            (sch && sch.channelId === c.id ? ' selected' : '') + '>' +
            JZ.esc(sp.name ? (sp.name + ' / ' + c.name) : c.name) + '</option>');
        });
      });
      const botOpts = bots.map(function (b) {
        return '<option value="' + JZ.esc(b.userId) + '"' +
          (sch && sch.userId === b.userId ? ' selected' : '') + '>' +
          JZ.esc(b.name + (b.online ? '' : '（离线）')) + '</option>';
      });

      const kind = spec.kind || 'daily';
      const atMs = (spec.kind === 'once' && spec.atMs) ? spec.atMs : (Date.now() + 3600 * 1000);
      const dt = new Date(atMs);
      const localDT = dt.getFullYear() + '-' + p(dt.getMonth() + 1) + '-' + p(dt.getDate()) +
        'T' + p(dt.getHours()) + ':' + p(dt.getMinutes());

      const body =
        '<div class="jz-field"><label class="jz-label">群</label>' +
        '<select class="jz-input" id="schChannel">' +
          (chOpts.join('') || '<option value="">（没有群，先去群聊页建群）</option>') + '</select></div>' +
        '<div class="jz-field"><label class="jz-label">Bot（必须已经是该群成员）</label>' +
        '<select class="jz-input" id="schBot">' +
          (botOpts.join('') || '<option value="">（没有 bot，先去 Bot 页创建）</option>') + '</select></div>' +
        '<div class="jz-field"><label class="jz-label">名称（可空，默认取指令前 24 字）</label>' +
        '<input class="jz-input" id="schTitle" value="' + JZ.esc(sch ? (sch.title || '') : '') + '"></div>' +
        '<div class="jz-field"><label class="jz-label">任务内容（到点发给 bot 的指令）</label>' +
        '<textarea class="jz-input" id="schPrompt" rows="4" placeholder="例: 汇总今天群里的待办，@相关同学">' +
          JZ.esc(sch ? (sch.prompt || '') : '') + '</textarea></div>' +
        '<div class="jz-field"><label class="jz-label">计划</label>' +
        '<select class="jz-input" id="schKind">' +
          SCHED_KIND.map(function (k) {
            return '<option value="' + k[0] + '"' + (kind === k[0] ? ' selected' : '') + '>' +
              k[1] + '</option>';
          }).join('') + '</select></div>' +
        '<div class="jz-field" id="schTimeRow"><label class="jz-label">时间（服务器本地时区，24 小时制）</label>' +
        '<div style="display:flex;gap:8px;align-items:center">' +
          '<input class="jz-input" id="schHour" type="number" min="0" max="23" style="width:90px" value="' +
            (spec.hour == null ? 9 : spec.hour) + '"> : ' +
          '<input class="jz-input" id="schMin" type="number" min="0" max="59" style="width:90px" value="' +
            (spec.minute == null ? 0 : spec.minute) + '"></div></div>' +
        '<div class="jz-field" id="schWeekRow"><label class="jz-label">星期</label>' +
        '<select class="jz-input" id="schWeek">' +
          SCHED_WEEK.map(function (w, i) {
            const v = i + 1;   // Qt 口径: 1=周一 … 7=周日
            return '<option value="' + v + '"' + ((spec.weekday == null ? 2 : spec.weekday) === v ? ' selected' : '') +
              '>周' + w + '</option>';
          }).join('') + '</select></div>' +
        '<div class="jz-field" id="schIntervalRow"><label class="jz-label">间隔（分钟，1~10080）</label>' +
        '<input class="jz-input" id="schMinutes" type="number" min="1" max="10080" value="' +
          (spec.minutes == null ? 30 : spec.minutes) + '"></div>' +
        '<div class="jz-field" id="schOnceRow"><label class="jz-label">触发时间</label>' +
        '<input class="jz-input" id="schOnce" type="datetime-local" value="' + localDT + '"></div>';

      dialog(isNew ? '新建定时任务' : ('编辑定时任务：' + (sch.title || '')), body,
        '<button class="jz-btn jz-btn--primary" id="schOk">保存</button>' +
        '<button class="jz-btn jz-btn--ghost" data-close="1">取消</button>');

      function syncRows() {
        const k = $('schKind').value;
        $('schTimeRow').hidden = !(k === 'daily' || k === 'weekly');
        $('schWeekRow').hidden = k !== 'weekly';
        $('schIntervalRow').hidden = k !== 'interval';
        $('schOnceRow').hidden = k !== 'once';
      }
      $('schKind').addEventListener('change', syncRows);
      syncRows();

      $('schOk').addEventListener('click', function () {
        const channelId = $('schChannel').value;
        const userId = $('schBot').value;
        const prompt = $('schPrompt').value.trim();
        if (!channelId || !userId) { JZ.toast('先选群和 bot', 'warn'); return; }
        if (!prompt) { JZ.toast('任务内容不能为空', 'warn'); return; }
        const kindSel = $('schKind').value;
        const specOut = { kind: kindSel };
        if (kindSel === 'daily' || kindSel === 'weekly') {
          specOut.hour = parseInt($('schHour').value, 10) || 0;
          specOut.minute = parseInt($('schMin').value, 10) || 0;
          if (kindSel === 'weekly') specOut.weekday = parseInt($('schWeek').value, 10) || 2;
        } else if (kindSel === 'interval') {
          specOut.minutes = parseInt($('schMinutes').value, 10) || 30;
        } else if (kindSel === 'once') {
          const v = $('schOnce').value;
          const ms = v ? new Date(v).getTime() : 0;
          if (!ms) { JZ.toast('请选择一次性任务的触发时间', 'warn'); return; }
          specOut.atMs = ms;
        }
        const payload = {
          action: isNew ? 'create' : 'update',
          channelId: channelId,
          userId: userId,
          title: $('schTitle').value.trim(),
          prompt: prompt,
          spec: specOut
        };
        if (!isNew) payload.id = sch.id;
        JZ.api('/api/admin/schedules', { method: 'POST', body: payload })
          .then(function () {
            $('dlg').hidden = true;
            loadSchedules();
            JZ.toast('已保存', 'ok');
          })
          .catch(function (err) { JZ.toast(err.message, 'fail'); });
      });
    }).catch(function (e) { JZ.toast('加载群/bot 清单失败: ' + e.message, 'fail'); });
  }

  $('btnRefreshSchedules').addEventListener('click', function () {
    bindScheduleTable();
    loadSchedules().then(function () { JZ.toast('已刷新', 'ok'); });
  });
  $('btnNewSchedule').addEventListener('click', function () { scheduleDialog(null); });

  // ---------------------------------------------------------------- 骨架
  Array.prototype.forEach.call(VIEW.querySelectorAll('#tabs .jz-tab'), function (tab) {
    tab.addEventListener('click', function () {
      Array.prototype.forEach.call(VIEW.querySelectorAll('#tabs .jz-tab'), function (t) {
        t.classList.remove('is-active');
      });
      Array.prototype.forEach.call(VIEW.querySelectorAll('.panel'), function (p) {
        p.classList.remove('is-active');
      });
      tab.classList.add('is-active');
      const panel = VIEW.querySelector('.panel[data-panel="' + tab.dataset.tab + '"]');
      if (panel) panel.classList.add('is-active');
      if (tab.dataset.tab === 'bots') loadBots();
      if (tab.dataset.tab === 'clis') loadClis();
      if (tab.dataset.tab === 'channels') loadChannelsAdmin();
      if (tab.dataset.tab === 'tasks') loadTasksAdmin();
      if (tab.dataset.tab === 'billing') loadBilling();
      if (tab.dataset.tab === 'schedules') { bindScheduleTable(); loadSchedules(); }
    });
  });

  // 子 tab: 用户页 / 计费页共用
  Array.prototype.forEach.call(VIEW.querySelectorAll('.panel .subtabs'), function (nav) {
    const panel = nav.parentNode;
    Array.prototype.forEach.call(nav.querySelectorAll('[data-subtab]'), function (tab) {
      tab.addEventListener('click', function () {
        Array.prototype.forEach.call(nav.querySelectorAll('[data-subtab]'), function (t) {
          t.classList.remove('is-active');
        });
        Array.prototype.forEach.call(panel.querySelectorAll('.subpanel'), function (p) {
          p.classList.remove('is-active');
        });
        tab.classList.add('is-active');
        const sub = panel.querySelector('.subpanel[data-subpanel="' + tab.dataset.subtab + '"]');
        if (sub) sub.classList.add('is-active');
        if (tab.dataset.subtab === 'invites') loadInvites();
        if (tab.dataset.subtab === 'rows') loadBilling();
      });
    });
  });

  JZ.splitter({                 // 与控制台 / 群聊同一个分隔条组件
    bar: $('spAdminTabs'), host: $('mid'), cssVar: '--admin-tabs-w', target: $('tabs'),
    min: 140, max: 280, key: 'jz.admin.tabsw'
  });

  // ---------------------------------------------------------------- 群聊管理
  // 群设置弹窗要拿到群名/群简介原文: 不放 data-* (简介里可能有引号, 拼进属性容易坏),
  // 直接记住这一版列表数据, 按钮只带下标。
  let channelAdminItems = [];

  function loadChannelsAdmin() {
    JZ.api('/api/admin/spaces').then(function (j) {
      const spaces = j.spaces || [];
      if (!spaces.length) {
        $('channelAdmin').innerHTML = '<div class="empty">还没有群聊，点上方「+ 新建群聊」创建</div>';
        return;
      }
      return Promise.all(spaces.map(function (sp) {
        return JZ.api('/api/admin/space/detail?id=' + encodeURIComponent(sp.id));
      })).then(function (rows) {
        // 一空间一群: 全部群聊平铺，不显示空间分组
        const items = [];
        rows.forEach(function (d, i) {
          (d.channels || []).forEach(function (c) {
            items.push({ c: c, sp: spaces[i] });
          });
        });
        channelAdminItems = items;
        $('channelAdmin').innerHTML =
          items.map(function (it, idx) {
            const desc = it.c.description || '';
            return '<div class="ch-row" tabindex="0"' + (desc ? ' title="' + JZ.esc(desc) + '"' : '') + '>' +
              '<span class="hash">#</span>' +
              '<span class="name">' + JZ.esc(it.c.name) + '</span>' +
              '<span class="sub">' + (it.sp.memberCount || 0) + ' 位成员' +
              (desc ? ' · ' + JZ.esc(desc) : '') + '</span>' +
              '<span class="sp"></span>' +
              '<span class="row-acts">' +
              '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-members="1"' +
              ' data-space="' + JZ.esc(it.sp.id) + '" data-name="' + JZ.esc(it.c.name) + '">成员</button>' +
              '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-ctx="1"' +
              ' data-space="' + JZ.esc(it.sp.id) + '" data-channel="' + JZ.esc(it.c.id) +
              '" data-name="' + JZ.esc(it.c.name) + '">上下文</button>' +
              '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-set="' + idx + '">设置</button>' +
              '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-delch="' + idx + '">解散</button>' +
              '<a class="jz-btn jz-btn--ghost jz-btn--sm" href="/chat?channel=' +
              encodeURIComponent(it.c.id) + '" target="_blank" rel="noopener">进入聊天</a>' +
              '</span></div>';
          }).join('') || '<div class="empty">还没有群聊</div>';

        Array.prototype.forEach.call($('channelAdmin').querySelectorAll('[data-members]'), function (el) {
          el.addEventListener('click', function () { openMembers(el.dataset.space, el.dataset.name); });
        });
        Array.prototype.forEach.call($('channelAdmin').querySelectorAll('[data-ctx]'), function (el) {
          el.addEventListener('click', function () {
            openCtx(el.dataset.space, el.dataset.channel, el.dataset.name);
          });
        });
        Array.prototype.forEach.call($('channelAdmin').querySelectorAll('[data-set]'), function (el) {
          el.addEventListener('click', function () {
            const it = channelAdminItems[Number(el.dataset.set)];
            if (it) openChannelSettings(it.c);
          });
        });
        Array.prototype.forEach.call($('channelAdmin').querySelectorAll('[data-delch]'), function (el) {
          el.addEventListener('click', function () {
            const it = channelAdminItems[Number(el.dataset.delch)];
            if (it) disbandChannel(it.c);
          });
        });
      });
    }).catch(function (e) {
      $('channelAdmin').innerHTML = '<div class="empty">' + JZ.esc(e.message) + '</div>';
    });
  }

  // 群设置: 改名 / 改群简介(群简介会注入该群 bot 的提示词)
  function openChannelSettings(ch) {
    dialog('群设置',
      '<div class="jz-field"><label class="jz-label" for="setChName">群聊名称</label>' +
      '<input class="jz-input" id="setChName" maxlength="64"></div>' +
      '<div class="jz-field"><label class="jz-label" for="setChDesc">群信息</label>' +
      '<textarea class="jz-input" id="setChDesc" rows="4" maxlength="2000"' +
      ' style="height:110px;resize:vertical"' +
      ' placeholder="这个群是做什么的、有哪些约定。会作为背景资料注入该群 bot 的提示词"></textarea>' +
      '<p style="margin:6px 0 0;font-size:11px;color:var(--jz-muted)">' +
      '改完不用重启 bot：该群下一次接活就带新的群信息，历史消息不受影响。</p></div>',
      '<button class="jz-btn jz-btn--primary" id="setChOk">保存</button>' +
      '<button class="jz-btn jz-btn--ghost" data-close="1">取消</button>');
    $('setChName').value = ch.name || '';
    $('setChDesc').value = ch.description || '';
    $('setChName').focus();
    $('setChOk').addEventListener('click', function () {
      const name = ($('setChName').value || '').trim();
      if (!name) { JZ.toast('群聊名称不能为空', 'warn'); $('setChName').focus(); return; }
      JZ.api('/api/channels/update', {
        method: 'POST',
        body: { channelId: ch.id, name: name, description: ($('setChDesc').value || '').trim() }
      }).then(function () {
        $('dlg').hidden = true;
        loadChannelsAdmin();
        JZ.toast('已保存', 'ok');
      }).catch(function (e) { JZ.toast(e.message, 'fail'); });
    });
  }

  // 解散群聊: 弹窗二次确认(要打群名), 成功后消息表/未读/上下文/定时任务一起删;
  // 群里还有 bot 在跑时后端会回 409, 这里把原因原样提示。
  function disbandChannel(ch) {
    dialog('解散群聊：' + ch.name,
      '<div class="jz-field"><label class="jz-label">' +
      '解散后这个群的<b>全部消息</b>、未读记录、上下文和定时任务都会删掉，不能恢复；' +
      '任务历史与计费明细仍保留。</label></div>' +
      '<div class="jz-field"><label class="jz-label" for="disbandConfirm">' +
      '确认请输入群名 <code>' + JZ.esc(ch.name) + '</code></label>' +
      '<input class="jz-input" id="disbandConfirm" autocomplete="off" spellcheck="false"></div>',
      '<button class="jz-btn jz-btn--primary" id="disbandOk">解散</button>' +
      '<button class="jz-btn jz-btn--ghost" data-close="1">取消</button>');
    $('disbandConfirm').focus();
    $('disbandOk').addEventListener('click', function () {
      if (($('disbandConfirm').value || '').trim() !== (ch.name || '')) {
        JZ.toast('群名不一致，没有解散', 'warn');
        $('disbandConfirm').focus();
        return;
      }
      JZ.api('/api/channels/delete', { method: 'POST', body: { channelId: ch.id } })
        .then(function () {
          $('dlg').hidden = true;
          loadChannelsAdmin();
          JZ.toast('已解散「' + ch.name + '」', 'ok');
        })
        .catch(function (e) { JZ.toast(e.message, 'fail'); });
    });
  }

  $('btnRefreshChannels').addEventListener('click', loadChannelsAdmin);

  $('btnNewChannelAdmin').addEventListener('click', function () {
    dialog('新建群聊',
      '<div class="jz-field"><label class="jz-label" for="newChannelName">群聊名称</label>' +
      '<input class="jz-input" id="newChannelName" maxlength="64" placeholder="例如：产品设计组"></div>' +
      '<div class="jz-field"><label class="jz-label" for="newChannelDesc">群信息（可选）</label>' +
      '<textarea class="jz-input" id="newChannelDesc" rows="4" maxlength="2000"' +
      ' style="height:88px;resize:vertical"' +
      ' placeholder="这个群是做什么的、有哪些约定。会作为背景资料注入该群 bot 的提示词，例如：本群负责官网改版，设计稿放 /design，文案统一用中文"></textarea></div>',
      '<button class="jz-btn jz-btn--primary" id="newChannelOk">创建</button>' +
      '<button class="jz-btn jz-btn--ghost" data-close="1">取消</button>');
    $('newChannelName').focus();
    $('newChannelName').addEventListener('keydown', function (e) {
      if (e.key === 'Enter') { e.preventDefault(); $('newChannelOk').click(); }
    });
    $('newChannelOk').addEventListener('click', function () {
      const name = ($('newChannelName').value || '').trim();
      const desc = ($('newChannelDesc').value || '').trim();
      if (!name) { JZ.toast('请填写群聊名称', 'warn'); $('newChannelName').focus(); return; }
      JZ.api('/api/channels', { method: 'POST', body: { name: name, description: desc } })
        .then(function () {
          $('dlg').hidden = true;
          loadChannelsAdmin();
          JZ.toast('已创建，点这行的「成员」或「上下文」查看详情', 'ok');
        })
        .catch(function (e) { JZ.toast(e.message, 'fail'); });
    });
  });

  // ---------------------------------------------------------------- 计费(群聊 @bot 派活统计)
  function fmtCount(n) {
    n = Number(n) || 0;
    if (n >= 1000000) return (n / 1000000).toFixed(1) + 'M';
    if (n >= 10000) return (n / 1000).toFixed(1) + 'k';
    return String(n);
  }

  function loadBilling() {
    JZ.api('/api/admin/billing').then(function (j) {
      const quota = j.memberDailyQuota;
      $('billingHint').textContent = '普通用户每天 @bot 上限 ' +
        (quota > 0 ? quota + ' 次（' + j.dayKey + '）' : '不限') +
        '；管理员不限；统计含所有人（一次 @bot = 一条任务 = 一次用户请求，成本在任务完成时按 packy_billing.py 口径算）';
      const tb = $('billingTable').querySelector('tbody');
      tb.innerHTML = (j.summary || []).map(function (u) {
        return '<tr>' +
          '<td>' + JZ.esc(u.name) + '</td>' +
          '<td>' + roleLabel(u.role) + '</td>' +
          '<td class="jz-table__num">' + u.todayCount + '</td>' +
          '<td class="jz-table__num">' + u.totalCount + '</td>' +
          '<td class="jz-table__num">' + (u.requests || 0) + '</td>' +
          '<td class="jz-table__num">' + fmtCount(u.prompt) + ' / ' + fmtCount(u.cached) +
          ' / ' + fmtCount(u.completion) + '</td>' +
          '<td class="jz-table__num">' + Number(u.cost || 0).toFixed(4) + '</td>' +
          '</tr>';
      }).join('') || '<tr><td colspan="7" class="empty">还没有计费记录</td></tr>';

      const stateLabel = {
        TASK_STATE_COMPLETED: '已完成', TASK_STATE_FAILED: '失败',
        TASK_STATE_CANCELED: '已取消', TASK_STATE_WORKING: '执行中',
        TASK_STATE_SUBMITTED: '排队中'
      };
      const rb = $('billingRows').querySelector('tbody');
      rb.innerHTML = (j.rows || []).map(function (r) {
        const st = stateLabel[r.state] || r.state || '-';
        return '<tr>' +
          '<td class="jz-table__mono">' + JZ.fmtTime(r.startMs) + '</td>' +
          '<td>' + JZ.esc(r.userName) + '</td>' +
          '<td>' + JZ.esc(r.agentId || '-') + '</td>' +
          '<td>' + JZ.esc(r.userId || '-') + '</td>' +
          '<td>' + st + '</td>' +
          '<td class="jz-table__num">' + (r.requests || 0) + '</td>' +
          '<td class="jz-table__num">' + fmtCount(r.prompt) + '</td>' +
          '<td class="jz-table__num">' + fmtCount(r.cached) + '</td>' +
          '<td class="jz-table__num">' + fmtCount(r.completion) + '</td>' +
          '<td class="jz-table__num">' + Number(r.cost || 0).toFixed(4) + '</td>' +
          '<td class="jz-table__mono">' + JZ.esc(r.taskId || '') + '</td>' +
          '</tr>';
      }).join('') || '<tr><td colspan="11" class="empty">还没有派活记录</td></tr>';
    }).catch(function (e) {
      $('billingHint').textContent = '加载失败: ' + e.message;
    });
  }

  $('btnRefreshBilling').addEventListener('click', loadBilling);

  // ---------------------------------------------------------------- 群聊上下文管理
  function ctxAction(row, action) {
    if (action === 'reset' && !confirm('重置该群聊上下文？旧上下文会归档，下次 @bot 从全新上下文开始。')) return;
    JZ.api('/api/admin/chat/context', { method: 'POST', body: {
      action: action, channelId: row.channelId, userId: row.userId
    } }).then(function (j) {
      JZ.toast(j.msg || (action === 'compress' ? '压缩任务已下发' : '已重置'), 'ok');
      loadCtx();
    }).catch(function (e) { JZ.toast(e.message, 'fail'); });
  }

  function loadCtx(channelId) {
    const only = channelId || S.channelId || '';
    JZ.api('/api/admin/chat/context').then(function (j) {
      const tb = $('ctxTable').querySelector('tbody');
      const rows = (j.rows || []).filter(function (r) { return !only || r.channelId === only; });
      tb.innerHTML = rows.map(function (r) {
        return '<tr>' +
          '<td>' + JZ.esc(r.channelName || r.channelId) + '</td>' +
          '<td>' + JZ.esc(r.botName || r.userId) + '</td>' +
          '<td class="jz-table__mono" title="' + JZ.esc(r.ctxId || '') + '">e' + (r.epoch || 1) + '</td>' +
          '<td title="当前上下文 ' + fmtCount(r.ctxTokens) + ' tok；该代共 ' + (r.msgCount || 0) + ' 条消息；' +
            JZ.esc(r.ctxId || '') + '">' +
            (r.ctxTokens ? fmtCount(r.ctxTokens) + ' tok' : '—') + '</td>' +
          '<td class="jz-table__mono">' + (r.lastMs ? JZ.fmtTime(r.lastMs) : '—') + '</td>' +
          '<td class="jz-table__num">' +
          '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-ctx="compress"' +
          ' data-cid="' + JZ.esc(r.channelId) + '" data-bk="' + JZ.esc(r.userId) + '">压缩</button> ' +
          '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-ctx="reset"' +
          ' data-cid="' + JZ.esc(r.channelId) + '" data-bk="' + JZ.esc(r.userId) + '">重置</button>' +
          '</td></tr>';
      }).join('') || '<tr><td colspan="6" class="empty">还没有群聊上下文（先让 bot 在群里派过活）</td></tr>';

      Array.prototype.forEach.call(tb.querySelectorAll('[data-ctx]'), function (el) {
        el.addEventListener('click', function () {
          ctxAction({ channelId: el.dataset.cid, userId: el.dataset.bk }, el.dataset.ctx);
        });
      });
    }).catch(function (e) {
      $('ctxTable').querySelector('tbody').innerHTML =
        '<tr><td colspan="5" class="empty">' + JZ.esc(e.message) + '</td></tr>';
    });
  }

  $('btnRefreshCtx').addEventListener('click', function () { loadCtx(); });

  // ---------------------------------------------------------------- 任务记录
  function loadTasksAdmin() {
    const agentSel = $('taskAgentFilter');
    const state = $('taskStateFilter').value;
    const agent = agentSel.value;
    const query = 'limit=100&origin=user' +
      (agent ? '&agentId=' + encodeURIComponent(agent) : '') +
      (state ? '&state=' + encodeURIComponent(state) : '');
    Promise.all([JZ.api('/api/tasks?' + query), JZ.api('/api/status')]).then(function (rr) {
      const ids = {};
      ((rr[1].online || []).concat(rr[1].known || [])).forEach(function (a) {
        if (a && a.agentId) ids[a.agentId] = 1;
      });
      const cur = agentSel.value;
      agentSel.innerHTML = '<option value="">全部 agent</option>' +
        Object.keys(ids).sort().map(function (id) {
          return '<option value="' + JZ.esc(id) + '"' + (id === cur ? ' selected' : '') + '>' +
            JZ.esc(id) + '</option>';
        }).join('');
      const tasks = rr[0].tasks || [];
      const tb = $('taskTable').querySelector('tbody');
      tb.innerHTML = tasks.map(function (t) {
        const st = taskState(t);
        const ag = taskAgent(t);
        const q = ag ? '?id=' + encodeURIComponent(ag) + '&task=' : '?task=';
        const badge = TASK_STATE_BADGE[st] || 'warn';
        return '<tr>' +
          '<td class="jz-table__mono">' + JZ.fmtTime(Number(taskMeta(t).startMs) || 0) + '</td>' +
          '<td style="color:var(--jz-muted);font-size:var(--jz-fs-1)">' + JZ.esc(taskPrompt(t).slice(0, 60)) + '</td>' +
          '<td>' + JZ.esc(ag) + '</td>' +
          '<td><span class="jz-badge jz-badge--' + badge + '">' +
            JZ.esc(TASK_STATE_LABEL[st] || st) + '</span></td>' +
          '<td>' + taskCost(t) + '</td>' +
          '<td class="jz-table__num"><a class="jz-btn jz-btn--ghost jz-btn--sm" href="/agent' + q +
            encodeURIComponent(taskId(t)) + '" target="_blank" rel="noopener">去控制台</a></td>' +
          '</tr>';
      }).join('') || '<tr><td colspan="6" class="empty">没有符合条件的任务记录</td></tr>';
    }).catch(function (e) {
      $('taskTable').querySelector('tbody').innerHTML =
        '<tr><td colspan="6" class="empty">' + JZ.esc(e.message) + '</td></tr>';
    });
  }

  $('btnRefreshTasks').addEventListener('click', loadTasksAdmin);

  JZ.api('/api/auth/me').then(function (me) {
    if (!isAdminRole(me.role)) {
      location.replace('/chat');
      return;
    }
    S.me = me;
    return loadUsers().then(function () {
      return loadInvites();
    }).then(function () {
      return loadBots();
    });
  }).catch(function (e) {
    // 401 已由 JZ.api 统一处置(弹遮罩或去登录页); 这里再跳一次会把遮罩盖掉, 只报其它错
    if (e && e.message && e.message !== '未登录') JZ.toast('加载失败: ' + e.message, 'warn');
  });
})();
