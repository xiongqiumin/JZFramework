// 群聊页
//
// 一条常连(/api/events)推所有下行: chat / chat_delete / chat_system / channel。
// 自己的发言也走同一条通道回显 —— 服务端 POST 返回后立刻本地插入, SSE 那份按 id 去重。
(function () {
  'use strict';

  const S = {
    me: null,
    spaces: [],
    channel: null,          // { id, spaceId, name }
    members: [],
    msgs: [],
    es: null,
    mention: { open: false, items: [], sel: 0, start: -1 },
    atBottom: true
  };

  const $ = function (id) { return document.getElementById(id); };
  const thread = $('thread');
  const input = $('input');
  const mentionPop = $('mentionPop');

  // ---------------------------------------------------------------- 渲染
  function avatarChar(name) {
    const s = String(name || '?').trim();
    return s ? s.slice(0, 1).toUpperCase() : '?';
  }

  // 顶栏按角色渲染: 管理员能看到 控制台/管理/任务 入口和「邀请」; 普通用户只有群聊。
  function renderTopBar() {
    const admin = !!(S.me && S.me.role === 'admin');
    $('topNav').hidden = !admin;
    $('meChip').textContent = (S.me ? S.me.name : '') + (admin ? ' · 管理员' : '');
    $('sideFoot').style.display = admin ? '' : 'none';
    $('btnNewChannel').hidden = !admin;
    $('btnInvite').hidden = !admin;
  }

  // 左侧 = 扁平群聊列表: 所有空间下的群平铺成一个列表, 不显示空间分组。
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
    all.forEach(function (item) {
      const ch = item.ch;
      const el = document.createElement('div');
      el.className = 'channel' + (S.channel && S.channel.id === ch.id ? ' is-active' : '');
      el.dataset.id = ch.id;
      el.title = '群聊 #' + ch.name + '（' + item.sp.name + '）';
      el.innerHTML = '<span class="hash">#</span><span>' + JZ.esc(ch.name) + '</span>' +
        (ch.messageCount ? '<span class="cnt">' + ch.messageCount + '</span>' : '');
      el.addEventListener('click', function () {
        selectChannel(ch.id, item.sp.id, ch.name);
      });
      box.appendChild(el);
    });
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
      const isFail = isBot && m.failed;
      el.className = 'member' + (isBot ? ' bot' : '') + (m.online ? ' is-online' : '') +
        (isFail ? ' is-fail' : '');
      el.innerHTML = '<span class="dot"></span><span class="name">' + JZ.esc(m.name) + '</span>' +
        '<span class="tag">' + (isBot ? (isFail ? '⚠ 需干预' : 'BOT')
          : (m.role === 'admin' ? '管理员' : '成员')) + '</span>';
      el.title = isBot ? (m.description || ('由 ' + (m.agentId || '') + ' 提供')) : '';
      // 失败态的 bot 可点击: 管理员弹恢复框, 普通用户提示需管理员处理
      if (isFail) {
        el.classList.add('clickable');
        el.addEventListener('click', function () { botFailDialog(m); });
      }
      box.appendChild(el);
    });
  }

  // bot 失败态恢复: 管理员点击右侧失败 bot → 弹框(原因 + 恢复 / 恢复并重置上下文)
  function botFailDialog(m) {
    const admin = !!(S.me && S.me.role === 'admin');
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

  function recoverBot(m, resetContext) {
    JZ.api('/api/admin/chat/health', {
      method: 'POST',
      body: { channelId: S.channel.id, botKey: m.refId, action: 'recover', resetContext: resetContext }
    }).then(function () {
      $('dlg').hidden = true;
      JZ.toast(resetContext ? '已恢复，并重置了上下文' : '已恢复，bot 可继续服务', 'ok');
      if (S.channel) selectChannel(S.channel.id, S.channel.spaceId, S.channel.name);
    }).catch(function (e) { JZ.toast('恢复失败: ' + e.message, 'fail'); });
  }

  function snapHtml(link) {
    return '<div class="snap">' +
      '<div class="snap-hd"><span class="snap-title">' + JZ.esc(link.title || '页面快照') + '</span>' +
      '<a href="' + JZ.esc(link.url) + '" target="_blank" rel="noopener">全屏打开 ↗</a></div>' +
      // sandbox 不给 allow-same-origin: 页面落进不透明源, 读不到 cookie / 调不了 /api/*
      '<iframe src="' + JZ.esc(link.url) + '" sandbox="allow-scripts allow-forms" loading="lazy"></iframe>' +
      '</div>';
  }

  function msgHtml(m) {
    if (m.kind === 'system') {
      return '<div class="msg msg--system" data-id="' + JZ.esc(m.id) + '">' +
        '<div class="msg-text">' + JZ.esc(m.text) + '</div></div>';
    }
    const isBot = m.kind === 'bot';
    let html = '<div class="msg ' + (isBot ? 'msg--bot' : 'msg--user') + '" data-id="' + JZ.esc(m.id) + '">' +
      '<div class="msg-avatar">' + JZ.esc(avatarChar(m.senderName)) + '</div>' +
      '<div class="msg-body">' +
      '<div class="msg-hd"><span class="msg-name">' + JZ.esc(m.senderName) + '</span>' +
      (isBot ? '<span class="msg-badge">BOT</span>' : '') +
      '<span class="msg-time">' + JZ.fmtTime(m.createdAt) + '</span></div>' +
      '<div class="msg-text">' + JZ.md(m.text) + '</div>';
    (m.images || []).forEach(function (src) {
      html += '<img class="chat-img" src="' + JZ.esc(src) + '" alt="图片">';
    });
    (m.links || []).forEach(function (l) { html += snapHtml(l); });
    html += '<div class="msg-tools">';
    if (m.taskId && S.me && S.me.role === 'admin') {
      // 任务详情 → 控制台对话: /agent?id=<agent>&task=<taskId>, 管理员可继续说, 回复自动回群
      const ag = String(m.senderId || '').split('#')[0];
      const q = ag ? '?id=' + encodeURIComponent(ag) + '&task=' : '?task=';
      html += '<a class="msg-tool" href="/agent' + q + encodeURIComponent(m.taskId) +
        '" target="_blank" rel="noopener">去控制台继续 ↗</a>';
    }
    if (S.me && (S.me.role === 'admin' || m.senderId === S.me.id)) {
      html += '<button class="msg-tool" data-del="' + JZ.esc(m.id) + '">删除</button>';
    }
    html += '</div></div></div>';
    return html;
  }

  function renderThread() {
    const frag = [];
    S.msgs.forEach(function (m) { frag.push(msgHtml(m)); });
    thread.innerHTML = frag.join('') || '<div class="jz-empty">还没有消息，说点什么吧</div>';
    if (S.atBottom) thread.scrollTop = thread.scrollHeight;
  }

  function appendMsg(m) {
    if (S.msgs.some(function (x) { return x.id === m.id; })) return;
    // 先看插入前是不是在底部, 再 push —— 顺序反了会把"贴底"判成"不在底部", 新消息就不滚了
    S.atBottom = (thread.scrollHeight - thread.scrollTop - thread.clientHeight) < 120;
    S.msgs.push(m);
    renderThread();
    // 侧栏计数不需要精确, 收到新消息就刷新一下列表里的未读数
    bumpChannelCount(m.channelId);
  }

  function bumpChannelCount(cid) {
    S.spaces.forEach(function (sp) {
      (sp.channels || []).forEach(function (ch) {
        if (ch.id !== cid) return;
        ch.messageCount = (ch.messageCount || 0) + 1;
        if (S.channel && S.channel.id === cid) return;
        renderSide();
      });
    });
  }

  // ---------------------------------------------------------------- 数据
  function selectChannel(id, spaceId, name) {
    S.channel = { id: id, spaceId: spaceId, name: name };
    S.msgs = [];
    thread.innerHTML = '<div class="jz-empty">加载中…</div>';
    $('channelName').textContent = '# ' + name;
    $('channelSub').textContent = '';
    $('composerTip').textContent = '';
    renderSide();

    Promise.all([
      JZ.api('/api/messages?channelId=' + encodeURIComponent(id) + '&limit=80'),
      JZ.api('/api/space/members?spaceId=' + encodeURIComponent(spaceId))
    ]).then(function (r) {
      S.msgs = r[0].messages || [];
      S.members = r[1].members || [];
      $('channelSub').textContent = S.members.length + ' 位成员';
      renderMembers();
      renderThread();
      thread.scrollTop = thread.scrollHeight;
      S.atBottom = true;
      input.focus();
    }).catch(function (e) {
      thread.innerHTML = '<div class="jz-empty">' + JZ.esc(e.message) + '</div>';
    });
  }

  function loadChannels() {
    return JZ.api('/api/channels').then(function (j) {
      S.spaces = j.spaces || [];
      renderSide();
      // ?channel=<id> 深链: 从管理后台「群聊管理」点进入直达指定群; 找不到就进第一个群。
      const want = new URLSearchParams(location.search).get('channel');
      for (let i = 0; i < S.spaces.length; i++) {
        const chs = S.spaces[i].channels || [];
        if (!chs.length) continue;
        let pick = null;
        if (want) pick = chs.find(function (c) { return c.id === want; }) || null;
        if (!pick) pick = chs[0];
        selectChannel(pick.id, S.spaces[i].id, pick.name);
        return;
      }
    });
  }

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
        out.push({ kind: m.kind, id: m.refId, name: m.name });
      }
    });
    return out;
  }

  function send() {
    const text = input.value.trim();
    const imgs = PENDING_IMGS.map(function (i) { return i.dataUrl; });
    if ((!text && !imgs.length) || !S.channel) return;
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
      if (mentions.some(function (m) { return m.kind === 'bot'; })) {
        $('composerTip').textContent = '已派活给 ' +
          mentions.filter(function (m) { return m.kind === 'bot'; })
            .map(function (m) { return m.name; }).join('、');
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
    const items = S.members.filter(function (m) {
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

  function autoGrow() {
    input.style.height = 'auto';
    input.style.height = Math.min(260, Math.max(96, input.scrollHeight)) + 'px';
  }

  // ---------------------------------------------------------------- SSE
  function openStream() {
    if (S.es) S.es.close();
    const es = new EventSource('/api/events');
    S.es = es;

    es.addEventListener('chat', function (e) {
      let m;
      try { m = JSON.parse(e.data); } catch (_) { return; }
      // 只处理当前群; 其它群只更新计数(避免把别人的消息塞进当前上下文)
      if (S.channel && m.channelId !== S.channel.id) {
        bumpChannelCount(m.channelId);
        return;
      }
      if (m.channelId !== (S.channel && S.channel.id)) return;
      appendMsg(m);
    });

    es.addEventListener('chat_delete', function (e) {
      let v;
      try { v = JSON.parse(e.data); } catch (_) { return; }
      S.msgs = S.msgs.filter(function (m) { return m.id !== v.id; });
      renderThread();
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

    es.addEventListener('channel', function () { loadChannels(); });

    es.onerror = function () {
      // EventSource 自带重连; 这里只在断的时候提示一下
      if (es.readyState === EventSource.CLOSED) {
        setTimeout(openStream, 3000);
      }
    };
  }

  // ---------------------------------------------------------------- 事件绑定
  input.addEventListener('input', function () {
    autoGrow();
    const q = currentMentionQuery();
    if (q) renderMention(q.query);
    else closeMention();
  });

  input.addEventListener('keydown', function (e) {
    if (S.mention.open) {
      if (e.key === 'ArrowDown') {
        e.preventDefault();
        S.mention.sel = (S.mention.sel + 1) % S.mention.items.length;
        renderMention('');
        return;
      }
      if (e.key === 'ArrowUp') {
        e.preventDefault();
        S.mention.sel = (S.mention.sel - 1 + S.mention.items.length) % S.mention.items.length;
        renderMention('');
        return;
      }
      if (e.key === 'Enter' || e.key === 'Tab') {
        e.preventDefault();
        pickMention(S.mention.sel);
        return;
      }
      if (e.key === 'Escape') { closeMention(); return; }
    }
    if (e.key === 'Enter' && !e.shiftKey) {
      e.preventDefault();
      send();
    }
  });

  $('btnSend').addEventListener('click', send);

  // ---- 附图：按钮选文件 / 粘贴截图 / 拖进来（与控制台一致） ----
  const fImg = $('fImg');
  $('btnImg').addEventListener('click', function () { if (fImg) fImg.click(); });
  if (fImg) {
    fImg.addEventListener('change', function () {
      addImageFiles(fImg.files);
      fImg.value = '';          // 同一张图连选两次也要能触发 change
    });
  }
  const imgBox = $('imgList');
  if (imgBox) {
    imgBox.addEventListener('click', function (e) {
      const b = e.target.closest('[data-del]');
      if (!b) return;
      PENDING_IMGS.splice(+b.dataset.del, 1);
      renderImgs();
    });
  }
  const composer = $('composer');
  if (composer) {
    composer.addEventListener('dragover', function (e) { e.preventDefault(); });
    composer.addEventListener('drop', function (e) {
      const files = e.dataTransfer && e.dataTransfer.files;
      if (files && files.length) { e.preventDefault(); addImageFiles(files); }
    });
  }
  input.addEventListener('paste', function (e) {
    const items = (e.clipboardData && e.clipboardData.items) || [];
    const files = [];
    for (const it of items) {
      if (it.kind === 'file' && /^image\//.test(it.type)) {
        const f = it.getAsFile();
        if (f) files.push(f);
      }
    }
    if (files.length) { e.preventDefault(); addImageFiles(files); }
  });

  thread.addEventListener('scroll', function () {
    S.atBottom = (thread.scrollHeight - thread.scrollTop - thread.clientHeight) < 120;
  });

  thread.addEventListener('click', function (e) {
    const id = e.target.getAttribute && e.target.getAttribute('data-del');
    if (!id) return;
    if (!confirm('删除这条消息?')) return;
    JZ.api('/api/messages/delete', { method: 'POST', body: { id: id } })
      .catch(function (err) { JZ.toast('删除失败: ' + err.message, 'fail'); });
  });

  $('btnMembers').addEventListener('click', function () {
    $('members').classList.toggle('is-open');
  });

  $('btnLogout').addEventListener('click', function () {
    JZ.api('/api/auth/logout', { method: 'POST' }).then(function () {
      location.replace('/login');
    }).catch(function () { location.replace('/login'); });
  });

  // 新建群聊: 直接建群(不选空间), 建群后可用「邀请成员」拉人进群
  $('btnNewChannel').addEventListener('click', function () {
    $('dlgChannelName').value = '';
    $('dlgChannel').hidden = false;
    $('dlgChannelName').focus();
  });

  Array.prototype.forEach.call(document.querySelectorAll('#dlgChannel [data-close]'), function (el) {
    el.addEventListener('click', function () { $('dlgChannel').hidden = true; });
  });

  $('dlgChannelOk').addEventListener('click', function () {
    const name = $('dlgChannelName').value.trim();
    if (!name) { JZ.toast('请填写群名', 'warn'); return; }
    JZ.api('/api/channels', { method: 'POST', body: { name: name } })
      .then(function () {
        $('dlgChannel').hidden = true;
        return loadChannels();
      })
      .catch(function (e) { JZ.toast('创建失败: ' + e.message, 'fail'); });
  });

  // ---------------------------------------------------------------- 管理员: 邀请进当前群所在空间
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

  function inviteDialog() {
    if (!S.channel) { JZ.toast('先选一个群聊', 'warn'); return; }
    const spaceId = S.channel.spaceId;
    Promise.all([
      JZ.api('/api/admin/bots'),
      JZ.api('/api/admin/users'),
      JZ.api('/api/space/members?spaceId=' + encodeURIComponent(spaceId))
    ]).then(function (rr) {
      const bots = rr[0].bots || [];
      const users = rr[1].users || [];
      const inSpace = (rr[2].members || []).filter(function (m) { return m.kind === 'user'; })
        .map(function (m) { return m.refId; });
      const botOpts = bots.map(function (b) {
        return '<option value="' + JZ.esc(b.key) + '">' + JZ.esc(b.name) +
          ' @ ' + JZ.esc(b.agentName) + (b.online ? '' : '（离线）') + '</option>';
      }).join('') || '<option value="">（没有已上报的 bot）</option>';
      const userOpts = users.filter(function (u) {
        return u.status === 'active' && inSpace.indexOf(u.id) < 0;
      }).map(function (u) {
        return '<option value="' + JZ.esc(u.id) + '">' + JZ.esc(u.name) +
          (u.role === 'admin' ? '（管理员）' : '') + '</option>';
      }).join('') || '<option value="">（没有可添加的用户）</option>';

      dialog('邀请进「' + S.channel.name + '」所在空间',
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
            JZ.toast('已加入', 'ok');
            if (S.channel) selectChannel(S.channel.id, S.channel.spaceId, S.channel.name);
          })
          .catch(function (e) { JZ.toast(e.message, 'fail'); });
      });
    }).catch(function (e) { JZ.toast(e.message, 'fail'); });
  }

  $('btnInvite').addEventListener('click', inviteDialog);

  // ---------------------------------------------------------------- 启动
  JZ.api('/api/auth/me').then(function (me) {
    S.me = me;
    renderTopBar();
    return loadChannels();
  }).then(function () {
    openStream();
  }).catch(function (e) {
    thread.innerHTML = '<div class="jz-empty">' + JZ.esc(e.message) + '</div>';
  });


})();
