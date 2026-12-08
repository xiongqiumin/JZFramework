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
    atBottom: true,
    tab: 'members',                       // 右栏: members / files
    fileDir: '',                          // 群文件当前目录(相对群空间根, ""=根)
    files: { dirs: [], files: [] }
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
          : (m.role === 'superadmin' ? '超级管理员' : (m.role === 'admin' ? '管理员' : '成员'))) + '</span>';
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
    // 卡片: 正文里抽到的 /space 页面 + 历史消息自带的 links(早期 /site 快照, 只读兼容)
    const cards = [];
    const seenCard = {};
    (m.links || []).concat(JZ.pageLinks(m.text)).forEach(function (l) {
      if (!l || !l.url || seenCard[l.url]) return;
      seenCard[l.url] = 1;
      cards.push(l);
    });
    cards.forEach(function (l) { html += snapHtml(l); });
    html += '<div class="msg-tools">';
    if (m.taskId && S.me && isAdminRole(S.me.role)) {
      // 任务详情 → 控制台对话: /agent?id=<agent>&task=<taskId>, 管理员可继续说, 回复自动回群
      const ag = String(m.senderId || '').split('#')[0];
      const q = ag ? '?id=' + encodeURIComponent(ag) + '&task=' : '?task=';
      html += '<a class="msg-tool" href="/agent' + q + encodeURIComponent(m.taskId) +
        '" target="_blank" rel="noopener">去控制台继续 ↗</a>';
    }
    if (S.me && (isAdminRole(S.me.role) || m.senderId === S.me.id)) {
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

  // ---------------------------------------------------------------- 右栏 tab / 群文件
  // 群文件 = 群空间(spaces/<channelId>)里的产物: 列表/上传/新建目录/改名/删除都走
  // /api/space/files*, 和 server 内部给 agent 的 group_info 是同一份目录, 也就是同一个"群文件"概念。
  function setPane(name) {
    const el = $('members');
    const narrow = window.matchMedia('(max-width: 1080px)').matches;
    // 窄屏: 再点同一按钮 = 收起侧栏
    if (narrow && S.tab === name && el.classList.contains('is-open')) {
      el.classList.remove('is-open');
      return;
    }
    S.tab = name;
    Array.prototype.forEach.call(document.querySelectorAll('.side-tab'), function (b) {
      b.classList.toggle('is-active', b.dataset.tab === name);
    });
    $('paneMembers').hidden = (name !== 'members');
    $('paneFiles').hidden = (name !== 'files');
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
    box.innerHTML = '<div class="files-empty">加载中…</div>';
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
        box.innerHTML = '<div class="files-empty">' + JZ.esc(e.message) + '</div>';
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
      $('fileList').innerHTML = '<div class="files-empty">还没有文件<br>点右上角 ↑ 上传</div>';
      return;
    }
    $('fileList').innerHTML = dirs.map(function (d) {
      return '<div class="file is-dir" data-path="' + JZ.esc(d.path) + '" data-dir="1">' +
        '<span class="ficon">📁</span>' +
        '<span class="fname" title="' + JZ.esc(d.name) + '">' + JZ.esc(d.name) + '</span>' +
        '<span class="fmeta">文件夹</span>' +
        '<span class="fops"><button type="button" data-op="rename">改名</button>' +
        '<button type="button" data-op="del">删除</button></span></div>';
    }).join('') + files.map(function (f) {
      return '<div class="file" data-path="' + JZ.esc(f.path) + '">' +
        '<span class="ficon">📄</span>' +
        '<span class="fname" title="' + JZ.esc(f.path) + '">' + JZ.esc(f.name) + '</span>' +
        '<span class="fmeta">' + fmtBytes(f.size) + '</span>' +
        '<span class="fops"><button type="button" data-op="rename">改名</button>' +
        '<button type="button" data-op="del">删除</button></span></div>';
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

  function askName(title, value) {
    return new Promise(function (resolve) {
      dialog(title,
        '<div class="jz-field"><label class="jz-label">名称</label>' +
        '<input class="jz-input" id="askNameInput" value="' + JZ.esc(value || '') + '"></div>',
        '<button class="jz-btn jz-btn--primary" id="askNameOk" type="button">确定</button>' +
        '<button class="jz-btn jz-btn--ghost" type="button" data-close="1">取消</button>');
      const el = $('askNameInput');
      el.focus();
      el.select();
      const ok = function () {
        $('dlg').hidden = true;
        resolve(el.value.trim());
      };
      $('askNameOk').addEventListener('click', ok);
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
  function selectChannel(id, spaceId, name) {
    S.channel = { id: id, spaceId: spaceId, name: name };
    S.msgs = [];
    S.fileDir = '';
    S.files = { dirs: [], files: [] };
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
      if (S.tab === 'files') loadSpaceFiles('');   // 右栏正在看群文件, 切群后跟着刷新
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

  // 右栏 tab: 顶栏两个按钮 + tab 头, 都走 setPane
  Array.prototype.forEach.call(document.querySelectorAll('.side-tab'), function (b) {
    b.addEventListener('click', function () { setPane(b.dataset.tab); });
  });
  $('btnMembers').addEventListener('click', function () { setPane('members'); });
  $('btnFiles').addEventListener('click', function () { setPane('files'); });

  // 群文件: 新建目录 / 上传 / 行内改名删除
  $('btnMkdir').addEventListener('click', function () {
    askName('新建文件夹', '').then(function (name) {
      if (!name || !S.channel) return;
      JZ.api('/api/space/files/mkdir', {
        method: 'POST', body: { channelId: S.channel.id, dir: S.fileDir || '', name: name }
      }).then(function () { loadSpaceFiles(S.fileDir); })
        .catch(function (e) { JZ.toast('新建失败: ' + e.message, 'fail'); });
    });
  });

  const fUp = $('fUp');
  const pickUpload = function () { if (fUp) fUp.click(); };
  $('btnUpFile').addEventListener('click', pickUpload);
  $('btnUpload').addEventListener('click', pickUpload);
  if (fUp) {
    fUp.addEventListener('change', function () {
      uploadFiles(fUp.files);
      fUp.value = '';          // 同一个文件连传两次也要能触发 change
    });
  }

  $('fileList').addEventListener('click', function (e) {
    const row = e.target.closest('.file');
    if (!row) return;
    const op = e.target.closest('[data-op]');
    if (op) {
      e.stopPropagation();
      if (op.dataset.op === 'rename') {
        const nm = row.querySelector('.fname');
        renameEntry(row.dataset.path, nm ? nm.textContent : '');
      } else {
        deleteEntry(row.dataset.path);
      }
      return;
    }
    if (row.dataset.dir) loadSpaceFiles(row.dataset.path);
    else if (S.channel) window.open(spaceUrl(row.dataset.path), '_blank', 'noopener');
  });

  $('fileCrumb').addEventListener('click', function (e) {
    const a = e.target.closest('[data-dir]');
    if (a) loadSpaceFiles(a.dataset.dir || '');
  });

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
