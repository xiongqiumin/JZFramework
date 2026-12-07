// 管理后台: 用户 / 协作空间 / bot
(function () {
  'use strict';

  const $ = function (id) { return document.getElementById(id); };
  const S = { me: null, users: [], invites: [], spaces: [], bots: [], spaceId: '' };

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

  function passwordDialog(title, password, extra) {
    dialog(title,
      (extra ? '<div class="kv" style="margin-bottom:8px">' + extra + '</div>' : '') +
      '<div class="jz-label">新密码（只显示这一次，请立即复制）</div>' +
      '<div class="token-box" id="pwBox">' + JZ.esc(password) + '</div>',
      '<button class="jz-btn jz-btn--primary" id="pwCopy">复制</button>' +
      '<button class="jz-btn jz-btn--ghost" data-close="1">关闭</button>');
    $('pwCopy').addEventListener('click', function () {
      const text = $('pwBox').textContent;
      if (navigator.clipboard) navigator.clipboard.writeText(text);
      else {
        const r = document.createRange();
        r.selectNodeContents($('pwBox'));
        const sel = getSelection();
        sel.removeAllRanges();
        sel.addRange(r);
        document.execCommand('copy');
      }
      JZ.toast('已复制', 'ok');
    });
  }

  // ---------------------------------------------------------------- 用户
  function renderUsers() {
    const tb = $('userTable').querySelector('tbody');
    tb.innerHTML = S.users.map(function (u) {
      return '<tr>' +
        '<td>' + JZ.esc(u.name) + '</td>' +
        '<td>' + (u.role === 'admin' ? '管理员' : '成员') + '</td>' +
        '<td>' + (u.status === 'active'
          ? '<span class="jz-badge jz-badge--ok">正常</span>'
          : '<span class="jz-badge jz-badge--fail">禁用</span>') + '</td>' +
        '<td class="jz-table__mono">' + JZ.fmtTime(u.createdAt) + '</td>' +
        '<td class="jz-table__mono">' + (u.lastLoginAt ? JZ.fmtTime(u.lastLoginAt) : '—') + '</td>' +
        '<td class="jz-table__num">' +
        '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-resetpw="' + JZ.esc(u.id) + '">重置密码</button> ' +
        '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-toggle="' + JZ.esc(u.id) +
        '" data-status="' + JZ.esc(u.status) + '">' + (u.status === 'active' ? '禁用' : '启用') + '</button>' +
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

  // ---------------------------------------------------------------- 注册邀请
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

  function copyText(text) {
    if (navigator.clipboard) { navigator.clipboard.writeText(text); return; }
    const ta = document.createElement('textarea');
    ta.value = text;
    document.body.appendChild(ta);
    ta.select();
    document.execCommand('copy');
    document.body.removeChild(ta);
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

  // ---------------------------------------------------------------- 空间
  function renderSpaces() {
    const box = $('spaceList');
    box.innerHTML = S.spaces.map(function (sp) {
      return '<div class="list-item' + (sp.id === S.spaceId ? ' is-active' : '') +
        '" data-id="' + JZ.esc(sp.id) + '"><div>' + JZ.esc(sp.name) + '</div>' +
        '<div class="sub">' + sp.memberCount + ' 位成员 · ' + sp.channelCount + ' 个群聊</div></div>';
    }).join('') || '<div class="empty">还没有协作空间</div>';

    Array.prototype.forEach.call(box.querySelectorAll('[data-id]'), function (el) {
      el.addEventListener('click', function () { openSpace(el.dataset.id); });
    });
  }

  function loadSpaces() {
    return JZ.api('/api/admin/spaces').then(function (j) {
      S.spaces = j.spaces || [];
      renderSpaces();
      return j;
    });
  }

  function openSpace(id) {
    S.spaceId = id;
    renderSpaces();
    JZ.api('/api/admin/space/detail?id=' + encodeURIComponent(id)).then(function (sp) {
      S.spaceMembers = sp.members || [];
      const members = S.spaceMembers.map(function (m) {
        return '<span class="chip">' + JZ.esc(m.name || m.refId) +
          (m.kind === 'bot' ? ' <span style="opacity:.6">BOT</span>' : '') +
          '<span class="x" data-rm="' + JZ.esc(m.kind) + '|' + JZ.esc(m.refId) + '">×</span></span>';
      }).join('') || '<span class="empty">还没有成员</span>';

      const channels = (sp.channels || []).map(function (c) {
        return '<span class="chip"># ' + JZ.esc(c.name) + '</span>';
      }).join('') || '<span class="empty">没有群聊</span>';

      $('spaceDetail').innerHTML =
        '<div class="bar"><b style="font-size:14px">' + JZ.esc(sp.name) + '</b><span class="sp"></span>' +
        '<button class="jz-btn jz-btn--ghost jz-btn--sm" id="btnInvite">邀请成员 / bot</button></div>' +
        '<div class="kv"><b>空间 ID</b>' + JZ.esc(sp.id) + '</div>' +
        '<div class="kv" style="margin-bottom:6px"><b>群聊</b></div><div class="chips">' + channels + '</div>' +
        '<div class="kv" style="margin-bottom:6px"><b>成员</b></div><div class="chips">' + members + '</div>';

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

  function inviteDialog(spaceId) {
    JZ.api('/api/admin/bots').then(function (bj) {
      const bots = bj.bots || [];
      const botOpts = bots.map(function (b) {
        return '<option value="' + JZ.esc(b.key) + '">' + JZ.esc(b.name) +
          ' @ ' + JZ.esc(b.agentName) + (b.online ? '' : '（离线）') + '</option>';
      }).join('') || '<option value="">（没有已上报的 bot）</option>';

      // 已注册但还没进这个空间的用户才列出来 —— 这就是"把已注册用户加进群聊"的入口
      const inSpace = (S.spaceMembers || []).filter(function (m) { return m.kind === 'user'; })
        .map(function (m) { return m.refId; });
      const userOpts = S.users.filter(function (u) {
        return u.status === 'active' && inSpace.indexOf(u.id) < 0;
      }).map(function (u) {
        return '<option value="' + JZ.esc(u.id) + '">' + JZ.esc(u.name) +
          (u.role === 'admin' ? '（管理员）' : '') + '</option>';
      }).join('') || '<option value="">（没有可添加的用户）</option>';

      dialog('邀请进空间',
        '<div class="jz-field"><label class="jz-label">邀请用户</label>' +
        '<select class="jz-input" id="invUser">' + userOpts + '</select></div>' +
        '<div class="jz-field"><label class="jz-label">邀请 bot（来自 cli 配置的 bots[]）</label>' +
        '<select class="jz-input" id="invBot">' + botOpts + '</select></div>',
        '<button class="jz-btn jz-btn--primary" id="invOk">加入</button>' +
        '<button class="jz-btn jz-btn--ghost" data-close="1">取消</button>');

      $('invOk').addEventListener('click', function () {
        const add = [];
        const u = $('invUser').value;
        const b = $('invBot').value;
        if (u) add.push({ kind: 'user', id: u });
        if (b) add.push({ kind: 'bot', id: b });
        if (!add.length) { JZ.toast('没有可邀请的对象', 'warn'); return; }
        JZ.api('/api/admin/space/members', { method: 'POST', body: { spaceId: spaceId, add: add } })
          .then(function () {
            $('dlg').hidden = true;
            openSpace(spaceId);
            loadSpaces();
          })
          .catch(function (e) { JZ.toast(e.message, 'fail'); });
      });
    });
  }

  $('btnNewSpace').addEventListener('click', function () {
    dialog('新建协作空间',
      '<div class="jz-field"><label class="jz-label">空间名</label>' +
      '<input class="jz-input" id="nsName" placeholder="例如：产品设计组"></div>' +
      '<div class="kv" style="color:var(--jz-text-dim)">创建后会自动生成一个「总群」，并把你自己加进去。</div>',
      '<button class="jz-btn jz-btn--primary" id="nsOk">创建</button>' +
      '<button class="jz-btn jz-btn--ghost" data-close="1">取消</button>');
    $('nsOk').addEventListener('click', function () {
      const name = $('nsName').value.trim();
      if (!name) { JZ.toast('请填写空间名', 'warn'); return; }
      JZ.api('/api/admin/spaces', { method: 'POST', body: { name: name } })
        .then(function (j) {
          $('dlg').hidden = true;
          return loadSpaces().then(function () { openSpace(j.id); });
        })
        .catch(function (e) { JZ.toast(e.message, 'fail'); });
    });
  });

  // ---------------------------------------------------------------- bot
  function renderBots() {
    const tb = $('botTable').querySelector('tbody');
    tb.innerHTML = S.bots.map(function (b) {
      return '<tr>' +
        '<td>' + JZ.esc(b.name) + '</td>' +
        '<td class="jz-table__mono">' + JZ.esc(b.id) + '</td>' +
        '<td>' + JZ.esc(b.agentName) + '</td>' +
        '<td class="jz-table__mono">' + JZ.esc(b.dir || '—') + '</td>' +
        '<td class="jz-table__mono">' + JZ.esc((b.tools || []).join(', ') || '继承全部') + '</td>' +
        '<td>' + (b.online
          ? '<span class="jz-badge jz-badge--ok">在线</span>'
          : '<span class="jz-badge jz-badge--warn">离线</span>') + '</td>' +
        '</tr>';
    }).join('') || '<tr><td colspan="6" class="empty">还没有 cli 上报 bot（在 cli 配置里加 bots[] 后重启）</td></tr>';
  }

  function loadBots() {
    return JZ.api('/api/admin/bots').then(function (j) {
      S.bots = j.bots || [];
      renderBots();
    });
  }

  $('btnRefreshBots').addEventListener('click', function () {
    loadBots().then(function () { JZ.toast('已刷新', 'ok'); });
  });

  // ---------------------------------------------------------------- 骨架
  Array.prototype.forEach.call(document.querySelectorAll('.tab'), function (tab) {
    tab.addEventListener('click', function () {
      Array.prototype.forEach.call(document.querySelectorAll('.tab'), function (t) {
        t.classList.remove('is-active');
      });
      Array.prototype.forEach.call(document.querySelectorAll('.panel'), function (p) {
        p.classList.remove('is-active');
      });
      tab.classList.add('is-active');
      const panel = document.querySelector('.panel[data-panel="' + tab.dataset.tab + '"]');
      if (panel) panel.classList.add('is-active');
      if (tab.dataset.tab === 'bots') loadBots();
      if (tab.dataset.tab === 'channels') loadChannelsAdmin();
      if (tab.dataset.tab === 'ctx') loadCtx();
      if (tab.dataset.tab === 'billing') loadBilling();
    });
  });

  $('btnLogout').addEventListener('click', function () {
    JZ.api('/api/auth/logout', { method: 'POST' }).then(function () {
      location.replace('/login');
    }).catch(function () { location.replace('/login'); });
  });

  // ---------------------------------------------------------------- 群聊管理
  function loadChannelsAdmin() {
    JZ.api('/api/admin/spaces').then(function (j) {
      const spaces = j.spaces || [];
      if (!spaces.length) {
        $('channelAdmin').innerHTML = '<div class="empty">还没有群聊，去群聊页新建一个</div>';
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
        $('channelAdmin').innerHTML =
          items.map(function (it) {
            return '<div class="ch-row">' +
              '<span class="hash">#</span>' + JZ.esc(it.c.name) +
              '<span class="sub">' + (it.sp.memberCount || 0) + ' 位成员</span>' +
              '<a class="jz-btn jz-btn--ghost jz-btn--sm" href="/chat?channel=' +
              encodeURIComponent(it.c.id) + '" target="_blank" rel="noopener">进入聊天</a>' +
              '</div>';
          }).join('') || '<div class="empty">还没有群聊</div>' +
          '<button class="jz-btn jz-btn--ghost jz-btn--sm" id="btnNewChannelAdmin" style="margin-top:12px">+ 新建群聊</button>';
        $('btnNewChannelAdmin').addEventListener('click', function () {
          const name = prompt('群聊名字：', '');
          if (!name || !name.trim()) return;
          JZ.api('/api/channels', { method: 'POST', body: { name: name.trim() } })
            .then(function () {
              loadChannelsAdmin();
              JZ.toast('已创建，去群聊页用「邀请成员」拉人进群', 'ok');
            })
            .catch(function (e) { JZ.toast(e.message, 'fail'); });
        });
      });
    }).catch(function (e) {
      $('channelAdmin').innerHTML = '<div class="empty">' + JZ.esc(e.message) + '</div>';
    });
  }

  $('btnRefreshChannels').addEventListener('click', loadChannelsAdmin);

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
          '<td>' + (u.role === 'admin' ? '管理员' : '成员') + '</td>' +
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
          '<td>' + JZ.esc(r.botKey || '-') + '</td>' +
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
      action: action, channelId: row.channelId, botKey: row.botKey
    } }).then(function (j) {
      JZ.toast(j.msg || (action === 'compress' ? '压缩任务已下发' : '已重置'), 'ok');
      loadCtx();
    }).catch(function (e) { JZ.toast(e.message, 'fail'); });
  }

  function loadCtx() {
    JZ.api('/api/admin/chat/context').then(function (j) {
      const tb = $('ctxTable').querySelector('tbody');
      tb.innerHTML = (j.rows || []).map(function (r) {
        return '<tr>' +
          '<td>' + JZ.esc(r.channelName || r.channelId) + '</td>' +
          '<td>' + JZ.esc(r.botName || r.botKey) + '</td>' +
          '<td class="jz-table__num" title="' + JZ.esc(r.ctxId || '') + '">e' + (r.epoch || 1) + '</td>' +
          '<td class="jz-table__num">' + (r.msgCount || 0) + '</td>' +
          '<td class="jz-table__mono">' + (r.lastMs ? JZ.fmtTime(r.lastMs) : '—') + '</td>' +
          '<td class="jz-table__num">' +
          '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-ctx="compress"' +
          ' data-cid="' + JZ.esc(r.channelId) + '" data-bk="' + JZ.esc(r.botKey) + '">压缩</button> ' +
          '<button class="jz-btn jz-btn--ghost jz-btn--sm" data-ctx="reset"' +
          ' data-cid="' + JZ.esc(r.channelId) + '" data-bk="' + JZ.esc(r.botKey) + '">重置</button>' +
          '</td></tr>';
      }).join('') || '<tr><td colspan="6" class="empty">还没有群聊上下文（先让 bot 在群里派过活）</td></tr>';

      Array.prototype.forEach.call(tb.querySelectorAll('[data-ctx]'), function (el) {
        el.addEventListener('click', function () {
          ctxAction({ channelId: el.dataset.cid, botKey: el.dataset.bk }, el.dataset.ctx);
        });
      });
    }).catch(function (e) {
      $('ctxTable').querySelector('tbody').innerHTML =
        '<tr><td colspan="5" class="empty">' + JZ.esc(e.message) + '</td></tr>';
    });
  }

  $('btnRefreshCtx').addEventListener('click', loadCtx);

  JZ.api('/api/auth/me').then(function (me) {
    if (me.role !== 'admin') {
      location.replace('/chat');
      return;
    }
    S.me = me;
    $('who').textContent = me.name + ' · 管理员';
    return loadUsers().then(function () {
      return loadInvites();
    }).then(function () {
      return loadBots();
    });
  }).catch(function () {
    location.replace('/login');
  });
})();
