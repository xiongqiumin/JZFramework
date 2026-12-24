// 群聊页
//
// 一条常连(/api/events)推所有下行: chat / chat_delete / chat_system / channel。
// 自己的发言也走同一条通道回显 —— 服务端 POST 返回后立刻本地插入, SSE 那份按 id 去重。
(function () {
  'use strict';

  const isAdminRole = function (role) { return role === 'admin' || role === 'superadmin'; };

  const S = {
    me: null,
    spaces: [],                           // 老接口那一层(管理台用); 群聊页不再按它渲染
    convs: [],                            // 会话列表: 群聊 + 单聊混排的一层(侧栏就渲染它)
    contacts: [],                         // 企业内联系人(侧栏底部那一列, 点一下直接开单聊)
    channel: null,          // { id, spaceId, name, kind }
    members: [],
    msgs: [],
    es: null,
    mention: { open: false, items: [], sel: 0, start: -1 },
    slash: { open: false, items: [], sel: 0 },   // 输入框命令弹窗(/stop …)
    botState: {},                         // botKey -> {online,busy,failed,...}: chat_bot_state 推来的权威状态
    userState: {},                        // userId -> {online}: chat_user_state 推来的人的在线状态
    atBottom: true,
    tab: 'members',                       // 右栏: members / files
    fileDir: '',                          // 群文件当前目录(相对群空间根, ""=根)
    files: { dirs: [], files: [] }
  };

  // 视图脚本: 元素查询限定在本视图片段内(spa.js 在加载脚本前设 window.__JZ_VIEW__)。
  // 视图 keep-alive 时 #thread/#btnSend 等 id 会同时存在多份, 全局 getElementById 会拿到别人的。
  const VIEW = window.__JZ_VIEW__ || document;
  const $ = function (id) {
    const el = VIEW.querySelector('#' + id);
    return el || document['getElementById'](id);
  };
  const thread = $('thread');
  const input = $('input');
  const mentionPop = $('mentionPop');
  const slashPop = $('slashPop');
  let COMPOSER = null;          // common.js::JZ.composer 返回的公共输入框控件

  // ---------------------------------------------------------------- 渲染
  function avatarChar(name) {
    const s = String(name || '?').trim();
    return s ? s.slice(0, 1).toUpperCase() : '?';
  }

  // 成员里的"我": 群成员同时包含 user 和 bot, 只有 user 且 userId == 自己的 id 才是自己
  function isMe(m) {
    return !!(m && m.kind === 'user' && S.me && m.userId === S.me.id);
  }

  function escRe(s) {
    return String(s).replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
  }

  // 消息正文里的 @名字 高亮: JZ.md 出来的 HTML, 只处理纯文本片段(跳过标签和 <code> 内部),
  // 否则会把 href/属性里的 @ 也染色。
  function paintAtText(text) {
    if (!text || text.indexOf('@') < 0 || !S.members.length) return text;
    const names = S.members.map(function (m) { return m.name || ''; })
      .filter(Boolean).sort(function (a, b) { return b.length - a.length; });
    if (!names.length) return text;
    // 名字先按 HTML 转义再进正则: md 出来的文本里 & < > 已是实体
    const alts = names.map(function (n) { return escRe(JZ.esc(n)); }).join('|');
    const re = new RegExp('@(' + alts + ')(?![0-9A-Za-z_\\u4e00-\\u9fa5])', 'g');
    return text.replace(re, function (all, name) {
      const mine = S.me && (name === JZ.esc(S.me.name));
      return '<span class="at' + (mine ? ' at-me' : '') + '">@' + name + '</span>';
    });
  }

  function highlightAt(html) {
    if (!html || html.indexOf('@') < 0) return html;
    let out = '';
    let i = 0;
    while (i < html.length) {
      const lt = html.indexOf('<', i);
      out += paintAtText(lt < 0 ? html.slice(i) : html.slice(i, lt));
      if (lt < 0) break;
      const gt = html.indexOf('>', lt);
      const tag = gt < 0 ? html.slice(lt) : html.slice(lt, gt + 1);
      out += tag;
      i = gt < 0 ? html.length : gt + 1;
      // 行内代码/代码块里的 @ 不算提及, 整段跳过
      if (gt >= 0 && /^<code[\s>]/i.test(tag)) {
        const end = html.indexOf('</code>', i);
        if (end >= 0) { out += html.slice(i, end); i = end; }
      }
    }
    return out;
  }

  // 这条消息有没有 @ 我: 优先用服务端存的 mentions, 老消息没有就退回文本匹配
  function mentionedMe(m) {
    if (m.kind === 'system' || !S.me) return false;
    if (m.userId === S.me.id) return false;
    if (Array.isArray(m.mentions) && m.mentions.length) {
      return m.mentions.some(function (x) { return x && x.kind === 'user' && x.id === S.me.id; });
    }
    return !!S.me.name && String(m.text || '').indexOf('@' + S.me.name) >= 0;
  }

  // 左侧 = 扁平会话列表: 群聊与单聊混排成一层, 不显示空间分组、也不区分"群/单聊"两大块
  // (IM 的会话列表就是一层)。排序 = 最后一条消息倒序(有新消息的浮上来), 没有消息的按创建时间。
  // 右侧状态: 有 @ 我 → 红色 "@N" 药丸 + 名字加粗; 只有未读 → 一个小红点。
  function sideSortKey(ch) {
    return (ch.lastAt || ch.createdAt || 0);
  }

  // 会话列表 = 服务端 /api/channels 的 conversations(群 + 单聊一层)。
  // 老接口的 spaces 一层仍然返回(管理台建定时任务要用), 但群聊页不再按它渲染。
  function allConversations() {
    return S.convs || [];
  }

  function channelById(cid) {
    return allConversations().find(function (c) { return c.id === cid; }) || null;
  }

  function mentionsMe(m) {
    return !!(m && S.me && Array.isArray(m.mentions) &&
      m.mentions.some(function (x) { return x && x.kind === 'user' && x.id === S.me.id; }));
  }

  function isDm(ch) {
    return !!(ch && ch.kind === 'dm');
  }

  // 会话显示名: 单聊用对端名字(服务端按"我是谁"算好放在 name 里), 群聊用群名
  function convName(ch) {
    return (ch && ch.name) || '未命名会话';
  }

  // 侧栏那行"最后一条消息摘要": 只给一行、能看懂是谁说的
  function convPreview(ch) {
    if (!ch.lastText) return '';
    const who = isDm(ch) ? '' : (ch.lastSender ? ch.lastSender + ': ' : '');
    return who + ch.lastText;
  }

  function renderSide() {
    const box = $('spaceList');
    box.innerHTML = '';
    const all = allConversations().slice();
    if (!all.length) {
      box.innerHTML = '<div class="side-empty">还没有会话<br>在下面联系人里点一个人开聊，或等管理员拉群</div>';
    } else {
      all.sort(function (a, b) {
        const d = sideSortKey(b) - sideSortKey(a);
        return d !== 0 ? d : (b.createdAt || 0) - (a.createdAt || 0);
      });
      all.forEach(function (ch) {
        const unread = ch.unread | 0, men = ch.unreadMentions | 0;
        const el = document.createElement('div');
        el.className = 'channel' + (S.channel && S.channel.id === ch.id ? ' is-active' : '') +
          (men ? ' has-mention' : '');
        el.dataset.id = ch.id;
        el.title = (isDm(ch) ? '单聊 · ' + convName(ch) : '群聊 #' + ch.name) +
          (ch.description ? '\n' + ch.description : '') +
          '\n共 ' + (ch.messageCount || 0) + ' 条消息' +
          (unread ? '\n未读 ' + unread + (men ? '，其中 ' + men + ' 条 @ 你' : '') : '');
        const badge = men
          ? '<span class="badge" title="' + men + ' 条 @ 你">@' + (men > 99 ? '99+' : men) + '</span>'
          : (unread ? '<span class="dot-badge" title="' + unread + ' 条未读"></span>' : '');
        // 单聊没有 # 那个井号(那是"频道"的记号), 换成头像式的首字 + 在线点
        const peerBot = isDm(ch) && ch.peer && ch.peer.isBot;
        const lead = isDm(ch)
          ? '<span class="avatar' + (peerBot ? ' avatar--bot' : '') + '" title="' +
            (peerBot ? 'BOT' : '') + (ch.peer && ch.peer.online ? '在线' : '离线') + '">' +
            JZ.esc(avatarChar(convName(ch))) + '</span>'
          : '<span class="hash">#</span>';
        el.innerHTML = lead +
          '<span class="channel__txt">' +
          '<span class="channel__name">' + JZ.esc(convName(ch)) + '</span>' +
          '<span class="channel__last">' + JZ.esc(convPreview(ch)) + '</span>' +
          '</span>' + badge;
        el.addEventListener('click', function () {
          selectChannel(ch.id);
        });
        box.appendChild(el);
      });
    }
    // 联系人区: 会话列表下面一条分隔 + 能聊的人(点一下开单聊) + "找人"入口
    renderContactBlock(box);
  }

  // 标题栏提示: 其它群里有 @ 我 的未读时, 前面挂 "(N)"; 正在看的群不算。
  function updateTitle() {
    if (location.pathname !== '/chat') return;      // 切到别的视图时别抢标题
    let men = 0;
    allConversations().forEach(function (ch) {
      if (S.channel && ch.id === S.channel.id) return;
      men += (ch.unreadMentions | 0);
    });
    document.title = (men ? '(' + (men > 99 ? '99+' : men) + ') ' : '') + '聊天 · JZ Agent';
  }

  // ---------------------------------------------------------------- 联系人
  // **没有"好友关系"**: 企业内用户之间不用加好友, 侧栏那一列就是"能聊的人"。
  // 点一下 = 直接开单聊(服务端幂等: 会话 id 由两端 id 派生, 点几次都是同一个会话)。
  // 顶上那个 ＋ 只是"按名字找人"(/api/users/search) —— 方便人多的企业里定位某一个,
  // 不是"加好友", 也不改变谁能不能聊(所有人本来就能聊)。
  function renderContactBlock(box) {
    const cs = S.contacts || [];
    const sep = document.createElement('div');
    sep.className = 'side-sep';
    sep.innerHTML = '<span>联系人' + (cs.length ? '（' + cs.length + '）' : '') + '</span>' +
      '<button class="side-add" type="button" title="找人说句话">＋</button>';
    sep.querySelector('.side-add').addEventListener('click', function (ev) {
      ev.stopPropagation();
      openContactDialog();
    });
    box.appendChild(sep);
    if (!cs.length) {
      const em = document.createElement('div');
      em.className = 'side-empty side-empty--sm';
      em.textContent = '企业里还没有其它同事，等管理员开账号';
      box.appendChild(em);
      return;
    }
    cs.forEach(function (c) {
      const isBot = c.kind === 'bot' || c.role === 'bot';
      const el = document.createElement('div');
      el.className = 'contact' + (isBot ? ' bot' : '');
      el.dataset.id = c.id;
      // bot 的"在线"是它那台 cli 连着; 和同事的在线(页面常开)同一个绿点, 语义不同但都叫在线
      el.title = (isBot ? 'BOT · ' : '') + c.name +
        (c.online ? (isBot ? '（空闲）' : '（在线）') : (isBot ? '（离线）' : '（离线）')) +
        '\n点一下开单聊' + (isBot ? '（单聊里每句话都直接给它，不用 @）' : '');
      el.innerHTML = '<span class="dot' + (c.online ? ' is-on' : '') + '"></span>' +
        '<span class="contact__name">' + JZ.esc(c.name) + '</span>' +
        (isBot ? '<span class="contact__tag">BOT</span>' : '');
      el.addEventListener('click', function () { openDm(c); });
      box.appendChild(el);
    });
  }

  // 联系人列表: GET /api/contacts(能聊的人 + 在线态 + 已有单聊的 channelId)
  function loadContacts() {
    return JZ.api('/api/contacts').then(function (j) {
      S.contacts = (j && j.contacts) || [];
      renderSide();
    }).catch(function () { /* 老服务端没有这条接口: 侧栏就没有联系人区, 不影响聊天 */ });
  }

  // 点联系人: 开单聊(服务端建/取会话, 幂等) -> 进会话。
  // 已经有会话的直接用现成 channelId, 省一次请求。
  function openDm(c) {
    if (c && c.channelId) { loadChannels(c.channelId); return; }
    JZ.api('/api/contacts', { method: 'POST', body: { action: 'dm', userId: c.id } })
      .then(function (j) {
        if (!j || !j.channelId) { JZ.toast('打开单聊失败', 'fail'); return; }
        if (c) c.channelId = j.channelId;
        return loadChannels(j.channelId);      // 新会话要先进列表, 否则 selectChannel 找不到它
      }).catch(function (e) { JZ.toast('打开单聊失败: ' + e.message, 'fail'); });
  }

  // 找人弹窗: 按名字搜 -> 点结果直接开聊(不需要加好友/等同意)
  function openContactDialog() {
    dialog('找人说句话',
      '<div class="jz-field"><label class="jz-label">按名字找同事</label>' +
      '<input class="jz-input" id="frQuery" placeholder="输入名字片段，回车搜索"></div>' +
      '<div id="frResult" class="fr-result"><div class="jz-empty">输入名字后回车</div></div>',
      '<button class="jz-btn jz-btn--primary" id="frSearch" type="button">搜索</button>' +
      '<button class="jz-btn jz-btn--ghost" type="button" data-close="1">关闭</button>');
    const q = $('frQuery');
    const box = $('frResult');
    const paint = function (users) {
      if (!users.length) {
        box.innerHTML = '<div class="jz-empty">没找到这个人</div>';
        return;
      }
      box.innerHTML = users.map(function (u, i) {
        return '<div class="fr-row" data-i="' + i + '">' +
          '<span class="fr-row__name">' + JZ.esc(u.name) +
          (u.role === 'bot' ? '<span class="contact__tag">BOT</span>' : '') + '</span>' +
          '<button class="jz-btn jz-btn--sm jz-btn--primary" type="button" data-i="' + i + '">' +
          '发消息</button></div>';
      }).join('');
      Array.prototype.forEach.call(box.querySelectorAll('button[data-i]'), function (b) {
        b.addEventListener('click', function () {
          const u = users[Number(b.dataset.i)];
          $('dlg').hidden = true;
          openDm({ id: u.id, name: u.name, channelId: u.channelId });
        });
      });
    };
    const doSearch = function () {
      const kw = q.value.trim();
      if (!kw) return;
      box.innerHTML = '<div class="jz-empty">搜索中…</div>';
      JZ.api('/api/users/search?q=' + encodeURIComponent(kw))
        .then(function (j) { paint((j && j.users) || []); })
        .catch(function (e) { box.innerHTML = '<div class="jz-empty">' + JZ.esc(e.message) + '</div>'; });
    };
    $('frSearch').addEventListener('click', doSearch);
    q.addEventListener('keydown', function (e) { if (e.key === 'Enter') doSearch(); });
    q.focus();
  }

  // 标已读: 本地清零 + 上报"我的游标到这"(失败无所谓, 下次打开这个群会再报一次)。
  function markRead(cid, seq) {
    const ch = channelById(cid);
    let n = seq || 0;
    if (ch) {
      if (n < (ch.readSeq || 0)) n = ch.readSeq || 0;
      ch.readSeq = n;
      ch.unread = 0;
      ch.unreadMentions = 0;
    }
    renderSide();
    updateTitle();
    if (!cid || !n) return;
    JZ.api('/api/channels/read', { method: 'POST', body: { channelId: cid, seq: n } })
      .catch(function () { /* 离线/失败: 下次进来再报 */ });
  }

  // 收到一条消息: 更新侧栏元数据(最后消息时间/序号/总数/摘要), 让会话按活跃度排上去。
  // 未读不在这里加 —— 由调用方按"是不是当前会话/窗口在不在前台"决定。
  function noteMessage(m) {
    const ch = channelById(m.channelId);
    if (!ch) return false;
    ch.messageCount = (ch.messageCount || 0) + 1;
    ch.lastSeq = Math.max(ch.lastSeq || 0, m.seq || 0);
    ch.lastAt = m.createdAt || Date.now();
    // 侧栏那行摘要跟着刷新(只有文字/图片/媒体 → 与 server::lastMessagePreview 同一套说法)
    let last = String(m.text || '').trim();
    if (!last) {
      last = (m.images && m.images.length) ? '[图片]'
        : ((m.attachments && m.attachments.length) ? '[媒体]' : '');
    }
    if (last) ch.lastText = last.length > 60 ? last.slice(0, 60) + '…' : last;
    ch.lastSender = m.userName || '';
    return true;
  }

  function renderMembers() {
    const box = $('memberList');
    box.innerHTML = '';
    if (!S.members.length) {
      box.innerHTML = '<div class="member" style="opacity:.5">暂无成员</div>';
      return;
    }
    S.members.forEach(function (m) {
      const el = document.createElement('div');
      const isBot = m.kind === 'bot';
      // 状态以服务端推来的状态为准(bot: chat_bot_state; 人: chat_user_state), 没推过才用进群快照
      const st = (isBot && S.botState[m.userId]) || m;
      const us = (!isBot && S.userState[m.userId]) || m;
      const isFail = isBot && !!st.failed;
      // 人: 有开着的页面常连才算在线; 没收到过推送时用快照(同样是服务端算的)
      const online = isBot ? (st.online !== false) : (us.online !== false);
      const busy = isBot && !isFail && online && !!st.busy;
      // 身份标签(最右, 一直保留): bot 就是 BOT, 人不分状态
      const tag = isBot ? 'BOT'
        : (m.role === 'superadmin' ? '超级管理员' : (m.role === 'admin' ? '管理员' : '成员'));
      // 任务状态标签(紧跟名字, 和"我"同一排): 这个是该 bot 在**当前群**的活干没干着。
      // 离线不显示(左边的点已经灰了), 失败要显眼
      let stTag = '';
      if (isBot && isFail) stTag = '需干预';
      else if (busy) stTag = '运行中';
      else if (isBot && online) stTag = '空闲';
      el.className = 'member' + (isBot ? ' bot' : '') + (online ? ' is-online' : '') +
        (isFail ? ' is-fail' : '') + (busy ? ' is-busy' : '');
      el.dataset.key = m.userId || '';         // 增量更新时定位
      el.innerHTML = '<span class="dot"></span>' +
        '<span class="name">' + JZ.esc(m.name) + '</span>' +
        (stTag ? '<span class="st">' + stTag + '</span>' : '') +
        (isMe(m) ? '<span class="me">我</span>' : '') +
        '<span class="tag">' + tag + '</span>';
      el.title = isBot ? (m.description || ('由 ' + (m.agentId || '') + ' 提供'))
        : (isMe(m) ? '这是你自己' : '');
      // 失败态的 bot 可点击: 管理员弹恢复框, 普通用户提示需管理员处理
      if (isFail) {
        el.classList.add('clickable');
        // 失败原因/任务号在推送来的状态里, 合并进快照成员再弹框
        el.addEventListener('click', function () { botFailDialog(Object.assign({}, m, st)); });
      }
      // 右键 bot: 运行中给「停止执行」, 失败态给「恢复服务」(admin)。普通成员没可用项就不弹。
      // 成员列表每次状态推送都会整体重绘, 监听器随节点一起丢, 不用解绑。
      if (isBot) {
        el.addEventListener('contextmenu', function (ev) {
          const items = [];
          if (busy) {
            items.push({ label: '停止执行', danger: true, run: function () { stopBotRun(m, st); } });
          }
          if (isFail && S.me && isAdminRole(S.me.role)) {
            items.push({ label: '恢复服务', run: function () { botFailDialog(Object.assign({}, m, st)); } });
          }
          if (!items.length) { closeBotMenu(); return; }
          ev.preventDefault();
          botMenuAt(ev.clientX, ev.clientY, items);
        });
      }
      box.appendChild(el);
    });
  }

  // bot 失败态恢复: 管理员点击右侧失败 bot → 弹框(原因 + 恢复 / 恢复并重置上下文)
  function botFailDialog(m) {
    const admin = !!(S.me && isAdminRole(S.me.role));
    const reason = m.failReason || '任务执行失败';
    if (!admin) {
      JZ.toast('「' + m.name + '」出现内部错误，需管理员处理', 'warn');
      return;
    }
    dialog('恢复「' + m.name + '」',
      '<div class="jz-field"><label class="jz-label">失败原因</label>' +
      '<div class="fail-reason">' + JZ.esc(reason) + '</div></div>' +
      '<div class="jz-field" style="font-size:12.5px;color:var(--jz-muted)">' +
      '恢复后该 bot 可继续派活，上下文保留到失败前的位置；重置上下文则从全新记忆开始。</div>',
      '<button class="jz-btn jz-btn--primary" id="recOk">恢复</button>' +
      '<button class="jz-btn jz-btn--ghost" id="recReset">恢复并重置上下文</button>' +
      '<button class="jz-btn jz-btn--ghost" data-close="1">取消</button>');
    $('recOk').addEventListener('click', function () { recoverBot(m, false); });
    $('recReset').addEventListener('click', function () { recoverBot(m, true); });
  }

  // ---------------------------------------------------------------- 成员右键菜单
  // 目前只有「停止执行」(mode=stop, 硬停这一轮) + 失败态的「恢复服务」。
  // 语义打断(mode=steer, 立刻停机 + 收尾轮)走输入框 `@bot /stop`, 不在这里加第二入口。
  let botMenu = null;
  function closeBotMenu() {
    if (botMenu) { botMenu.remove(); botMenu = null; }
  }
  function botMenuAt(x, y, items) {
    closeBotMenu();
    botMenu = document.createElement('div');
    botMenu.className = 'ctx-menu';
    items.forEach(function (it) {
      const b = document.createElement('button');
      b.type = 'button';
      b.className = 'ctx-item' + (it.danger ? ' is-danger' : '');
      b.textContent = it.label;
      b.addEventListener('click', function (ev) {
        ev.stopPropagation();
        closeBotMenu();
        it.run();
      });
      botMenu.appendChild(b);
    });
    document.body.appendChild(botMenu);
    // 先量后定位: 贴右边/下边时往回收, 不出屏
    const r = botMenu.getBoundingClientRect();
    botMenu.style.left = Math.max(8, Math.min(x, window.innerWidth - r.width - 8)) + 'px';
    botMenu.style.top = Math.max(8, Math.min(y, window.innerHeight - r.height - 8)) + 'px';
  }
  // 停止 = 停掉它在这个群的这一轮。已产出的正文仍会落成一条消息(不白跑),
  // 任务本身由 cli 侧取消; 之后要它继续, 重新 @ 一次即可。
  function stopBotRun(m, st) {
    if (!S.channel) return;
    dialog('停止执行?',
      '<div class="jz-field"><label class="jz-label">' + JZ.esc(m.name) + '</label>' +
      '<div class="fail-reason">停掉它在这个群里的这一轮' +
      (st && st.runningTaskId ? '（任务 ' + JZ.esc(st.runningTaskId) + '）' : '') +
      '。已经产出的内容会保留成一条回复；需要它再做，重新 @ 一次即可。</div></div>',
      '<button class="jz-btn jz-btn--primary" id="stopOk" type="button">停止执行</button>' +
      '<button class="jz-btn jz-btn--ghost" type="button" data-close="1">算了</button>');
    $('stopOk').addEventListener('click', function () {
      $('dlg').hidden = true;
      JZ.api('/api/chat/bots/interrupt', {
        method: 'POST',
        body: { channelId: S.channel.id, userId: m.userId, mode: 'stop' }
      }).then(function () {
        JZ.toast('已让「' + m.name + '」停下', 'ok');
      }).catch(function (e) { JZ.toast('停止失败: ' + e.message, 'fail'); });
    });
  }
  document.addEventListener('click', closeBotMenu);
  document.addEventListener('contextmenu', function (ev) {
    // 成员上的 contextmenu 已 preventDefault, 这里只收"点在别处"的那种
    if (!ev.defaultPrevented) closeBotMenu();
  });
  window.addEventListener('resize', closeBotMenu);
  window.addEventListener('scroll', closeBotMenu, true);

  function recoverBot(m, resetContext) {
    JZ.api('/api/admin/chat/health', {
      method: 'POST',
      body: { channelId: S.channel.id, botKey: m.userId, action: 'recover', resetContext: resetContext }
    }).then(function () {
      $('dlg').hidden = true;
      JZ.toast(resetContext ? '已恢复，并重置了上下文' : '已恢复，bot 可继续服务', 'ok');
      if (S.channel) selectChannel(S.channel.id);
    }).catch(function (e) { JZ.toast('恢复失败: ' + e.message, 'fail'); });
  }

  // 消息正文: 只渲染 markdown + @ 高亮。
  // 历史上有过"正文里的 /space/*.html 链接 -> iframe 预览卡片"(约 150 行: snapHtml /
  // snapWatch / fitSnap / bodyHtml + 服务端注入的尺寸探针)。**已移除**: 聊天里嵌别人写的
  // HTML 页面, 安全上要一直维护 CSP sandbox, 体验上也要考虑 iframe 挂载/回收 —— 而聊天
  // 只需要"图能显示、视频能播、文件能下载"。要看页面就点链接在新标签页打开(/site/ 有沙箱)。
  function bodyHtml(text) {
    const src = String(text == null ? '' : text);
    if (!src.trim()) return '';
    return '<div class="msg-text">' + highlightAt(JZ.md(src)) + '</div>';
  }

  // 正文里的 [图N] -> 内联小缩略图。N 是发送时由 {{img:N}} 换来的编号(JZ.splitImgTokens),
  // m.images 的顺序与编号一一对应(第 N 张 = images[N-1]), 所以"这句话配哪张图"看得出来了。
  // @提及的高亮与 bodyHtml 同一条路(highlightAt), 别把那个弄丢。
  function inlineImgs(text, images) {
    const imgs = images || [];
    let n = 0;
    const html = JZ.md(String(text == null ? '' : text)).replace(/\[图(\d+)\]/g, function (all, k) {
      const src = imgs[Number(k) - 1];
      if (!src) return all;
      n++;
      return '<img class="chat-img chat-img--inline" src="' + JZ.esc(src) +
        '" alt="[图' + k + ']">';
    });
    // 没被正文引用的图(拖进来但没落位): 排在后面, 不静默丢掉
    const rest = imgs.slice(n).map(function (src) {
      return '<img class="chat-img" src="' + JZ.esc(src) + '" alt="图片">';
    }).join('');
    const out = html + rest;
    return out.trim() ? '<div class="msg-text">' + highlightAt(out) + '</div>' : '';
  }

  function msgHtml(m) {
    if (m.kind === 'system') {
      return '<div class="msg msg--system" data-id="' + JZ.esc(m.id) + '">' +
        '<div class="msg-text">' + JZ.esc(m.text) + '</div></div>';
    }
    const isBot = m.kind === 'bot';
    const atMe = mentionedMe(m);
    // 打断产生的内容不是完整答复: 停止执行 -> 中断前的残段, 超时 -> 被强制收尾的总结轮
    const cut = m.status === 'interrupted' ? '已打断'
      : (m.status === 'timeout' ? '超时总结' : '');
    let html = '<div class="msg ' + (isBot ? 'msg--bot' : 'msg--user') + (atMe ? ' msg--at-me' : '') +
      (cut ? ' msg--cut' : '') +
      '" data-id="' + JZ.esc(m.id) + '">' +
      '<div class="msg-avatar">' + JZ.esc(avatarChar(m.userName)) + '</div>' +
      '<div class="msg-body">' +
      '<div class="msg-hd"><span class="msg-name">' + JZ.esc(m.userName) + '</span>' +
      (isBot ? '<span class="msg-badge">BOT</span>' : '') +
      (atMe ? '<span class="msg-badge msg-badge--at">提到了我</span>' : '') +
      (cut ? '<span class="msg-badge msg-badge--cut">' + cut + '</span>' : '') +
      '<span class="msg-time">' + JZ.fmtTime(m.createdAt) + '</span></div>' +
      // 正文里的 [图N] 渲染成内联小缩略图(与 m.images 一一对应); 没被引用的图排在后面
      inlineImgs(m.text, m.images);
    // 附件渲染: 图片 -> <img>; 音视频 -> 浏览器原生播放器; 文档/其他 -> 可点的下载链接。
    // src 一律指 /space/<channelId>/<path>: 服务端那条接口已支持 Range(拖进度条) + 正确的 Content-Type。
    const shownMedia = {};      // 已经在 attachments 里渲染过的路径(正文里的同名链接不再重复画)
    // a: {kind, dur, size, name, path?, url?} —— path 走 spaceUrl 拼, 也可含 url 直接给(正文链接)
    function mediaHtml(a) {
      const u = a.url || spaceUrl(a.path);
      const label = a.name || a.path || '';
      if (a.kind === 'image') {
        return '<img class="chat-img" src="' + JZ.esc(u) + '" alt="' + JZ.esc(label) +
          '" loading="lazy">';
      }
      if (a.kind === 'video') {
        return '<div class="chat-media"><video class="chat-video" controls preload="metadata" src="' +
          JZ.esc(u) + '"></video>' +
          '<div class="chat-media__meta">' + JZ.esc(label) +
          (a.dur ? ' · ' + fmtDur(a.dur) : '') +
          (a.size ? ' · ' + fmtBytes(a.size) : '') + '</div></div>';
      }
      if (a.kind === 'audio') {
        return '<div class="chat-media"><audio class="chat-audio" controls preload="metadata" src="' +
          JZ.esc(u) + '"></audio>' +
          '<div class="chat-media__meta">🎵 ' + JZ.esc(label) +
          (a.dur ? ' · ' + fmtDur(a.dur) : '') +
          (a.size ? ' · ' + fmtBytes(a.size) : '') + '</div></div>';
      }
      // 文档(doc/csv/xlsx…)/其他(zip、没后缀…): 不自作聪明去渲染, 给一条能点开的链接
      const meta = JZ.kindMeta ? JZ.kindMeta(a.kind || 'other') : { ico: '📦', name: '文件' };
      return '<div class="chat-file"><a href="' + JZ.esc(u) + '" target="_blank" rel="noopener">' +
        '<span class="chat-file__ic">' + meta.ico + '</span>' +
        '<span class="chat-file__nm">' + JZ.esc(label) + '</span></a>' +
        '<div class="chat-media__meta">' + meta.name +
        (a.size ? ' · ' + fmtBytes(a.size) : '') + '</div></div>';
    }
    (m.attachments || []).forEach(function (a) {
      if (!a || !a.path) return;
      shownMedia[spaceUrl(a.path)] = 1;
      html += mediaHtml(a);
    });
    // bot/server 的回复里**直接写了群空间媒体链接**的情况(最常见: agent 用 file_sync 推了
    // 一张图/一段录屏, 然后把下载链接写进答复)。以前这些链接只是一行死链文本, 现在原地
    // 变成图/播放器。媒体统一排在正文之后(与图片附件同处), 不按链接位置插进正文里 ——
    // 正文中间插一张大图会把一段连续的说明劈开, 反而不如"文字后面跟上媒体"好读。
    (JZ.mediaLinks ? JZ.mediaLinks(m.text) : []).forEach(function (lk) {
      if (shownMedia[lk.url]) return;
      shownMedia[lk.url] = 1;
      html += mediaHtml({ kind: lk.kind, url: lk.url, name: lk.name });
    });
    html += '<div class="msg-tools">';
    if (m.taskId && S.me && isAdminRole(S.me.role)) {
      // 任务详情 → 控制台对话: /agent?id=<agent>&task=<taskId>, 管理员可继续说, 回复自动回群
      const ag = m.agentId || '';
      const q = ag ? '?id=' + encodeURIComponent(ag) + '&task=' : '?task=';
      html += '<a class="msg-tool" href="/agent' + q + encodeURIComponent(m.taskId) +
        '" target="_blank" rel="noopener">去控制台继续 ↗</a>';
    }
    if (S.me && (isAdminRole(S.me.role) || m.userId === S.me.id)) {
      html += '<button class="msg-tool" data-del="' + JZ.esc(m.id) + '">删除</button>';
    }
    html += '</div></div></div>';
    return html;
  }

  // 消息列表走通用 JZ.lazyList: 首屏由 loadChannel 喂进来, 之后新消息 upsert(局部 patch),
  // 上滑到顶用 before 游标翻更早的页。不再整栏 innerHTML —— 那会重建所有节点(播放器会重载)。
  const MSG_PAGE = 40;                 // 一屏约 40 条; overscan=1 → 每次取 80 条缓存
  const msgList = JZ.lazyList && JZ.lazyList.create({
    mount: thread,
    keyOf: function (m) { return m.id; },
    renderRow: msgHtml,
    pageSize: MSG_PAGE,
    overscan: 1,
    emptyHtml: '还没有消息，说点什么吧',
    onPatch: function (op) {
      if (op === 'append' && S.atBottom) thread.scrollTop = thread.scrollHeight;
    },
    fetchPage: function (dir, cursor, size) {
      if (dir !== 'prev' || !S.channel) return Promise.resolve(null);
      const cid = S.channel.id;
      return JZ.api('/api/messages?channelId=' + encodeURIComponent(cid) +
        '&before=' + encodeURIComponent(cursor) + '&limit=' + size).then(function (j) {
        const got = j.messages || [];
        // seq 游标往前翻: 下一页的 before = 这批里最小的 seq
        let min = cursor;
        got.forEach(function (m) { if (m.seq && (!min || m.seq < min)) min = m.seq; });
        return { items: got, cursor: min, hasMore: got.length >= size };
      });
    }
  });

  function renderThread() {
    if (!msgList) {
      thread.innerHTML = S.msgs.length ? S.msgs.map(msgHtml).join('')
        : '<div class="jz-empty">还没有消息，说点什么吧</div>';
      if (S.atBottom) thread.scrollTop = thread.scrollHeight;
      return;
    }
    msgList.setItems(S.msgs);
    S.msgs = msgList.items;             // 同一引用: 翻页/追加后 S.msgs 才是完整的
    if (S.atBottom) thread.scrollTop = thread.scrollHeight;
  }

  function appendMsg(m) {
    if (!msgList) {
      if (S.msgs.some(function (x) { return x.id === m.id; })) return;
      S.atBottom = (thread.scrollHeight - thread.scrollTop - thread.clientHeight) < 120;
      S.msgs.push(m);
      thread.insertAdjacentHTML('beforeend', msgHtml(m));
      if (S.atBottom) thread.scrollTop = thread.scrollHeight;
      noteMessage(m); renderSide();
      return;
    }
    // 先看插入前是不是在底部 —— 顺序反了会把"贴底"判成"不在底部", 新消息就不滚了
    S.atBottom = (thread.scrollHeight - thread.scrollTop - thread.clientHeight) < 120;
    if (msgList.upsert(m)) {
      noteMessage(m);
      renderSide();
    }
  }

  // ---------------------------------------------------------------- 右栏 tab / 群文件
  // 群文件 = 群空间(spaces/<channelId>)里的产物: 列表/上传/新建目录/改名/删除都走
  // /api/space/files*, 和 server 内部给 agent 的 group_info 是同一份目录, 也就是同一个"群文件"概念。
  // 折叠右栏(群文件头部的 ⌄ / 窄屏再点同一按钮): 列宽收成 0, 顶栏按钮再展开
  function setMembersFolded(on) {
    const lay = $('layout');
    if (lay) lay.classList.toggle('is-folded', !!on);
    const el = $('members');
    if (el && !on) el.classList.add('is-open');
  }

  function setPane(name) {
    const el = $('members');
    const narrow = window.matchMedia('(max-width: 1080px)').matches;
    // 窄屏: 再点同一按钮 = 收起侧栏
    if (narrow && S.tab === name && el.classList.contains('is-open')) {
      el.classList.remove('is-open');
      return;
    }
    setMembersFolded(false);          // 顶栏「成员」「群文件」= 展开
    S.tab = name;
    $('paneMembers').hidden = (name !== 'members');
    $('paneFiles').hidden = (name !== 'files');
    Array.prototype.forEach.call(VIEW.querySelectorAll('.side-tab'), function (b) {
      b.classList.toggle('is-active', b.dataset.tab === name);
    });
    el.classList.add('is-open');
    if (name === 'files') loadSpaceFiles(S.fileDir || '');
  }

  function spaceUrl(rel) {
    if (!S.channel) return '';
    return '/space/' + encodeURIComponent(S.channel.id) + '/' +
      String(rel).split('/').map(encodeURIComponent).join('/');
  }

  function loadSpaceFiles(dir) {
    if (!S.channel) return;
    S.fileDir = dir || '';
    const box = $('fileList');
    box.innerHTML = '<div class="fs-empty files-empty">加载中…</div>';
    const cid = S.channel.id;
    JZ.api('/api/space/files?channelId=' + encodeURIComponent(cid) +
      '&dir=' + encodeURIComponent(S.fileDir)).then(function (j) {
        if (!S.channel || S.channel.id !== cid) return;   // 期间切了群, 丢弃旧结果
        S.files = {
          dirs: j.dirs || [],
          files: (j.files || []).slice().sort(function (a, b) {
            return (b.mtime || 0) - (a.mtime || 0);       // 新文件在前, 与 group_info 一致
          })
        };
        renderFiles();
      }).catch(function (e) {
        box.innerHTML = '<div class="fs-empty files-empty">' + JZ.esc(e.message) + '</div>';
      });
  }

  function renderFiles() {
    const dirs = S.files.dirs || [];
    const files = S.files.files || [];

    // 面包屑: 群文件 / default / sub
    let crumb = '<a data-dir="">群文件</a>';
    let acc = '';
    const parts = S.fileDir ? S.fileDir.split('/') : [];
    parts.forEach(function (p) {
      acc = acc ? acc + '/' + p : p;
      crumb += ' / <a data-dir="' + JZ.esc(acc) + '">' + JZ.esc(p) + '</a>';
    });
    $('fileCrumb').innerHTML = crumb;

    if (!dirs.length && !files.length) {
      $('fileList').innerHTML = '<div class="fs-empty files-empty">还没有文件<br>点右上角图标新建或上传</div>';
      return;
    }
    // 行就是控制台文件树那一行(common.js::JZ.fileRow + ui/components.css 的 .fs-row),
    // 群里额外挂两个 hover 才出现的操作按钮, 其余 DOM/样式两边完全一样。
    const ops = [{ op: 'rename', text: '改名' }, { op: 'del', text: '删除' }];
    $('fileList').innerHTML =
      dirs.map(function (d) {
        return JZ.fileRow({
          tag: 'div', dir: true, path: d.path, name: d.name, title: d.path, ops: ops
        });
      }).join('') +
      files.map(function (f) {
        return JZ.fileRow({
          tag: 'div', path: f.path, name: f.name, meta: fmtBytes(f.size), title: f.path, ops: ops
        });
      }).join('');
  }

  // 群文件里的上传: 浏览器只能拿到 File, 走 JSON + base64(没有 multipart), 单文件上限与
  // server 侧对齐 24MB; 更大的产物应该让 agent 用 file_sync 推。
  const UP_MAX = 24 * 1024 * 1024;

  function readFileBase64(file) {
    return new Promise(function (resolve, reject) {
      const fr = new FileReader();
      fr.onerror = function () { reject(new Error('读取失败')); };
      fr.onload = function () {
        const s = String(fr.result || '');
        const comma = s.indexOf(',');
        resolve(comma >= 0 ? s.slice(comma + 1) : '');
      };
      fr.readAsDataURL(file);
    });
  }

  // uploadFiles(): 上传到群文件(只传不发) —— 老 📎 按钮那条路, 按钮并进上传下拉后
  // 暂时没有调用点; 留着是因为"只归档不发出去"和"随消息发出"是两件事, 以后可能再给个入口。
  function uploadFiles(list) {
    if (!S.channel || !list || !list.length) return;
    const all = Array.prototype.slice.call(list);
    const big = all.filter(function (f) { return f.size > UP_MAX; });
    if (big.length) {
      JZ.toast('超过 24MB 传不了: ' + big.map(function (f) { return f.name; }).join('、'), 'warn');
    }
    const ok = all.filter(function (f) { return f.size <= UP_MAX; });
    if (!ok.length) return;

    const tip = $('composerTip');
    const cid = S.channel.id;
    const dir = S.fileDir || '';
    let i = 0;
    const step = function () {
      const f = ok[i];
      if (!f) {
        tip.textContent = '已上传 ' + ok.length + ' 个文件到群文件';
        setTimeout(function () {
          if (tip.textContent.indexOf('已上传') === 0) tip.textContent = '';
        }, 4000);
        if (S.tab === 'files') loadSpaceFiles(S.fileDir);
        return;
      }
      tip.textContent = '上传中 ' + (i + 1) + '/' + ok.length + '：' + f.name;
      readFileBase64(f).then(function (data) {
        return JZ.api('/api/space/files/upload', {
          method: 'POST',
          body: { channelId: cid, dir: dir, name: f.name, data: data }
        });
      }).then(function () {
        i++; step();
      }).catch(function (e) {
        JZ.toast('「' + f.name + '」上传失败: ' + e.message, 'fail');
        i++; step();
      });
    };
    step();
  }

  // 通用输入框弹窗: resolve(名字), 取消/关闭 resolve('')。
  // 之前空名字直接 resolve -> 调用方静默 return, 用户看到的是"点确定没反应";
  // 现在空名字不关弹窗、给提示, 让用户能继续填。
  function askName(title, value) {
    return new Promise(function (resolve) {
      dialog(title,
        '<div class="jz-field"><label class="jz-label">名称</label>' +
        '<input class="jz-input" id="askNameInput" value="' + JZ.esc(value || '') + '"></div>',
        '<button class="jz-btn jz-btn--primary" id="askNameOk" type="button">确定</button>' +
        '<button class="jz-btn jz-btn--ghost" id="askNameCancel" type="button">取消</button>');
      const el = $('askNameInput');
      if (!el) { JZ.toast('弹窗打开失败, 请刷新页面', 'fail'); resolve(''); return; }
      el.focus();
      el.select();
      let done = false;
      const finish = function (v) {
        if (done) return;      // Enter + click 同时触发时只算一次
        done = true;
        $('dlg').hidden = true;
        resolve(v);
      };
      const ok = function () {
        const v = el.value.trim();
        if (!v) { el.focus(); JZ.toast('名称不能为空', 'warn'); return; }
        finish(v);
      };
      $('askNameOk').addEventListener('click', ok);
      $('askNameCancel').addEventListener('click', function () { finish(''); });
      el.addEventListener('keydown', function (ev) { if (ev.key === 'Enter') ok(); });
    });
  }

  function renameEntry(path, oldName) {
    if (!S.channel) return;
    askName('重命名', oldName).then(function (name) {
      if (!name || name === oldName) return;
      JZ.api('/api/space/files/rename', {
        method: 'POST', body: { channelId: S.channel.id, path: path, name: name }
      }).then(function () { loadSpaceFiles(S.fileDir); })
        .catch(function (e) { JZ.toast('重命名失败: ' + e.message, 'fail'); });
    });
  }

  function deleteEntry(path) {
    if (!S.channel) return;
    if (!confirm('删除「' + path + '」？删除后不可恢复')) return;
    JZ.api('/api/space/files/delete', {
      method: 'POST', body: { channelId: S.channel.id, path: path }
    }).then(function () { loadSpaceFiles(S.fileDir); })
      .catch(function (e) { JZ.toast('删除失败: ' + e.message, 'fail'); });
  }

  // ---------------------------------------------------------------- 数据
  // 地址栏跟随当前群: 只 pushState/replaceState 改 url, 不整页刷新(切群无白屏、不重连 SSE),
  // 但复制地址给别人时能直接落到同一个群(?channel= 深链, 刷新也还原)
  function findChannel(id) {
    const hit = channelById(id);
    return hit ? { ch: hit } : null;
  }

  // 一律 replaceState: 切群只是同一页里的局部导航, 不能算一次"页面跳转"。
  // pushState 会让每个群各占一条历史项, 点三个群就得按三次后退才离开 /chat, 很难受。
  function syncUrl(id) {
    const u = new URL(location.href);
    u.searchParams.set('channel', id);
    const url = u.pathname + u.search;
    if (url === location.pathname + location.search) return;   // 已经对了, 别白写
    history.replaceState({ channel: id }, '', url);
  }

  // 选中一个会话(群聊或单聊)。meta 从会话列表快照里取 —— 名字/对端/简介都在里面,
  // 不用为了显示标题再问一次服务端。
  function selectChannel(id) {
    syncUrl(id);
    const meta = channelById(id);
    const ch = meta || { id: id, name: id, kind: 'group' };
    const dm = isDm(ch);
    S.channel = {
      id: id, spaceId: ch.spaceId || '', name: convName(ch),
      description: ch.description || '', kind: ch.kind || 'group',
      peer: ch.peer || null
    };
    S.msgs = [];
    S.botState = {};     // 换会话: 上一个的推送状态不能带过来
    S.userState = {};    // 同理: 人的在线表按空间推, 换群先清空(快照里会带一份准确的)
    S.fileDir = '';
    S.files = { dirs: [], files: [] };
    thread.innerHTML = '<div class="jz-empty">加载中…</div>';
    // 单聊的标题就是对人名, 前面没有那个"#" —— 井号是频道/群的记号
    $('channelName').textContent = dm ? convName(ch) : '# ' + convName(ch);
    $('channelSub').textContent = dm
      ? ((ch.peer && ch.peer.isBot ? 'BOT · ' : '') +
         ((ch.peer && ch.peer.online) ? (ch.peer.isBot ? '空闲' : '在线') : '离线'))
      : '';
    $('composerTip').textContent = '';
    renderSide();
    if (isNarrow()) setSideOpen(false);      // 手机: 选完就收起抽屉回到消息区

    // 成员列表: 群聊问空间成员(老接口), 单聊问会话成员(同一个接口的 channelId 分支)。
    // 单聊没有协作空间, spaceId 是空的 —— 所以这里按 kind 分流, 不能一律传 spaceId。
    const memUrl = dm
      ? '/api/space/members?channelId=' + encodeURIComponent(id)
      : '/api/space/members?spaceId=' + encodeURIComponent(ch.spaceId || '');
    Promise.all([
      JZ.api('/api/messages?channelId=' + encodeURIComponent(id) + '&limit=80'),
      JZ.api(memUrl)
    ]).then(function (r) {
      S.msgs = r[0].messages || [];
      S.members = r[1].members || [];
      // 副标题: 成员数 + 群信息(过长截断, 全文放 title); 单聊只显示在线态, 不显示人数
      const desc = ch.description || '';
      if (!dm) {
        const sub = S.members.length + ' 位成员';
        $('channelSub').textContent = desc
          ? sub + ' · ' + (desc.length > 40 ? desc.slice(0, 40) + '…' : desc)
          : sub;
        $('channelSub').title = desc;
      }
      renderMembers();
      renderThread();
      thread.scrollTop = thread.scrollHeight;
      S.atBottom = true;
      // 首屏 80 条: before 游标 = 最小 seq; hasMore = 拉满一页说明前面可能还有
      if (msgList) {
        const seqs = S.msgs.map(function (m) { return m.seq || 0; }).filter(Boolean);
        const minSeq = seqs.length ? Math.min.apply(null, seqs) : 0;
        msgList.setCursor(minSeq || null, null, seqs.length >= MSG_PAGE * 2, false);
      }
      if (S.tab === 'files') loadSpaceFiles('');   // 右栏正在看群文件, 切群后跟着刷新
      input.focus();
      // 打开即读: 拉到的最新一条就是已读到的地方(服务端会把它夹到真实最大 seq)
      const maxSeq = S.msgs.reduce(function (n, x) { return Math.max(n, x.seq || 0); }, 0);
      markRead(id, maxSeq);
    }).catch(function (e) {
      thread.innerHTML = '<div class="jz-empty">' + JZ.esc(e.message) + '</div>';
    });
  }

  // wantId 非空 = 拉完列表后**落到这个会话**(点好友开单聊时用: 新会话要先进列表才找得到)。
  // 落点优先级: wantId > 地址栏 ?channel= > 当前正在看的会话 > 列表第一个。
  // 为什么要带"当前会话"这一级: 服务端广播 `channel` 帧(新会话/改名)时前端会重拉列表,
  // 那一帧不知道我在看哪个会话 —— 不带这一级就会被拽回第一个会话。
  function loadChannels(wantId) {
    return JZ.api('/api/channels').then(function (j) {
      S.spaces = j.spaces || [];
      // 会话列表优先用 conversations(群 + 单聊一层); 老服务端没有这个字段就退回 spaces 摊平
      if (Array.isArray(j.conversations)) {
        S.convs = j.conversations;
      } else {
        const flat = [];
        S.spaces.forEach(function (sp) {
          (sp.channels || []).forEach(function (c) { flat.push(c); });
        });
        S.convs = flat;
      }
      renderSide();
      updateTitle();
      const urlWant = new URLSearchParams(location.search).get('channel');
      const keep = (S.channel && channelById(S.channel.id)) ? S.channel.id : '';
      const want = wantId || urlWant || keep;
      const hit = want ? channelById(want) : null;
      const first = S.convs[0] || null;
      if (!hit && !first) return;           // 一个会话都没有: 保持空态
      selectChannel((hit || first).id);
    });
  }

  // 窗口回到前台且正停在群聊: 后台期间攒的未读当场清掉(人已经看到了)
  document.addEventListener('visibilitychange', function () {
    if (document.hidden) return;
    if (location.pathname !== '/chat' || !S.channel) return;
    const ch = channelById(S.channel.id);
    markRead(S.channel.id, ch ? (ch.lastSeq || 0) : 0);
  });

  // 兜底: 手动改地址栏再前进/后退, 或从 bfcache 恢复时, 让视图跟 url 对齐。
  // 正常切群不产生历史项, 所以这里基本不会被触发。
  window.addEventListener('popstate', function () {
    const want = new URLSearchParams(location.search).get('channel');
    if (!want || (S.channel && want === S.channel.id)) return;
    const hit = findChannel(want);
    if (hit) selectChannel(hit.ch.id);
  });

  // ---------------------------------------------------------------- 附图(多模态): 与控制台同款
  // 上限与后端 extractImages 对齐: 8 张 / 单张 8M 字符(data URL)。
  const IMG_MAX = 8;
  const IMG_MAX_CHARS = 8 * 1024 * 1024;
  let PENDING_IMGS = [];      // [{name, dataUrl, w, h, bytes}]

  function fmtBytes(n) {
    if (!n) return '未知大小';
    if (n < 1024) return n + ' B';
    if (n < 1024 * 1024) return (n / 1024).toFixed(1) + ' KB';
    return (n / 1024 / 1024).toFixed(1) + ' MB';
  }

  function renderImgs() {
    renderMedia();      // 图片与媒体共用同一条缩略图带(定义在下面, 函数声明会提升)
  }

  function readImageFile(file) {
    return new Promise(function (resolve, reject) {
      const fr = new FileReader();
      fr.onerror = function () { reject(new Error('读取失败')); };
      fr.onload = function () {
        const dataUrl = String(fr.result || '');
        const probe = new Image();
        const done = function (w, h) {
          resolve({ name: file.name || '粘贴的图片', dataUrl: dataUrl, w: w, h: h, bytes: file.size || 0 });
        };
        probe.onload = function () { done(probe.naturalWidth, probe.naturalHeight); };
        probe.onerror = function () { done(0, 0); };
        probe.src = dataUrl;
      };
      fr.readAsDataURL(file);
    });
  }

  function addImageFiles(files) {
    const picked = Array.prototype.slice.call(files || []).filter(function (f) {
      return f && /^image\//.test(f.type || '');
    });
    if (!picked.length) { JZ.toast('只能加图片文件', 'warn'); return; }
    picked.forEach(function (f) {
      if (PENDING_IMGS.length >= IMG_MAX) { JZ.toast('最多 ' + IMG_MAX + ' 张图', 'warn'); return; }
      readImageFile(f).then(function (im) {
        if (im.dataUrl.length > IMG_MAX_CHARS) {
          JZ.toast('「' + im.name + '」太大（超过 8MB），压缩后再试', 'warn');
          return;
        }
        if (PENDING_IMGS.length >= IMG_MAX) return;
        PENDING_IMGS.push(im);
        renderImgs();
      }).catch(function () { JZ.toast('图片读取失败', 'fail'); });
    });
  }

  // 粘贴的图片**内联进输入框**: 读成 data URL 存进 PENDING_IMGS, 再把 {{img:N}} 插到光标处。
  // (与控制台 app.js::pasteImageInline 同一个做法 —— "这段话配哪张图"在输入时就是明确的。)
  function pasteImageInline(file, done) {
    if (PENDING_IMGS.length >= IMG_MAX) { JZ.toast('最多 ' + IMG_MAX + ' 张图', 'warn'); done(''); return; }
    readImageFile(file).then(function (im) {
      if (im.dataUrl.length > IMG_MAX_CHARS) {
        JZ.toast('「' + im.name + '」太大（超过 8MB），压缩后再试', 'warn');
        done(''); return;
      }
      PENDING_IMGS.push(im);
      done(JZ.insertImgToken(input, PENDING_IMGS.length - 1));
    }).catch(function () { JZ.toast('图片读取失败', 'fail'); done(''); });
  }

  // ---------------------------------------------------------------- 媒体(音频/视频)
  // 与"附图"是**两条不同的路**, 别混:
  //   图片 → data URL 存进消息(images 字段), 直接喂给多模态模型(vision)看图;
  //   音视频 → 太大, 先传到群文件空间, 消息里只带**相对路径**(attachments 字段),
  //            播放时 <audio>/<video> 直接指 /space/<channelId>/<path>,
  //            服务端 /space 那条接口已支持 Range(拖进度条) + 正确的 Content-Type。
  const MEDIA_MAX = 24 * 1024 * 1024;   // 与 /api/space/files/upload 的单次上限对齐
  const MEDIA_COUNT_MAX = 4;            // 与 server 的 kChatMaxAttachments 对齐
  let PENDING_MEDIA = [];               // [{kind, path, name, size, mime, dur}] (已上传)

  // 从 <input type=file> 的 File 猜 kind; 认不出返回 ''(不是媒体)
  function mediaKindOf(file) {
    const t = (file && file.type) || '';
    if (/^audio\//.test(t)) return 'audio';
    if (/^video\//.test(t)) return 'video';
    // 有些系统对 .m4a/.opus 给不出 type, 退回看后缀
    const n = ((file && file.name) || '').toLowerCase();
    if (/\.(mp3|m4a|aac|wav|ogg|oga|opus|flac)$/.test(n)) return 'audio';
    if (/\.(mp4|m4v|webm|ogv|mov|mkv)$/.test(n)) return 'video';
    return '';
  }

  // 非音视频/图片的文件归哪一类: 常见办公文档 -> 'doc', 其余 -> 'other'
  const DOC_EXT_RE = /\.(docx?|xlsx?|pptx?|csv|tsv|txt|md|markdown|pdf|rtf|od[tsp]|epub|xml|json|ya?ml|log|ini|conf|cfg)$/i;
  function fileKindOf(file) {
    const n = String((file && file.name) || '');
    return DOC_EXT_RE.test(n) ? 'doc' : 'other';
  }

  function renderMedia() {
    const box = $('imgList');
    if (!box) return;
    // 与图片共用同一条缩略图带: 先图后附件, 都是"待发送的附件"
    if (!PENDING_IMGS.length && !PENDING_MEDIA.length) {
      box.innerHTML = '';
      box.classList.add('hidden');
      return;
    }
    box.classList.remove('hidden');
    const imgs = PENDING_IMGS.map(function (im, i) {
      return '<div class="cs-img">' +
        '<img class="cs-img__mx" src="' + JZ.esc(im.dataUrl) + '" alt="">' +
        '<button class="cs-img__x" type="button" data-del="' + i + '" title="移除">×</button>' +
        '<div class="cs-img__tip">' + JZ.esc(im.name) + '<br>' + (im.w || '?') + '×' +
        (im.h || '?') + ' · ' + fmtBytes(im.bytes) + '</div>' +
        '</div>';
    }).join('');
    const medias = PENDING_MEDIA.map(function (m, i) {
      const meta = JZ.kindMeta ? JZ.kindMeta(m.kind) : { ico: '📦', name: '文件' };
      return '<div class="cs-img cs-media">' +
        '<div class="cs-media__ic">' + meta.ico + '</div>' +
        '<button class="cs-img__x" type="button" data-delm="' + i + '" title="移除">×</button>' +
        '<div class="cs-img__tip">' + JZ.esc(m.name) + '<br>' +
        meta.name +
        (m.dur ? ' · ' + fmtDur(m.dur) : '') +
        ' · ' + fmtBytes(m.size) + '</div>' +
        '</div>';
    }).join('');
    box.innerHTML = imgs + medias;
  }

  function fmtDur(sec) {
    sec = Math.max(0, Math.round(sec || 0));
    const h = Math.floor(sec / 3600);
    const m = Math.floor((sec % 3600) / 60);
    const s = sec % 60;
    const mm = (h ? String(m).padStart(2, '0') : String(m));
    return (h ? h + ':' : '') + mm + ':' + String(s).padStart(2, '0');
  }

  // 读时长(秒): 元数据一到就 resolve, 拿不到就 0 —— 只是给界面显示, 不阻塞发送。
  function probeDuration(file, kind) {
    return new Promise(function (resolve) {
      let url = '';
      try { url = URL.createObjectURL(file); } catch (e) { resolve(0); return; }
      const el = document.createElement(kind === 'audio' ? 'audio' : 'video');
      let done = false;
      const finish = function (d) {
        if (done) return;
        done = true;
        try { URL.revokeObjectURL(url); } catch (e) {}
        resolve(isFinite(d) && d > 0 ? d : 0);
      };
      el.preload = 'metadata';
      el.onloadedmetadata = function () { finish(el.duration); };
      el.onerror = function () { finish(0); };
      // 兜底: 5s 还读不出来就别等它了
      setTimeout(function () { finish(0); }, 5000);
      el.src = url;
    });
  }

  // 媒体文件 -> 上传群空间 -> 记进 PENDING_MEDIA(只有路径, 不带字节)
  function addMediaFiles(files) {
    if (!S.channel) { JZ.toast('先选择一个群', 'warn'); return; }
    const all = Array.prototype.slice.call(files || []).filter(Boolean);
    const picked = all.filter(function (f) { return !!mediaKindOf(f); });
    if (!picked.length) { JZ.toast('只能加音频或视频文件', 'warn'); return; }
    const cid = S.channel.id;
    const dir = S.fileDir || '';
    const tipEl = $('composerTip');
    picked.forEach(function (f) {
      if (PENDING_MEDIA.length >= MEDIA_COUNT_MAX) {
        JZ.toast('最多 ' + MEDIA_COUNT_MAX + ' 个附件', 'warn');
        return;
      }
      if (f.size > MEDIA_MAX) {
        JZ.toast('「' + f.name + '」超过 24MB，传不了', 'warn');
        return;
      }
      const kind = mediaKindOf(f);
      // 文件名: 保留原名(后缀决定服务端按什么 MIME 回), 前面加时间去撞不会同名的前缀
      const stamp = new Date().toISOString().replace(/[-:T.Z]/g, '').slice(0, 14);
      const safeName = (function (n) {
        // 去掉路径分隔符等危险字符(server 侧 validEntryName 也会再挡一次)
        return String(n || 'clip').replace(/[\\/:*?"<>|]/g, '_');
      })(f.name || (kind === 'audio' ? 'audio' : 'video'));
      const storageName = stamp + '-' + safeName;

      if (tipEl) tipEl.textContent = '上传中：' + f.name;
      Promise.all([
        readFileBase64(f),
        probeDuration(f, kind)
      ]).then(function (out) {
        return JZ.api('/api/space/files/upload', {
          method: 'POST',
          body: { channelId: cid, dir: dir, name: storageName, data: out[0] }
        }).then(function (j) {
          const rel = (j && j.path) || (dir ? dir + '/' + storageName : storageName);
          PENDING_MEDIA.push({
            kind: kind,
            path: rel,
            name: f.name || storageName,
            size: (j && j.size) || f.size || 0,
            mime: f.type || '',
            dur: out[1] || 0
          });
          renderMedia();
        });
      }).then(function () {
        if (tipEl && tipEl.textContent.indexOf('上传中') === 0) tipEl.textContent = '';
      }).catch(function (e) {
        JZ.toast('「' + f.name + '」上传失败: ' + e.message, 'fail');
        if (tipEl && tipEl.textContent.indexOf('上传中') === 0) tipEl.textContent = '';
      });
    });
  }

  // 文档 / 其他类附件(doc/csv/xlsx/zip/没后缀的…): 与音视频同一条路 —— 上传群空间,
  // 消息里只带相对路径 + kind:'doc'|'other'。服务端按 kind 校验/渲染(文档给下载链接)。
  function addOtherFiles(files) {
    if (!S.channel) { JZ.toast('先选择一个群', 'warn'); return; }
    const all = Array.prototype.slice.call(files || []).filter(Boolean);
    if (!all.length) return;
    const cid = S.channel.id;
    const dir = S.fileDir || '';
    const tipEl = $('composerTip');
    all.forEach(function (f) {
      if (PENDING_MEDIA.length >= MEDIA_COUNT_MAX) {
        JZ.toast('最多 ' + MEDIA_COUNT_MAX + ' 个附件', 'warn');
        return;
      }
      if (f.size > MEDIA_MAX) {
        JZ.toast('「' + f.name + '」超过 24MB，传不了', 'warn');
        return;
      }
      const kind = fileKindOf(f);
      const stamp = new Date().toISOString().replace(/[-:T.Z]/g, '').slice(0, 14);
      const safeName = String(f.name || 'file').replace(/[\\/:*?"<>|]/g, '_');
      const storageName = stamp + '-' + safeName;

      if (tipEl) tipEl.textContent = '上传中：' + f.name;
      readFileBase64(f).then(function (b64) {
        return JZ.api('/api/space/files/upload', {
          method: 'POST',
          body: { channelId: cid, dir: dir, name: storageName, data: b64 }
        }).then(function (j) {
          const rel = (j && j.path) || (dir ? dir + '/' + storageName : storageName);
          PENDING_MEDIA.push({
            kind: kind,
            path: rel,
            name: f.name || storageName,
            size: (j && j.size) || f.size || 0,
            mime: f.type || '',
            dur: 0
          });
          renderMedia();
        });
      }).then(function () {
        if (tipEl && tipEl.textContent.indexOf('上传中') === 0) tipEl.textContent = '';
      }).catch(function (e) {
        JZ.toast('「' + f.name + '」上传失败: ' + e.message, 'fail');
        if (tipEl && tipEl.textContent.indexOf('上传中') === 0) tipEl.textContent = '';
      });
    });
  }

  // ---------------------------------------------------------------- 发送
  function collectMentions(text) {
    const out = [];
    S.members.forEach(function (m) {
      if (text.indexOf('@' + m.name) >= 0) {
        out.push({ kind: m.kind, id: m.userId, name: m.name });
      }
    });
    return out;
  }

  // ---------------------------------------------------------------- 命令(/xxx)
  // 输入框里打 `/` 弹命令列表。目前只有 /stop: `@bot /stop` = 对这个 bot 做语义打断
  // (server mode=steer: cli 立刻 abortRun 停掉在途 LLM/工具 + 禁工具, 再跑一个收尾轮让 bot
  //  说明进度; 不取消任务、已做的工作不丢)。
  // 命令消息**不发到群里**当普通消息, 也不派活 —— 拦截在 send() 最前面。
  const SLASH_CMDS = [
    { cmd: '/stop', desc: '让 @ 的 bot 立刻停下（已做的工作保留，它会说明进度）' }
  ];

  function tip(msg) {
    const el = $('composerTip');
    el.textContent = msg;
    setTimeout(function () { if (el.textContent === msg) el.textContent = ''; }, 4000);
  }

  // 按空白切词找命令: `@bot /stop` / `/stop` 都认, 但不认 URL 里的 /
  function parseCommand(text) {
    const m = /(^|\s)(\/[a-z]+)(?=\s|$)/i.exec(text);
    if (!m) return null;
    const name = m[2].toLowerCase();
    const known = SLASH_CMDS.some(function (c) { return c.cmd === name; });
    // 目标 bot: 消息里第一个被 @ 的 bot
    const bot = collectMentions(text).filter(function (x) { return x.kind === 'bot'; })[0] || null;
    return { name: name, known: known, bot: bot };
  }

  function runCommand(cmd) {
    if (!cmd.known) { tip('没有这个命令：' + cmd.name); return; }
    if (!cmd.bot) { tip('先用 @ 指定要打断的 bot，再输入 ' + cmd.name); return; }
    if (cmd.name === '/stop') {
      JZ.api('/api/chat/bots/interrupt', {
        method: 'POST',
        body: { channelId: S.channel.id, userId: cmd.bot.id, mode: 'steer' }
      }).then(function () {
        input.value = '';
        autoGrow();
        closeSlash();
        JZ.toast('已停止「' + cmd.bot.name + '」，它正在说明进度', 'ok');
      }).catch(function (e) {
        tip('打断失败: ' + e.message);
      });
    }
  }

  function send() {
    // 正文里的 {{img:N}} -> 按出现顺序收集 dataUrl, 占位符换成 [图N](给模型/其他成员看的编号)。
    const split = JZ.splitImgTokens(input.value.trim(), PENDING_IMGS);
    const text = split.text;
    const imgs = split.images;
    // 媒体附件: 只带路径 + 元信息(文件早在选中的那一刻就传到群空间了,
    // 服务端会核对"路径在本群空间内确实存在")。
    const atts = PENDING_MEDIA.map(function (m) {
      return { kind: m.kind, path: m.path, name: m.name, mime: m.mime, dur: m.dur || 0 };
    });
    if ((!text && !imgs.length && !atts.length) || !S.channel) return;
    // 只拦**已知**命令; 不认识的 /xxx 照常当普通消息发出去(别把正常内容吞了)
    const cmd = parseCommand(text);
    if (cmd && cmd.known) { runCommand(cmd); return; }
    const mentions = collectMentions(text);
    input.value = '';
    autoGrow();
    closeMention();
    PENDING_IMGS = [];
    PENDING_MEDIA = [];
    renderMedia();
    S.atBottom = true;

    JZ.api('/api/messages', {
      method: 'POST',
      body: {
        channelId: S.channel.id, text: text, mentions: mentions, images: imgs,
        attachments: atts, clientId: String(Date.now())
      }
    }).then(function (j) {
      if (j.message) appendMsg(j.message);
      // 「已派活给『x』」由服务端派活成功后推 chat_system(和「…所属的 cli 不在线」同处显示),
      // 这样离线/额度/提交失败各自是一条留痕消息, 不再靠输入框上方那个 4 秒就消失的 tip。
      // 这里只剩"@自己"这种纯本地的提醒。
      const selfMention = mentions.some(function (m) {
        return m.kind === 'user' && S.me && m.id === S.me.id;
      });
      if (selfMention) {
        $('composerTip').textContent = '提到了你自己（不会派活）';
        setTimeout(function () { $('composerTip').textContent = ''; }, 4000);
      }
    }).catch(function (e) {
      JZ.toast('发送失败: ' + e.message, 'fail');
      // 放回输入框: 正文是**已还原过占位符**的(text 里是 [图N]), 而 PENDING_IMGS 也只剩
      // 被引用过的那几张 —— 下标正好对得上, 所以这里把 [图N] 换回 {{img:N-1}} 即可复原。
      input.value = text.replace(/\[图(\d+)\]/g, function (all, k) {
        return '{{img:' + (Number(k) - 1) + '}}';
      });
      autoGrow();
      // 附件也放回去: 媒体已经传到群空间了(重发时不用再传一次), 图片则还在内存里
      PENDING_IMGS = imgs.map(function (d) { return { name: '图片', dataUrl: d, w: 0, h: 0, bytes: 0 }; });
      PENDING_MEDIA = atts;
      renderMedia();
    });
  }

  // ---------------------------------------------------------------- @ 提及
  function currentMentionQuery() {
    const pos = input.selectionStart;
    const before = input.value.slice(0, pos);
    const at = before.lastIndexOf('@');
    if (at < 0) return null;
    const seg = before.slice(at + 1);
    if (/[\s@]/.test(seg)) return null;
    return { start: at, query: seg };
  }

  function closeMention() {
    S.mention.open = false;
    mentionPop.hidden = true;
    mentionPop.innerHTML = '';
  }

  function renderMention(q) {
    // @ 自己没意义(不会派活, 也不会提醒别人), 弹窗里直接排除自己
    const items = S.members.filter(function (m) {
      if (isMe(m)) return false;
      return !q || m.name.toLowerCase().indexOf(q.toLowerCase()) >= 0;
    }).slice(0, 12);
    if (!items.length) { closeMention(); return; }
    S.mention.open = true;
    S.mention.items = items;
    if (S.mention.sel >= items.length) S.mention.sel = 0;
    mentionPop.hidden = false;
    mentionPop.innerHTML = items.map(function (m, i) {
      return '<div class="mention-item' + (m.kind === 'bot' ? ' bot' : '') +
        (i === S.mention.sel ? ' is-sel' : '') + '" data-i="' + i + '">' +
        '<span class="name">' + JZ.esc(m.name) + '</span>' +
        '<span class="kind">' + (m.kind === 'bot' ? 'BOT' : '成员') + '</span></div>';
    }).join('');
    Array.prototype.forEach.call(mentionPop.children, function (el) {
      el.addEventListener('mousedown', function (e) {
        e.preventDefault();
        pickMention(+el.dataset.i);
      });
    });
  }

  function pickMention(i) {
    const m = S.mention.items[i];
    if (!m) return;
    const pos = input.selectionStart;
    const before = input.value.slice(0, pos);
    const at = before.lastIndexOf('@');
    const after = input.value.slice(pos);
    input.value = input.value.slice(0, at) + '@' + m.name + ' ' + after;
    const np = at + m.name.length + 2;
    input.setSelectionRange(np, np);
    closeMention();
    autoGrow();
    input.focus();
  }

  // ---------------------------------------------------------------- 命令弹窗
  // 与 @ 弹窗同构, 但前缀不同(@ /), 两者不会同时开。命令表见上面的 SLASH_CMDS。
  function currentSlashQuery() {
    const pos = input.selectionStart;
    const before = input.value.slice(0, pos);
    const m = /(^|\s)\/([a-z]*)$/i.exec(before);
    if (!m) return null;
    return { start: before.length - m[2].length - 1, query: m[2].toLowerCase() };
  }

  function closeSlash() {
    S.slash.open = false;
    slashPop.hidden = true;
    slashPop.innerHTML = '';
  }

  function renderSlash(q) {
    const items = SLASH_CMDS.filter(function (c) {
      return !q || c.cmd.toLowerCase().indexOf('/' + q) === 0;
    });
    if (!items.length) { closeSlash(); return; }
    S.slash.open = true;
    S.slash.items = items;
    if (S.slash.sel >= items.length) S.slash.sel = 0;
    slashPop.hidden = false;
    slashPop.innerHTML = items.map(function (c, i) {
      return '<div class="slash-item' + (i === S.slash.sel ? ' is-sel' : '') + '" data-i="' + i + '">' +
        '<span class="cmd">' + JZ.esc(c.cmd) + '</span>' +
        '<span class="desc">' + JZ.esc(c.desc) + '</span></div>';
    }).join('');
    Array.prototype.forEach.call(slashPop.children, function (el) {
      el.addEventListener('mousedown', function (e) {
        e.preventDefault();
        pickSlash(+el.dataset.i);
      });
    });
  }

  function pickSlash(i) {
    const c = S.slash.items[i];
    if (!c) return;
    const pos = input.selectionStart;
    const before = input.value.slice(0, pos);
    const m = /(^|\s)\/([a-z]*)$/i.exec(before);
    const at = m ? before.length - m[2].length - 1 : pos;
    const head = input.value.slice(0, at);
    const after = input.value.slice(pos);
    // `@bot/stop` 这种黏连要补个空格: 命令按空白切词, 黏在 @ 后面就认不出来
    const pad = (head && !/\s$/.test(head)) ? ' ' : '';
    const ins = pad + c.cmd + ' ';
    input.value = head + ins + after;
    const np = head.length + ins.length;
    input.setSelectionRange(np, np);
    closeSlash();
    autoGrow();
    input.focus();
  }

  function autoGrow() {
    if (COMPOSER) COMPOSER.grow();
  }

  // ---------------------------------------------------------------- SSE
  function openStream() {
    if (S.es) S.es.close();
    const es = new EventSource('/api/events');
    S.es = es;

    es.addEventListener('chat', function (e) {
      let m;
      try { m = JSON.parse(e.data); } catch (_) { return; }
      const mine = !!(S.me && m.userId === S.me.id);
      // 别的群: 只更新侧栏(未读红点 / @ 提示 / 排序), 不往当前上下文里塞
      if (!S.channel || m.channelId !== S.channel.id) {
        if (!noteMessage(m)) return;                  // 不在列表里(新群?)先不管, 下次拉列表会带出来
        if (!mine) {
          const ch = channelById(m.channelId);
          if (ch) {
            ch.unread = (ch.unread || 0) + 1;
            if (mentionsMe(m)) ch.unreadMentions = (ch.unreadMentions || 0) + 1;
          }
        }
        renderSide();
        updateTitle();
        return;
      }
      // 当前群: 窗口在前台 = 当场标已读; 在后台就先记成未读(回到前台再清)
      appendMsg(m);
      if (document.hidden && !mine) {
        const ch = channelById(m.channelId);
        if (ch) {
          ch.unread = (ch.unread || 0) + 1;
          if (mentionsMe(m)) ch.unreadMentions = (ch.unreadMentions || 0) + 1;
        }
        renderSide();
      } else {
        markRead(m.channelId, m.seq);
      }
    });

    es.addEventListener('chat_delete', function (e) {
      let v;
      try { v = JSON.parse(e.data); } catch (_) { return; }
      // 只摘掉这一条, 别为了一次删除把所有预览卡片重载一遍。
      // 走 lazyList.remove 连带它的 Map/items 一起清, 否则之后 append 同 id 会被误判重复。
      if (msgList) msgList.remove(v.id);
      else {
        S.msgs = S.msgs.filter(function (m) { return m.id !== v.id; });
        Array.prototype.slice.call(thread.children).forEach(function (el) {
          if (el.getAttribute('data-id') === String(v.id)) thread.removeChild(el);
        });
      }
    });

    es.addEventListener('chat_system', function (e) {
      let v;
      try { v = JSON.parse(e.data); } catch (_) { return; }
      if (!S.channel || v.channelId !== S.channel.id) return;
      appendMsg({
        id: 'sys-' + Date.now() + '-' + Math.random(),
        channelId: v.channelId, kind: 'system', text: v.text, createdAt: Date.now()
      });
    });

    // bot 状态(在线/忙/失败): 服务端在派活、收尾、cli 上下线、失败恢复时推一份该空间的全量状态,
    // 前端整体替换 —— 这是权威来源。
    es.addEventListener('chat_bot_state', function (e) {
      let v;
      try { v = JSON.parse(e.data); } catch (_) { return; }
      if (!S.channel || v.spaceId !== S.channel.spaceId) return;
      S.botState = {};
      (v.bots || []).forEach(function (b) {
        if (b && b.userId) S.botState[b.userId] = b;
      });
      renderMembers();
    });

    // 人的在线状态(有没有页面常连): 有人打开/关闭页面时服务端推一份该会话成员的在线表,
    // 整体替换。**两种帧都收**: 群聊带 spaceId(按空间切片), 单聊带 channelId(单聊没有
    // space, 服务端按 channel_members 推只含两端的表) —— 只认其中一种的话, 单聊里对端
    // 那个在线圆点就永远不会实时变(群聊帧进不来, 单聊帧被当成别的会话丢掉)。
    es.addEventListener('chat_user_state', function (e) {
      let v;
      try { v = JSON.parse(e.data); } catch (_) { return; }
      if (!S.channel) return;
      const mine = v.channelId ? (v.channelId === S.channel.id)
                               : (v.spaceId === S.channel.spaceId);
      if (!mine) return;
      S.userState = {};
      (v.users || []).forEach(function (u) {
        if (u && u.userId) S.userState[u.userId] = u;
      });
      renderMembers();
      // 侧栏那两处也吃同一份在线态: 联系人行的绿点 + 单聊行的头像在线点
      // (它们的数据来自 /api/contacts 与 /api/channels 的快照, 不跟着推就一直是旧的)。
      let touched = false;
      (S.contacts || []).forEach(function (c) {
        const st = S.userState[c.id];
        if (st) { c.online = !!st.online; touched = true; }
      });
      allConversations().forEach(function (ch) {
        if (!isDm(ch) || !ch.peer) return;
        const st = S.userState[ch.peer.userId];
        if (st) { ch.peer.online = !!st.online; touched = true; }
      });
      if (touched) renderSide();
    });

    // 兜底: typing 心跳(干活期间每 2~3s 一次)本身也证明"它正在干活"。
    // 推送漏帧/晚到时先用它点亮忙碌态, 真正的全量状态一到就被覆盖。
    es.addEventListener('chat_typing', function (e) {
      let v;
      try { v = JSON.parse(e.data); } catch (_) { return; }
      if (!S.channel || v.channelId !== S.channel.id || !v.userId) return;
      const cur = S.botState[v.userId];
      if (cur && cur.busy === !!v.on) return;      // 当前认知已经一致, 不重画
      S.botState[v.userId] = Object.assign({}, cur || {}, { busy: !!v.on });
      renderMembers();
    });

    es.addEventListener('channel', function () { loadChannels(); });

    // 群被管理员解散: 侧栏重拉(会自动切到别的群); 如果本来就停在这个群、且没有别的群可切,
    // 主区退回空态(否则继续发消息只会 403/404)。
    es.addEventListener('chat_deleted', function (e) {
      let v = {};
      try { v = JSON.parse(e.data || '{}'); } catch (_) { /* 忽略 */ }
      const wasCur = !!(S.channel && S.channel.id === v.channelId);
      loadChannels().then(function () {
        if (!wasCur || !S.channel || S.channel.id !== v.channelId) return;
        S.channel = null;
        S.msgs = [];
        S.botState = {};
        S.userState = {};
        if (msgList) msgList.setItems([]);          // 清掉 lazyList 的索引和旧 DOM
        thread.innerHTML = '<div class="jz-empty">这个群已被解散</div>';
        $('channelName').textContent = '群聊';
        $('channelSub').textContent = '';
        renderMembers();
        renderSide();
      });
    });

    // 单会话: 账号在别处登录/改密后, 服务端会主动把这条长连踢掉并推这一帧。
    // 交给公共遮罩(说明原因 + 用户点「重新登录」再去登录页), 不要静默跳走。
    es.addEventListener('session_revoked', function (e) {
      try { es.close(); } catch (_) { /* 忽略 */ }
      let reason = '';
      try { reason = (JSON.parse(e.data || '{}').reason) || ''; } catch (_) { /* 忽略 */ }
      if (window.JZ) JZ.sessionKicked(reason); else location.replace('/login');
    });

    es.onerror = function () {
      // EventSource 自带重连; 这里只在断的时候提示一下
      if (es.readyState === EventSource.CLOSED) {
        setTimeout(openStream, 3000);
      }
    };
  }

  // ---------------------------------------------------------------- 事件绑定
  // @ / 命令弹窗的按键先过这一层; 返回 true = 已消费, 其余(回车发送)交给公共输入框控件。
  function inputKeys(e) {
    if (e.key === 'Enter' && (e.ctrlKey || e.metaKey)) {
      e.preventDefault();
      const start = input.selectionStart;
      const end = input.selectionEnd;
      input.value = input.value.slice(0, start) + '\n' + input.value.slice(end);
      input.setSelectionRange(start + 1, start + 1);
      input.dispatchEvent(new Event('input', { bubbles: true }));
      return true;
    }
    if (S.slash.open) {
      if (e.key === 'ArrowDown') {
        e.preventDefault();
        S.slash.sel = (S.slash.sel + 1) % S.slash.items.length;
        renderSlash('');
        return true;
      }
      if (e.key === 'ArrowUp') {
        e.preventDefault();
        S.slash.sel = (S.slash.sel - 1 + S.slash.items.length) % S.slash.items.length;
        renderSlash('');
        return true;
      }
      if (e.key === 'Tab') {
        e.preventDefault();
        pickSlash(S.slash.sel);
        return true;
      }
      if (e.key === 'Enter' && !e.shiftKey) {
        // 已经打完整命令(`/stop`)就直接发出去, 不再要求按两次回车去"补全";
        // 只打了 `/st` 这种半截才走补全。
        const sq = currentSlashQuery();
        const exact = sq && S.slash.items.some(function (c) { return c.cmd === '/' + sq.query; });
        if (!exact) {
          e.preventDefault();
          pickSlash(S.slash.sel);
          return true;
        }
        closeSlash();   // 落到公共控件的发送逻辑
      }
      if (e.key === 'Escape') { closeSlash(); return true; }
    }
    if (S.mention.open) {
      if (e.key === 'ArrowDown') {
        e.preventDefault();
        S.mention.sel = (S.mention.sel + 1) % S.mention.items.length;
        renderMention('');
        return true;
      }
      if (e.key === 'ArrowUp') {
        e.preventDefault();
        S.mention.sel = (S.mention.sel - 1 + S.mention.items.length) % S.mention.items.length;
        renderMention('');
        return true;
      }
      if (e.key === 'Enter' || e.key === 'Tab') {
        e.preventDefault();
        pickMention(S.mention.sel);
        return true;
      }
      if (e.key === 'Escape') { closeMention(); return true; }
    }
    return false;
  }

  // 与控制台同一个控件: Enter 发送 / Ctrl+Enter 换行 / 输入法组字不误发。
  // 「上传文件」= 一个按钮 + 类型下拉(图片/音频/视频/文档/其他), DOM 由 JZ.fileMenuHtml() 建。
  const upPick = $('upPick');
  if (upPick) upPick.innerHTML = JZ.fileMenuHtml();
  COMPOSER = JZ.composer({
    root: $('composer'), input: input, send: $('btnSend'),
    file: $('fUp'), imgList: $('imgList'),
    placeholder: '输入消息，@ 可提及成员或 bot…（Enter 发送 / Ctrl+Enter 换行）',
    onSend: send,
    onKey: inputKeys,
    onInput: function () {
      // 命令弹窗优先: 光标前是 `/xxx`(行首或空白后) 就只弹命令, 不弹 @
      const sq = currentSlashQuery();
      if (sq) { renderSlash(sq.query); closeMention(); return; }
      closeSlash();
      const q = currentMentionQuery();
      if (q) renderMention(q.query);
      else closeMention();
    },
    onFiles: function (files) {
      // 下拉选的 / 粘贴的 / 拖进来的都汇到这里 —— 按 MIME 分流:
      //   图片 → data URL(喂多模态模型看图)
      //   音频/视频 → 先上传群空间, 消息里只带相对路径
      //   文档 / 其他 → 同样上传群空间, kind 记成 doc / other
      const all = Array.prototype.slice.call(files || []);
      const imgs = all.filter(function (f) { return f && /^image\//.test(f.type || ''); });
      const medias = all.filter(function (f) { return f && !!mediaKindOf(f); });
      const rest = all.filter(function (f) {
        return f && !/^image\//.test(f.type || '') && !mediaKindOf(f);
      });
      if (imgs.length) addImageFiles(imgs);
      if (medias.length) addMediaFiles(medias);
      if (rest.length) addOtherFiles(rest);
      if (!imgs.length && !medias.length && !rest.length) JZ.toast('没有收到文件', 'warn');
    },
    // 粘贴的图片内联到光标处(不进上方缩略图条) —— 见 pasteImageInline
    onPasteImg: function (file, done) { pasteImageInline(file, done); },
    onDelImg: function (i) { PENDING_IMGS.splice(i, 1); renderImgs(); }
  });

  // 附件缩略块上的 × 走同一条 imgList 代理(和图片的 data-del 分开: data-delm)
  (function () {
    const box = $('imgList');
    if (box) {
      box.addEventListener('click', function (e) {
        const b = e.target.closest ? e.target.closest('[data-delm]') : null;
        if (!b) return;
        PENDING_MEDIA.splice(Number(b.dataset.delm), 1);
        renderMedia();
      });
    }
  })();

  thread.addEventListener('scroll', function () {
    S.atBottom = (thread.scrollHeight - thread.scrollTop - thread.clientHeight) < 120;
    // 上滑到顶自动翻更早的页(lazyList 内部有 hasMore/loading 闸, 不会重复请求)
    if (msgList && thread.scrollTop < 120) msgList.loadPrev();
  });

  thread.addEventListener('click', function (e) {
    const id = e.target.getAttribute && e.target.getAttribute('data-del');
    if (!id) return;
    if (!confirm('删除这条消息?')) return;
    JZ.api('/api/messages/delete', {
      method: 'POST',
      body: { id: id, channelId: S.channel ? S.channel.id : '' }
    })
      .catch(function (err) { JZ.toast('删除失败: ' + err.message, 'fail'); });
  });

  // 右栏切换只走右栏 tab 头(顶栏按钮已删), tab 与顶栏按钮同一套 setPane
  Array.prototype.forEach.call(VIEW.querySelectorAll('.side-tab'), function (b) {
    b.addEventListener('click', function () { setPane(b.dataset.tab); });
  });

  // 群文件头部图标组(外观与顺序都和控制台侧栏标题栏一致):
  // 新建文件 / 新建文件夹 / 刷新 / 折叠全部。上传先不放按钮(以后聊天里发文件自动进群文件)。
  $('btnFsNewFile').innerHTML = JZ.icon('newFile');
  $('btnFsNewDir').innerHTML = JZ.icon('newDir');
  $('btnFsRefresh').innerHTML = JZ.icon('refresh');
  $('btnFsCollapse').innerHTML = JZ.icon('collapse');

  function newEntry(kind) {                  // kind: 'file' | 'dir'
    if (!S.channel) { JZ.toast('先选择一个群', 'warn'); return; }
    askName(kind === 'dir' ? '新建文件夹' : '新建文件', '').then(function (name) {
      if (!name) return;                     // 取消
      const dir = S.fileDir || '';           // 建在当前目录
      // 同名先在本地挡一下(server 对同名文件是覆盖写, 不该静默清空别人的文件)
      const dup = (S.files.dirs || []).some(function (d) { return d.name === name; }) ||
        (S.files.files || []).some(function (f) { return f.name === name; });
      if (dup) { JZ.toast('同名已存在: ' + name, 'warn'); return; }
      if (kind === 'dir') {
        JZ.api('/api/space/files/mkdir', {
          method: 'POST', body: { channelId: S.channel.id, dir: dir, name: name }
        }).then(function () {
          JZ.toast('已新建文件夹「' + name + '」', 'ok');
          loadSpaceFiles(dir);               // 用建之前那一级刷新
        }).catch(function (e) { JZ.toast('新建失败: ' + e.message, 'fail'); });
        return;
      }
      // 新文件 = 0 字节: server 没有单独的"建空文件"接口, 走 upload 传空 data
      JZ.api('/api/space/files/upload', {
        method: 'POST', body: { channelId: S.channel.id, dir: dir, name: name, data: '' }
      }).then(function () {
        JZ.toast('已新建文件「' + name + '」', 'ok');
        loadSpaceFiles(dir);
      }).catch(function (e) { JZ.toast('新建失败: ' + e.message, 'fail'); });
    });
  }

  $('btnFsNewFile').addEventListener('click', function () { newEntry('file'); });
  $('btnFsNewDir').addEventListener('click', function () { newEntry('dir'); });
  $('btnFsRefresh').addEventListener('click', function () {
    if (!S.channel) { JZ.toast('先选择一个群', 'warn'); return; }
    loadSpaceFiles(S.fileDir || '');
  });
  $('btnFilesFold').addEventListener('click', function () { setMembersFolded(true); });
  // 折叠全部: 群文件是"进入式"层层下钻(没有树形展开态), 所以这里等价于回到根目录
  $('btnFsCollapse').addEventListener('click', function () {
    if (!S.channel) { JZ.toast('先选择一个群', 'warn'); return; }
    if (!S.fileDir) return;                    // 已经在根目录
    loadSpaceFiles('');
  });

  // 📎「上传到群文件」那条老路并进上传下拉了(见上面的 JZ.composer + fileMenuHtml),
  // 这里只剩 uploadFiles() —— 它没有别的调用点了, 留着不影响, 也方便以后再加个入口。

  $('fileList').addEventListener('click', function (e) {
    const row = e.target.closest('.fs-row');
    if (!row) return;
    const op = e.target.closest('[data-op]');
    const path = row.dataset.dir || row.dataset.file || '';
    if (op) {
      e.stopPropagation();
      if (op.dataset.op === 'rename') {
        const nm = row.querySelector('.fs-row__name');
        renameEntry(path, nm ? nm.textContent : '');
      } else {
        deleteEntry(path);
      }
      return;
    }
    if (row.dataset.dir) loadSpaceFiles(row.dataset.dir);
    else if (S.channel && path) window.open(spaceUrl(path), '_blank', 'noopener');
  });
  // 行是 div[role=button](里面还要放改名/删除, 不能塞进 <button>), 键盘也得能进
  $('fileList').addEventListener('keydown', function (e) {
    if (e.key !== 'Enter' && e.key !== ' ') return;
    if (e.target.closest('[data-op]')) return;    // 焦点在行内小按钮上, 让按钮自己处理
    const row = e.target.closest('.fs-row');
    if (!row) return;
    e.preventDefault();
    row.click();
  });

  $('fileCrumb').addEventListener('click', function (e) {
    const a = e.target.closest('[data-dir]');
    if (a) loadSpaceFiles(a.dataset.dir || '');
  });

  // ---------------------------------------------------------------- 三栏列宽可拖
  // 宽度写 #layout 上的 CSS 变量(--chat-side-w / --chat-members-w), 松手存 localStorage,
  // 双击分隔条回默认。窄屏(<1080px)两根条都 display:none, 右栏改成抽屉。
  (function initSplitters() {
    const layout = $('layout');
    if (!layout) return;
    JZ.splitter({
      bar: $('spSide'), host: layout, cssVar: '--chat-side-w', target: $('side'),
      min: 180, max: 420, key: 'jz.chat.sidew'
    });
    JZ.splitter({
      bar: $('spMembers'), host: layout, cssVar: '--chat-members-w', target: $('members'),
      side: 'right', min: 220, max: 520, key: 'jz.chat.membersw'
    });
  })();

  // ---------------------------------------------------------------- 通用弹窗(恢复消息等)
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

  // ---------------------------------------------------------------- 手机: 群聊列表抽屉
  // ≤720px 时 #side 是抽屉(见 chat.css 的窄屏段); 桌面是常驻左栏, 下面这套不生效。
  // loadChannels 会自动选中第一个群, 所以默认收起: 打开就是消息区, 点 ☰ 才看群列表。
  function isNarrow() { return window.matchMedia('(max-width: 720px)').matches; }

  function setSideOpen(on) {
    const lay = $('layout');
    if (!lay) return;
    lay.classList.toggle('is-side', !!on);
    if (on) {
      const m = $('members');
      if (m) m.classList.remove('is-open');    // 两侧抽屉不同时开
    }
  }

  (function initSideDrawer() {
    const btn = $('btnSpaces'), scrim = $('spScrim'), lay = $('layout');
    if (!btn || !scrim || !lay) return;
    btn.addEventListener('click', function () {
      setSideOpen(!lay.classList.contains('is-side'));
    });
    scrim.addEventListener('click', function () { setSideOpen(false); });
    // 拖宽到桌面宽度时清掉抽屉态(桌面用不着遮罩, 免得残留挡住点击)。
    // 老 WebView 的 MediaQueryList 只有 addListener, 没有 addEventListener。
    const mq = window.matchMedia('(max-width: 720px)');
    const onWide = function (e) { if (!e.matches) setSideOpen(false); };
    if (mq.addEventListener) mq.addEventListener('change', onWide);
    else if (mq.addListener) mq.addListener(onWide);
  })();

  // ---------------------------------------------------------------- 启动
  JZ.api('/api/auth/me').then(function (me) {
    S.me = me;
    return loadChannels().then(loadContacts);      // 联系人区与侧栏一起出来
  }).then(function () {
    openStream();
  }).catch(function (e) {
    thread.innerHTML = '<div class="jz-empty">' + JZ.esc(e.message) + '</div>';
  });


})();
