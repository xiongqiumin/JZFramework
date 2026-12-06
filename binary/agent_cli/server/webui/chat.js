// 群聊页
//
// 一条常连(/api/events)推所有下行: chat / chat_typing / chat_delete / chat_system / channel。
// 自己的发言也走同一条通道回显 —— 服务端 POST 返回后立刻本地插入, SSE 那份按 id 去重。
(function () {
  'use strict';

  const S = {
    me: null,
    spaces: [],
    channel: null,          // { id, spaceId, name }
    members: [],
    msgs: [],
    typing: {},             // channelId -> { botKey: {name, at} }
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

  function renderSide() {
    const box = $('spaceList');
    box.innerHTML = '';
    if (!S.spaces.length) {
      box.innerHTML = '<div class="space-name">还没有加入任何协作空间<br>请联系管理员邀请</div>';
      return;
    }
    S.spaces.forEach(function (sp) {
      const wrap = document.createElement('div');
      wrap.className = 'space';
      wrap.innerHTML = '<div class="space-name">' + JZ.esc(sp.name) + '</div>';
      (sp.channels || []).forEach(function (ch) {
        const el = document.createElement('div');
        el.className = 'channel' + (S.channel && S.channel.id === ch.id ? ' is-active' : '');
        el.dataset.id = ch.id;
        el.innerHTML = '<span class="hash">#</span><span>' + JZ.esc(ch.name) + '</span>' +
          (ch.messageCount ? '<span class="cnt">' + ch.messageCount + '</span>' : '');
        el.addEventListener('click', function () {
          selectChannel(ch.id, sp.id, ch.name);
        });
        wrap.appendChild(el);
      });
      box.appendChild(wrap);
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
      el.className = 'member' + (isBot ? ' bot' : '') + (m.online ? ' is-online' : '');
      el.innerHTML = '<span class="dot"></span><span class="name">' + JZ.esc(m.name) + '</span>' +
        '<span class="tag">' + (isBot ? 'BOT' : (m.role === 'admin' ? '管理员' : '成员')) + '</span>';
      el.title = isBot ? (m.description || ('由 ' + (m.agentId || '') + ' 提供')) : '';
      box.appendChild(el);
    });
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
    (m.links || []).forEach(function (l) { html += snapHtml(l); });
    html += '<div class="msg-tools">';
    if (m.taskId && S.me && S.me.role === 'admin') {
      html += '<a class="msg-tool" href="/tasks?id=' + encodeURIComponent(m.taskId) +
        '" target="_blank" rel="noopener">任务详情 ↗</a>';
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
    // typing 只显示当前群
    const t = S.typing[S.channel && S.channel.id] || {};
    Object.keys(t).forEach(function (k) {
      if (Date.now() - t[k].at > 120000) { delete t[k]; return; }
      frag.push('<div class="typing"><span class="dots"><span></span><span></span><span></span></span>' +
        JZ.esc(t[k].name) + ' 正在输入…</div>');
    });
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
      // 默认进第一个群
      for (let i = 0; i < S.spaces.length; i++) {
        const chs = S.spaces[i].channels || [];
        if (chs.length) {
          selectChannel(chs[0].id, S.spaces[i].id, chs[0].name);
          break;
        }
      }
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
    if (!text || !S.channel) return;
    const mentions = collectMentions(text);
    input.value = '';
    autoGrow();
    closeMention();
    S.atBottom = true;

    JZ.api('/api/messages', {
      method: 'POST',
      body: { channelId: S.channel.id, text: text, mentions: mentions, clientId: String(Date.now()) }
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
    input.style.height = Math.min(180, Math.max(40, input.scrollHeight)) + 'px';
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
      const t = S.typing[m.channelId];
      if (t) delete t[m.senderId];
      appendMsg(m);
    });

    es.addEventListener('chat_typing', function (e) {
      let v;
      try { v = JSON.parse(e.data); } catch (_) { return; }
      if (!S.channel || v.channelId !== S.channel.id) return;
      S.typing[v.channelId] = S.typing[v.channelId] || {};
      if (v.on) S.typing[v.channelId][v.botKey] = { name: v.botName, at: Date.now() };
      else delete S.typing[v.channelId][v.botKey];
      renderThread();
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

  // 新建群聊
  $('btnNewChannel').addEventListener('click', function () {
    const sel = $('dlgChannelSpace');
    sel.innerHTML = S.spaces.map(function (sp) {
      return '<option value="' + JZ.esc(sp.id) + '">' + JZ.esc(sp.name) + '</option>';
    }).join('');
    if (!S.spaces.length) {
      JZ.toast('还没有协作空间，请联系管理员创建', 'warn');
      return;
    }
    $('dlgChannelName').value = '';
    $('dlgChannel').hidden = false;
    $('dlgChannelName').focus();
  });

  Array.prototype.forEach.call(document.querySelectorAll('#dlgChannel [data-close]'), function (el) {
    el.addEventListener('click', function () { $('dlgChannel').hidden = true; });
  });

  $('dlgChannelOk').addEventListener('click', function () {
    const name = $('dlgChannelName').value.trim();
    const spaceId = $('dlgChannelSpace').value;
    if (!name || !spaceId) { JZ.toast('请填写群名', 'warn'); return; }
    JZ.api('/api/channels', { method: 'POST', body: { spaceId: spaceId, name: name } })
      .then(function () {
        $('dlgChannel').hidden = true;
        return loadChannels();
      })
      .catch(function (e) { JZ.toast('创建失败: ' + e.message, 'fail'); });
  });

  // ---------------------------------------------------------------- 启动
  JZ.api('/api/auth/me').then(function (me) {
    S.me = me;
    $('meName').textContent = me.name + (me.role === 'admin' ? ' · 管理员' : '');
    return loadChannels();
  }).then(function () {
    openStream();
  }).catch(function (e) {
    thread.innerHTML = '<div class="jz-empty">' + JZ.esc(e.message) + '</div>';
  });

  setInterval(function () {
    // typing 超过 2 分钟没更新就自己消失, 免得"正在输入"卡死
    let dirty = false;
    Object.keys(S.typing).forEach(function (cid) {
      Object.keys(S.typing[cid]).forEach(function (k) {
        if (Date.now() - S.typing[cid][k].at > 120000) { delete S.typing[cid][k]; dirty = true; }
      });
    });
    if (dirty) renderThread();
  }, 15000);
})();
