// 群聊页
//
// 一条常连(/api/events)推所有下行: chat / chat_delete / chat_system / channel。
// 自己的发言也走同一条通道回显 —— 服务端 POST 返回后立刻本地插入, SSE 那份按 id 去重。
(function () {
  'use strict';

  const isAdminRole = function (role) { return role === 'admin' || role === 'superadmin'; };

  const S = {
    me: null,
    spaces: [],
    channel: null,          // { id, spaceId, name }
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

  // 左侧 = 扁平群聊列表: 所有空间下的群平铺成一个列表, 不显示空间分组。
  // 排序 = 最后一条消息倒序(有新消息的群浮到上面), 没有消息的群按建群时间排在后面。
  // 右侧状态: 有 @ 我 → 红色 "@N" 药丸 + 群名加粗; 只有未读 → 一个小红点。
  function sideSortKey(ch) {
    return (ch.lastAt || ch.createdAt || 0);
  }

  function channelById(cid) {
    for (let i = 0; i < S.spaces.length; i++) {
      const hit = (S.spaces[i].channels || []).find(function (c) { return c.id === cid; });
      if (hit) return hit;
    }
    return null;
  }

  function mentionsMe(m) {
    return !!(m && S.me && Array.isArray(m.mentions) &&
      m.mentions.some(function (x) { return x && x.kind === 'user' && x.id === S.me.id; }));
  }

  function renderSide() {
    const box = $('spaceList');
    box.innerHTML = '';
    const all = [];
    S.spaces.forEach(function (sp) {
      (sp.channels || []).forEach(function (ch) { all.push({ sp: sp, ch: ch }); });
    });
    if (!all.length) {
      box.innerHTML = '<div class="space-name">还没有加入任何群聊<br>请联系管理员邀请</div>';
      return;
    }
    all.sort(function (a, b) {
      const d = sideSortKey(b.ch) - sideSortKey(a.ch);
      return d !== 0 ? d : (b.ch.createdAt || 0) - (a.ch.createdAt || 0);
    });
    all.forEach(function (item) {
      const ch = item.ch;
      const unread = ch.unread | 0, men = ch.unreadMentions | 0;
      const el = document.createElement('div');
      el.className = 'channel' + (S.channel && S.channel.id === ch.id ? ' is-active' : '') +
        (men ? ' has-mention' : '');
      el.dataset.id = ch.id;
      el.title = '群聊 #' + ch.name + '（' + item.sp.name + '）' +
        (ch.description ? '\n' + ch.description : '') +
        '\n共 ' + (ch.messageCount || 0) + ' 条消息' +
        (unread ? '\n未读 ' + unread + (men ? '，其中 ' + men + ' 条 @ 你' : '') : '');
      const badge = men
        ? '<span class="badge" title="' + men + ' 条 @ 你">@' + (men > 99 ? '99+' : men) + '</span>'
        : (unread ? '<span class="dot-badge" title="' + unread + ' 条未读"></span>' : '');
      el.innerHTML = '<span class="hash">#</span>' +
        '<span class="channel__name">' + JZ.esc(ch.name) + '</span>' + badge;
      el.addEventListener('click', function () {
        selectChannel(ch.id, item.sp.id, ch.name);
      });
      box.appendChild(el);
    });
  }

  // 标题栏提示: 其它群里有 @ 我 的未读时, 前面挂 "(N)"; 正在看的群不算。
  function updateTitle() {
    if (location.pathname !== '/chat') return;      // 切到别的视图时别抢标题
    let men = 0;
    S.spaces.forEach(function (sp) {
      (sp.channels || []).forEach(function (ch) {
        if (S.channel && ch.id === S.channel.id) return;
        men += (ch.unreadMentions | 0);
      });
    });
    document.title = (men ? '(' + (men > 99 ? '99+' : men) + ') ' : '') + '群聊 · JZ Agent';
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

  // 收到一条消息: 更新侧栏元数据(最后消息时间/序号/总数), 让群按活跃度排上去。
  // 未读不在这里加 —— 由调用方按"是不是当前群/窗口在不在前台"决定。
  function noteMessage(m) {
    const ch = channelById(m.channelId);
    if (!ch) return false;
    ch.messageCount = (ch.messageCount || 0) + 1;
    ch.lastSeq = Math.max(ch.lastSeq || 0, m.seq || 0);
    ch.lastAt = m.createdAt || Date.now();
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
      if (S.channel) selectChannel(S.channel.id, S.channel.spaceId, S.channel.name);
    }).catch(function (e) { JZ.toast('恢复失败: ' + e.message, 'fail'); });
  }

  // 预览只做站内: 绝对地址的 host 必须与当前页面一致(m.links 是服务端给的历史数据, 也过一遍)
  function isLocalUrl(url) {
    if (!url) return false;
    if (url.charAt(0) === '/') return url.charAt(1) !== '/';
    if (/^https?:\/\//i.test(url)) {
      try { return new URL(url).host === location.host; } catch (e) { return false; }
    }
    return false;
  }

  function snapHtml(link) {
    return '<div class="snap">' +
      '<div class="snap-hd"><span class="snap-title">' + JZ.esc(link.title || '页面预览') + '</span>' +
      '<span class="snap-tip snap-more" role="button" hidden>展开整页</span></div>' +
      // sandbox 不给 allow-same-origin: 页面落进不透明源, 读不到 cookie / 调不了 /api/*
      // scrolling=no + 下面的等比缩放: 缩略图里不该出现内滚动条
      // src 先放 data-src: 滚到可视区附近才由 snapWatch 挂上(见下)
      '<div class="snap-body"><iframe data-src="' + JZ.esc(link.url) + '" ' +
      'sandbox="allow-scripts allow-forms" scrolling="no"></iframe></div>' +
      '</div>';
  }

  // 卡片 iframe 按需挂载 + 闲置释放:
  //  · 滚进(含 400px 预读)才设 src —— 没滚到的卡片不请求、不执行 JS;
  //  · 滚出去超过 SNAP_IDLE 就摘回 about:blank, 子文档 / JS 堆 / 定时器一起回收。
  // 判定按"最近一次可见时间"(_seen), 而不是引用计数: 可见时每秒续期, 离开后开始倒计时。
  // 15s 的窗口足够宽, 上下滚两三屏来回不会把刚看过的卡片卸掉, 只有真的走远才释放。
  // 不用 loading=lazy 的原因: 那张牌由浏览器自己排期, 且加载过一次就永不释放。
  const SNAP_IDLE = 15000;
  let snapIO = null, snapTimer = null;
  function snapMount(f) {
    if (f.dataset.on === '1') return;
    f.dataset.on = '1';
    f.src = f.dataset.src;
  }
  function snapRelease(f) {
    if (f.dataset.on !== '1') return;
    f.dataset.on = '';
    f.src = 'about:blank';        // 导航到空文档: 原子文档被丢弃; 卡片高度留着, 布局不跳
  }
  function snapSweep() {
    const now = Date.now();
    const list = thread.querySelectorAll('.snap-body iframe');
    for (let i = 0; i < list.length; i++) {
      const f = list[i];
      if (f._vis) { f._seen = now; continue; }               // 还看得见 → 续期
      if (now - (f._seen || now) > SNAP_IDLE) snapRelease(f);
    }
  }
  function snapWatch() {
    const list = thread.querySelectorAll('.snap-body iframe[data-src]');
    if (!snapIO) {
      if (!('IntersectionObserver' in window)) {          // 老浏览器: 直接全挂, 不释放
        Array.prototype.forEach.call(list, snapMount);
        return;
      }
      snapIO = new IntersectionObserver(function (ents) {
        // IO 只报变化, 所以在视口里的卡片靠 snapSweep 每秒续期, 这里只管跨越边界
        ents.forEach(function (en) {
          const f = en.target;
          f._vis = en.isIntersecting;
          f._seen = Date.now();
          if (en.isIntersecting) snapMount(f);              // 重新进入 → 立刻重挂
        });
      }, { root: thread, rootMargin: '400px 0px' });
      snapTimer = setInterval(snapSweep, 1000);
    }
    // 重复 observe 同一节点是幂等的, 全量重绘后直接重扫一遍即可
    Array.prototype.forEach.call(list, function (f) {
      snapIO.observe(f);
      if (f._vis) snapMount(f);
    });
  }

  // 页面尺寸由 /space 响应里注入的小脚本 postMessage 上来(iframe 是不透明源, 父页面读不到 document),
  // 这里按「宽度铺满卡片」等比缩放: 横向不留白、比例跟真实页面一致; 纵向从首屏开始, 超出的裁掉
  // (不再用 min(宽,高) 取小 —— 那样长页面会整体缩小, 左右各剩一条白边, 和真页面对不上)。
  const SNAP_H = 420;      // 卡片默认露多高(按宽度缩放后的像素), 超出可点"展开整页"
  function fitSnap(f, w, h) {
    const body = f.parentNode;
    if (!body || !w || !h || w < 20 || h < 20) return;
    const bw = body.clientWidth || 640;
    // 窄页面最多放大 2 倍, 再大就糊了; 放大后仍然两边贴边
    const k = Math.min(bw / w, 2);
    f.style.width = w + 'px';
    f.style.height = h + 'px';
    f.style.transform = 'scale(' + k + ')';
    f.style.left = '0px';
    f.style.top = '0px';   // 顶部对齐: 露出的是页面首屏, 不是纵向居中后的中段
    f.dataset.fit = '1';
    // 整页缩放后的真实高度: 默认收到 SNAP_H, 矮页面就按实际高度收紧(下面不留大块白)
    const full = Math.max(80, Math.round(h * k));
    body.dataset.full = full;
    if (body.dataset.open !== '1') body.style.height = Math.min(full, SNAP_H) + 'px';
    const more = body.parentNode && body.parentNode.querySelector('.snap-more');
    if (more) more.hidden = full <= SNAP_H + 12;   // 一屏装得下就别给"展开"
  }

  window.addEventListener('message', function (e) {
    const d = e.data;
    if (!d || d.jzSnap !== 1) return;
    const list = VIEW.querySelectorAll('.snap-body iframe');
    for (let i = 0; i < list.length; i++) {
      if (list[i].contentWindow === e.source) { fitSnap(list[i], +d.w || 0, +d.h || 0); return; }
    }
  });

  // 图文混排: 预览卡片压到"链接所在那一行"的上面, 其余文本按段照常渲染。
  // 卡片位置用 pageLinks 给的 at(原文下标); 历史 m.links 没有下标, 退化为正文末尾。
  function bodyHtml(text, cards) {
    const src = String(text == null ? '' : text);
    const placed = [];
    const tail = [];
    cards.forEach(function (c) {
      if (typeof c.at === 'number' && c.at >= 0 && c.at <= src.length) placed.push(c);
      else tail.push(c);
    });
    placed.sort(function (a, b) { return a.at - b.at; });

    let out = '';
    let cur = 0;
    placed.forEach(function (c) {
      // 切在行首: 卡片在这行文字上方, 不会把一行从中间劈开
      let start = src.lastIndexOf('\n', c.at - 1) + 1;
      if (start < cur) start = cur;
      const seg = src.slice(cur, start);
      if (seg.trim()) out += '<div class="msg-text">' + highlightAt(JZ.md(seg)) + '</div>';
      out += snapHtml(c);
      cur = start;
    });
    const rest = src.slice(cur);
    if (rest.trim() || !out) out += '<div class="msg-text">' + highlightAt(JZ.md(rest)) + '</div>';
    if (tail.length) {
      out += '<div class="snaps">';
      tail.forEach(function (c) { out += snapHtml(c); });
      out += '</div>';
    }
    return out;
  }

  function msgHtml(m) {
    if (m.kind === 'system') {
      return '<div class="msg msg--system" data-id="' + JZ.esc(m.id) + '">' +
        '<div class="msg-text">' + JZ.esc(m.text) + '</div></div>';
    }
    const isBot = m.kind === 'bot';
    const atMe = mentionedMe(m);
    // 卡片: 正文里抽到的 /space 页面 + 历史消息自带的 links(早期 /site 快照, 只读兼容)
    // 只收本站链接, 外部域名一律不预览
    const cards = [];
    const seenCard = {};
    (m.links || []).concat(JZ.pageLinks(m.text)).forEach(function (l) {
      if (!l || !l.url || seenCard[l.url] || !isLocalUrl(l.url)) return;
      seenCard[l.url] = 1;
      cards.push(l);
    });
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
      bodyHtml(m.text, cards);
    (m.images || []).forEach(function (src) {
      html += '<img class="chat-img" src="' + JZ.esc(src) + '" alt="图片">';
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
  // 上滑到顶用 before 游标翻更早的页。不再整栏 innerHTML —— 那会重建所有预览 iframe。
  const MSG_PAGE = 40;                 // 一屏约 40 条; overscan=1 → 每次取 80 条缓存
  const msgList = JZ.lazyList && JZ.lazyList.create({
    mount: thread,
    keyOf: function (m) { return m.id; },
    renderRow: msgHtml,
    pageSize: MSG_PAGE,
    overscan: 1,
    emptyHtml: '还没有消息，说点什么吧',
    onPatch: function (op) {
      snapWatch();                     // 新行的预览卡片要重新挂 IO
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
    for (let i = 0; i < S.spaces.length; i++) {
      const chs = S.spaces[i].channels || [];
      const hit = chs.find(function (c) { return c.id === id; });
      if (hit) return { ch: hit, sp: S.spaces[i] };
    }
    return null;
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

  function selectChannel(id, spaceId, name) {
    syncUrl(id);
    // 群信息(建群人填写): 建群时就定了, 从 channels 快照里取, 不用额外请求
    const meta = findChannel(id);
    const desc = meta ? (meta.ch.description || '') : '';
    S.channel = { id: id, spaceId: spaceId, name: name, description: desc };
    S.msgs = [];
    S.botState = {};     // 换群: 上一群的推送状态不能带过来
    S.userState = {};    // 同理: 人的在线表按空间推, 换群先清空(快照里会带一份准确的)
    S.fileDir = '';
    S.files = { dirs: [], files: [] };
    thread.innerHTML = '<div class="jz-empty">加载中…</div>';
    $('channelName').textContent = '# ' + name;
    $('channelSub').textContent = '';
    $('composerTip').textContent = '';
    renderSide();
    if (isNarrow()) setSideOpen(false);      // 手机: 选完群就收起抽屉回到消息区

    Promise.all([
      JZ.api('/api/messages?channelId=' + encodeURIComponent(id) + '&limit=80'),
      JZ.api('/api/space/members?spaceId=' + encodeURIComponent(spaceId))
    ]).then(function (r) {
      S.msgs = r[0].messages || [];
      S.members = r[1].members || [];
      // 副标题: 成员数 + 群信息(过长截断, 全文放 title)
      const sub = S.members.length + ' 位成员';
      $('channelSub').textContent = desc
        ? sub + ' · ' + (desc.length > 40 ? desc.slice(0, 40) + '…' : desc)
        : sub;
      $('channelSub').title = desc;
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

  function loadChannels() {
    return JZ.api('/api/channels').then(function (j) {
      S.spaces = j.spaces || [];
      renderSide();
      updateTitle();
      // ?channel=<id> 深链: 从管理后台「群聊管理」点进入直达指定群; 找不到就进第一个群。
      const want = new URLSearchParams(location.search).get('channel');
      let first = null;
      for (let i = 0; i < S.spaces.length && !first; i++) {
        const chs = S.spaces[i].channels || [];
        if (chs.length) first = { ch: chs[0], sp: S.spaces[i] };
      }
      if (!first) return;                   // 一个群都没有: 保持空态
      const hit = (want && findChannel(want)) || first;
      // url 里的群无效时顺手 replaceState 纠正成实际进的那个群
      selectChannel(hit.ch.id, hit.sp.id, hit.ch.name);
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
    if (hit) selectChannel(hit.ch.id, hit.sp.id, hit.ch.name);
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
    const box = $('imgList');
    if (!box) return;
    if (!PENDING_IMGS.length) {
      box.innerHTML = '';
      box.classList.add('hidden');
      return;
    }
    box.classList.remove('hidden');
    box.innerHTML = PENDING_IMGS.map(function (im, i) {
      return '<div class="cs-img">' +
        '<img class="cs-img__mx" src="' + JZ.esc(im.dataUrl) + '" alt="">' +
        '<button class="cs-img__x" type="button" data-del="' + i + '" title="移除">×</button>' +
        '<div class="cs-img__tip">' + JZ.esc(im.name) + '<br>' + (im.w || '?') + '×' +
        (im.h || '?') + ' · ' + fmtBytes(im.bytes) + '</div>' +
        '</div>';
    }).join('');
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
    const text = input.value.trim();
    const imgs = PENDING_IMGS.map(function (i) { return i.dataUrl; });
    if ((!text && !imgs.length) || !S.channel) return;
    // 只拦**已知**命令; 不认识的 /xxx 照常当普通消息发出去(别把正常内容吞了)
    const cmd = parseCommand(text);
    if (cmd && cmd.known) { runCommand(cmd); return; }
    const mentions = collectMentions(text);
    input.value = '';
    autoGrow();
    closeMention();
    PENDING_IMGS = [];
    renderImgs();
    S.atBottom = true;

    JZ.api('/api/messages', {
      method: 'POST',
      body: { channelId: S.channel.id, text: text, mentions: mentions, images: imgs, clientId: String(Date.now()) }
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
      input.value = text;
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

    // 人的在线状态(有没有页面常连): 有人打开/关闭页面时服务端推一份该空间的全量表, 整体替换。
    es.addEventListener('chat_user_state', function (e) {
      let v;
      try { v = JSON.parse(e.data); } catch (_) { return; }
      if (!S.channel || v.spaceId !== S.channel.spaceId) return;
      S.userState = {};
      (v.users || []).forEach(function (u) {
        if (u && u.userId) S.userState[u.userId] = u;
      });
      renderMembers();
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
  COMPOSER = JZ.composer({
    root: $('composer'), input: input, send: $('btnSend'),
    imgBtn: $('btnImg'), file: $('fImg'), imgList: $('imgList'),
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
    onFiles: addImageFiles,
    onDelImg: function (i) { PENDING_IMGS.splice(i, 1); renderImgs(); }
  });

  thread.addEventListener('scroll', function () {
    S.atBottom = (thread.scrollHeight - thread.scrollTop - thread.clientHeight) < 120;
    // 上滑到顶自动翻更早的页(lazyList 内部有 hasMore/loading 闸, 不会重复请求)
    if (msgList && thread.scrollTop < 120) msgList.loadPrev();
  });

  thread.addEventListener('click', function (e) {
    // 预览卡片: 展开整页 / 收起(卡内改高度, 不开新窗口、不出现内滚动条)
    const more = e.target.closest && e.target.closest('.snap-more');
    if (more) {
      const body = more.closest('.snap').querySelector('.snap-body');
      const full = +body.dataset.full || 0;
      const open = body.dataset.open === '1';
      body.style.height = (open ? Math.min(full, SNAP_H) : full) + 'px';
      body.dataset.open = open ? '0' : '1';
      more.textContent = open ? '展开整页' : '收起';
      return;
    }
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

  const fUp = $('fUp');
  const pickUpload = function () { if (fUp) fUp.click(); };
  $('btnUpload').addEventListener('click', pickUpload);
  if (fUp) {
    fUp.addEventListener('change', function () {
      uploadFiles(fUp.files);
      fUp.value = '';          // 同一个文件连传两次也要能触发 change
    });
  }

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
    return loadChannels();
  }).then(function () {
    openStream();
  }).catch(function (e) {
    thread.innerHTML = '<div class="jz-empty">' + JZ.esc(e.message) + '</div>';
  });


})();
