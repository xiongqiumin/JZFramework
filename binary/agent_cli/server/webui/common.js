// 群聊页 / 后台页共用的小工具(不引框架、不打包)
window.JZ = (function () {
  'use strict';

  // 401 统一处置: 所有接口都走这里, 避免每个调用点各写一次。
  // 服务端在 401 体里给 reason: 带了 token 但已失效 = "revoked"(被顶号/改密/删号),
  // 完全没带 token = "none"(没登录过)。前者弹"账号已在别处登录"遮罩, 后者直接去登录页。
  function api(path, opts) {
    opts = opts || {};
    opts.credentials = 'same-origin';
    if (opts.body && typeof opts.body !== 'string') {
      opts.headers = Object.assign({ 'Content-Type': 'application/json' }, opts.headers || {});
      opts.body = JSON.stringify(opts.body);
    }
    return fetch(path, opts).then(function (r) {
      if (r.status === 401) {
        return r.json().catch(function () { return {}; }).then(function (j) {
          authFail(j && j.reason);
          throw new Error('未登录');
        });
      }
      return r.json().catch(function () { return {}; })
        .then(function (j) {
          if (!r.ok) throw new Error(j.error || ('HTTP ' + r.status));
          return j;
        });
    });
  }

  // 浏览器后退可能从 bfcache 恢复整页(此时不会重新请求 HTML, JZ.api 也不会被调用)。
  // 恢复时探一次会话, 已退出就按 reason 处理(被顶号弹遮罩 / 没登录去登录页),
  // 避免看到退出前的旧数据还以为能用。
  window.addEventListener('pageshow', function (e) {
    if (!e.persisted) return;
    fetch('/api/auth/me', { credentials: 'same-origin', cache: 'no-store' })
      .then(function (r) {
        if (r.status !== 401) return null;
        return r.json().catch(function () { return {}; })
          .then(function (j) { authFail(j && j.reason); return null; });
      })
      .catch(function () { location.replace(loginUrl()); });
  });

  // ---- 会话失效遮罩 ----
  // 被顶号(token 被同一账号的新登录删掉)/改密/删号时, 服务端 401 带 reason=revoked,
  // 长连还会推一帧 session_revoked。这时**不能静默跳登录页**: 用户不知道发生了什么,
  // 会以为站点坏了; 而且画面停在旧数据上也点不动。弹一层遮罩说清楚, 点按钮再去登录。
  var kickedShown = false;

  // 登录后回到当前页(登录页支持 ?next= 站内回跳); 登录页自己不做 next, 免得绕圈。
  function loginUrl() {
    var p = location.pathname + location.search;
    if (p.indexOf('/login') === 0) p = '';
    return '/login' + (p ? '?next=' + encodeURIComponent(p) : '');
  }

  // 关掉当前还开着的弹窗(原生 <dialog> 在 top layer, 新告警会被它盖住)
  function closeOpenDialogs() {
    var opened = document.querySelectorAll('dialog[open], .jz-dialog:not([hidden])');
    for (var i = 0; i < opened.length; i++) {
      try {
        if (opened[i].tagName === 'DIALOG' && typeof opened[i].close === 'function') opened[i].close();
        else opened[i].hidden = true;
      } catch (_) {}
    }
  }

  // 同一页只弹一次(长连推帧 + 随后某个请求 401 会各来一次)
  function sessionKicked(reason) {
    if (kickedShown) return;
    kickedShown = true;
    // SSE 建连时服务端发现根本没带 token(会话已过期/被清), 直接去登录页, 不弹"被顶号"遮罩
    if (reason === 'none') { location.replace(loginUrl()); return; }
    var byPassword = reason === 'password_changed';
    closeOpenDialogs();
    // 统一走 JzUI.dialog(原生 <dialog>, 样式全在 web/ui/components.css):
    // closable/dismissible 关掉 -> 没有 ×/点遮罩/Esc 都关不掉, 只能点"重新登录"。
    if (window.JzUI && JzUI.dialog) {
      JzUI.dialog({
        title: byPassword ? '密码已修改' : '账号已在别处登录',
        role: 'alertdialog',
        closable: false,
        dismissible: false,
        body: byPassword ? '当前设备已退出登录，请使用新密码重新登录。'
                         : '当前设备已退出登录，页面不再更新。如果不是你本人的操作，请立即修改密码。',
        actions: [{ text: '重新登录', value: 'login', kind: 'primary' }]
      }).then(function () { location.replace(loginUrl()); });
    } else {
      location.replace(loginUrl());
    }
  }

  // 会话失效统一入口。reason 已知就直接处理; 不知道(调用点只有 HTTP 状态码)就探一次
  // /api/auth/me 把 reason 问出来 —— 只有"曾经登录过但 token 被删"才弹遮罩。
  function authFail(reason) {
    if (reason === 'revoked' || reason === 'password_changed') { sessionKicked(reason); return; }
    if (reason === 'none') { location.replace(loginUrl()); return; }
    fetch('/api/auth/me', { credentials: 'same-origin', cache: 'no-store' })
      .then(function (r) {
        // 探活居然 200 = 会话又有效了(比如刚在别的标签页登录过), 什么都不做
        if (r.status === 200) return null;
        return r.json().catch(function () { return {}; }).then(function (j) {
          if (r.status === 401 && j && j.reason === 'revoked') sessionKicked();
          else location.replace(loginUrl());
        });
      })
      .catch(function () { location.replace(loginUrl()); });
  }

  function esc(s) {
    return String(s == null ? '' : s)
      .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
      .replace(/"/g, '&quot;').replace(/'/g, '&#39;');
  }

  function fmtTime(ms) {
    if (!ms) return '';
    const d = new Date(ms);
    const p = function (n) { return n < 10 ? '0' + n : '' + n; };
    const now = new Date();
    const sameDay = d.toDateString() === now.toDateString();
    return (sameDay ? '' : (p(d.getMonth() + 1) + '-' + p(d.getDate()) + ' ')) +
      p(d.getHours()) + ':' + p(d.getMinutes());
  }

  // 任务耗时格式化: 秒数太长(如 59072.0s)不好读, 逐级换算成 m/h/d。
  //   <60s 保留小数(短任务精度), 之后 XmXXs / XhXXm / XdXh, 与后端 fmtDurationMs 风格一致。
  //   dec 可选: 执行中实时跳动的秒数传 0, 避免小数位不停抖。
  function fmtDuration(ms, dec) {
    const s = Math.max(0, Number(ms) || 0) / 1000;
    if (s < 60) return s.toFixed(dec == null ? 1 : dec) + 's';
    const p = function (n) { return n < 10 ? '0' + n : '' + n; };
    const d = Math.floor(s / 86400);
    const h = Math.floor((s % 86400) / 3600);
    const m = Math.floor((s % 3600) / 60);
    const sec = Math.floor(s % 60);
    if (d > 0) return d + 'd' + h + 'h';
    if (h > 0) return h + 'h' + p(m) + 'm';
    return m + 'm' + p(sec) + 's';
  }

  function toast(text, kind) {
    // jz-ui.js 已在 app.html 里全局先加载(在 common.js 之前), 这里只转发参数 ——
    // 不再维护第二份 toast 实现; 没加载时静默(不影响主流程)。
    if (window.JzUI && typeof JzUI.toast === 'function') JzUI.toast(text, kind, 2600);
  }

  // 文件行: 控制台文件树(app.js) 和 群文件(chat.js) 共用这一个"控件"。
  // DOM 固定是 ico + name + meta (+ ops), 视觉全由 web/ui/components.css 的 .fs-row 决定,
  // 所以两边看起来一定一样; 要改样式只改那份 CSS。
  //   o.tag    'button'(默认, 整行可点) | 'div'(群里行内还要放改名/删除按钮, button 不能嵌 button)
  //   o.dir    true = 文件夹(加 is-dir, 生成 data-dir)
  //   o.path   后端路径 -> 文件夹写 data-dir, 文件写 data-file(与控制台文件树同语义)
  //   o.icon   左图标, 不传按 dir 给 📁 / 📄
  //   o.meta   右侧灰字(文件大小等, 纯文本)
  //   o.indent 缩进像素(控制台树的层级)
  //   o.ops    [{ op:'rename', text:'改名' }, ...] hover 才出现
  function fileRow(o) {
    o = o || {};
    const tag = o.tag === 'div' ? 'div' : 'button';
    const cls = 'fs-row' + (o.dir ? ' is-dir' : '') + (o.cls ? ' ' + o.cls : '');
    const a = ['class="' + cls + '"'];
    if (tag === 'button') a.push('type="button"');
    else { a.push('role="button"'); a.push('tabindex="0"'); }
    if (o.indent) a.push('style="padding-left:' + (o.indent | 0) + 'px"');
    if (o.path) a.push((o.dir ? 'data-dir="' : 'data-file="') + esc(o.path) + '"');
    Object.keys(o.data || {}).forEach(function (k) {
      if (o.data[k] != null) a.push('data-' + k + '="' + esc(o.data[k]) + '"');
    });
    if (o.title) a.push('title="' + esc(o.title) + '"');

    let html = '<' + tag + ' ' + a.join(' ') + '>' +
      '<span class="fs-row__ico">' + (o.icon || (o.dir ? '📁' : '📄')) + '</span>' +
      '<span class="fs-row__name">' + esc(o.name == null ? '' : o.name) + '</span>' +
      '<span class="fs-row__meta">' + esc(o.meta == null ? '' : o.meta) + '</span>';
    if (o.ops && o.ops.length) {
      html += '<span class="fs-row__ops">' + o.ops.map(function (p) {
        return '<button type="button" data-op="' + esc(p.op) + '">' +
          esc(p.text || p.op) + '</button>';
      }).join('') + '</span>';
    }
    return html + '</' + tag + '>';
  }

  // ---- 上传文件: 下拉里先选"类型", 再按类型给 <input type=file> 配 accept ----
  // 以前是 🖼 🎵 🎬 三个按钮各开一个只收一类文件的 input; 现在合成一个"上传文件"按钮,
  // 点开是类型菜单(图片/音频/视频/文档/其他), 选中哪一类就把 accept 换成那一类再打开文件框。
  // accept 由这里给, 页面里的 <input> 不用写 accept —— 少一份重复, 也不会两边不同步。
  var FILE_KINDS = [
    { kind: 'image', ico: '🖼', name: '图片', accept: 'image/*',
      hint: '也可以直接粘贴截图，或把图片拖进来' },
    { kind: 'audio', ico: '🎵', name: '音频', accept: 'audio/*',
      hint: '上传后随消息发出，随时可播放' },
    { kind: 'video', ico: '🎬', name: '视频', accept: 'video/*',
      hint: '上传后随消息发出，随时可播放' },
    { kind: 'doc', ico: '📄', name: '文档', accept: '.doc,.docx,.csv,.xlsx,.xls,.txt,.md,.pdf,.ppt,.pptx,.rtf,.odt,.ods,.ods,.xml,.json,.yml,.yaml,.log,.tsv',
      hint: 'doc / csv / xlsx / pdf / md 这类文档' },
    { kind: 'other', ico: '📦', name: '其他', accept: '',
      hint: '不限类型（zip / 二进制 / 没有后缀的文件…）' }
  ];
  // 兜底猜测(拖拽/粘贴进来的文件不走菜单, 没有"选的类型"): 与 fileKindOf 同一套规则。
  function fileAcceptOf(kind) {
    for (var i = 0; i < FILE_KINDS.length; i++) {
      if (FILE_KINDS[i].kind === kind) return FILE_KINDS[i].accept;
    }
    return '';
  }
  // 类型下拉的菜单 DOM(和模型下拉同款: 按钮 + 绝对定位的菜单)。
  function fileMenuHtml() {
    return '<button class="jz-btn jz-btn--sm jz-btn--ghost cs-imgbtn" type="button" id="btnUpload" ' +
      'title="上传文件（先选类型：图片 / 音频 / 视频 / 文档 / 其他）" ' +
      'aria-haspopup="menu" aria-expanded="false">📎</button>' +
      '<div class="cs-upmenu hidden" id="upMenu" role="menu">' +
      FILE_KINDS.map(function (k) {
        return '<button type="button" class="cs-upitem" data-kind="' + k.kind + '" role="menuitem">' +
          '<span class="cs-upitem__ic">' + k.ico + '</span>' +
          '<span class="cs-upitem__nm">' + k.name + '</span>' +
          '<span class="cs-upitem__hint">' + k.hint + '</span></button>';
      }).join('') + '</div>';
  }

  // ---- 输入框里的"内联图片" ----
  // 粘贴/选进来的图片在 textarea 里占一个位: {{img:0}}。发送时扫这些占位符:
  //   · images 数组按**占位符出现的顺序**收集(不是上传先后) —— 模型看到的图序 = 打字时的语序;
  //   · 占位符本身留在 prompt 里, 变成 "[图1]" / "[图2]" —— 底层 JZAgent::request(text, images)
  //     是把文字和图片拆成两个 part 发给模型的(文字一坨在前、图追加在后), 文字里没有任何
  //     线索的话模型只能按下标猜; 留个编号它至少知道"这是第几张"。
  var IMG_TOKEN_RE = /\{\{img:(\d+)\}\}/g;

  // 在光标处插入一个图片占位符(控制台 / 群聊同一个写法)
  function insertImgToken(input, index) {
    const tok = '{{img:' + index + '}}';
    const s = input.selectionStart == null ? input.value.length : input.selectionStart;
    const e = input.selectionEnd == null ? s : input.selectionEnd;
    const v = input.value;
    input.value = v.slice(0, s) + tok + v.slice(e);
    const at = s + tok.length;
    try { input.setSelectionRange(at, at); } catch (_) {}
    return tok;
  }

  // 扫正文里的 {{img:N}}: 按出现顺序取图, 占位符换成 [图N](给模型看的编号)。
  // 返回 { text, images: [dataUrl,...], missing: n }
  //   images 的顺序 = 占位符在文字里的顺序; 正文没引用到的图**丢掉**(用户删了占位符就是不要它)。
  //   missing = 引用了但图不在的个数(占位符原样留着, 不吞内容, 便于看出哪张没读出来)。
  function splitImgTokens(text, images) {
    const out = [];
    let missing = 0;
    const body = String(text == null ? '' : text).replace(IMG_TOKEN_RE, function (all, n) {
      const im = images && images[Number(n)];
      if (!im) { missing++; return all; }
      out.push(im.dataUrl || im);
      return '[图' + out.length + ']';
    });
    return { text: body, images: out, missing: missing };
  }

  // 附件 kind -> 图标 + 中文名(待发附件块 / 会话里的播放器都用这一套, 两个页面必须一致)
  function kindMeta(kind) {
    for (var i = 0; i < FILE_KINDS.length; i++) {
      if (FILE_KINDS[i].kind === kind) return { ico: FILE_KINDS[i].ico, name: FILE_KINDS[i].name };
    }
    return { ico: '📦', name: '文件' };
  }

  // 聊天输入框: 控制台(/agent) 和 群聊(/chat) 共用这一个控件。
  // 页面只给 DOM 节点 + 回调, 回车语义/输入法保护/自动增高/附图全在这里, 两边行为必然一致。
  //   o.root      整个输入区(图片拖进来落在这里)
  //   o.input     textarea; o.send 发送按钮(回车与点击走同一个 onSend)
  //   o.onSend()  发送; o.onInput() 文本变化; o.onKey(e) 先过一遍, 返回 true = 已处理(群里的 @/命令弹窗)
  //   o.file      隐藏 <input type=file multiple>(页面里写 <input id="fUp" hidden>)
  //   o.onFiles(files)  收到文件; 下拉选的 / 拖拽 / 粘贴进来的都走这里(按 MIME 自己分流)
  //   o.onDelImg(i)     待发附件条上 × 的回调
  //   o.enterToSend=false 时回车只换行(手机靠输入法/按钮发送)
  //   Enter 发送, Ctrl/Cmd+Enter 换行(两页统一; contenteditable 下浏览器默认行为不统一, 显式插换行)
  //   o.rich=true       input 是 contenteditable 富文本编辑器(控制台用, 图片是内联 chip):
  //                     改用 innerHTML / data-ph 占位, 粘贴图片由页面侧插 chip, 粘贴纯文本按纯文本插。
  function composer(o) {
    if (!o || !o.root || !o.input || !o.send) return null;
    const root = o.root, input = o.input, send = o.send;
    const rich = !!o.rich;
    const hint = o.placeholder || 'Enter 发送';
    const enterToSend = o.enterToSend !== false;
    const cap = o.maxHeight || function () { return Math.round((window.innerHeight || 800) * 0.3); };

    input.setAttribute('enterkeyhint', enterToSend ? 'send' : 'enter');
    if (!o.keepPlaceholder) {
      if (rich) input.setAttribute('data-ph', hint);
      else input.placeholder = hint;
    }

    function grow() {
      input.style.height = 'auto';
      const top = typeof cap === 'function' ? cap() : cap;
      // 下限跟 CSS min-height 走(控制台 52px / 群聊 76px / 移动端 48px)。
      // 内容没超过 min-height 时不写 inline height: spa.js 的视图 CSS 在 showView 才从
      // media="not all" 翻成 "all", composer 初始化时读到的是旧下限, 写死 inline 会把
      // 新 CSS 盖住, 直到下次输入才跳变。留空让 CSS 自己决定, 刷新后与输入后就一致。
      const min = parseFloat(getComputedStyle(input).minHeight) || 76;
      const h = Math.min(top, Math.max(min, input.scrollHeight));
      input.style.height = h > min ? h + 'px' : '';
    }
    input.addEventListener('input', function () {
      grow();
      if (o.onInput) o.onInput();
    });
    // 在光标处插一个换行, 兼容 textarea(群聊) 与 contenteditable(控制台)。
    function insertNewline() {
      if (rich) {
        // execCommand 会正确处理行尾占位 <br>, 手插单个 <br> 在行尾常被浏览器折叠
        input.focus();
        let done = false;
        try { done = document.execCommand('insertLineBreak'); } catch (e) { /* 退化到手动插 <br> */ }
        if (!done) {
          const sel = window.getSelection();
          if (sel && sel.rangeCount) {
            const r = sel.getRangeAt(0);
            r.deleteContents();
            const br = document.createElement('br');
            r.insertNode(br);
            r.setStartAfter(br); r.collapse(true);
            sel.removeAllRanges(); sel.addRange(r);
          } else {
            input.appendChild(document.createElement('br'));
          }
        }
      } else {
        const start = input.selectionStart, end = input.selectionEnd;
        input.value = input.value.slice(0, start) + '\n' + input.value.slice(end);
        input.setSelectionRange(start + 1, start + 1);
      }
      grow();
      if (o.onInput) o.onInput();
    }
    input.addEventListener('keydown', function (e) {
      // 输入法组字时的回车是"确认候选词", 不能当发送
      if (e.isComposing || e.keyCode === 229) return;
      // Ctrl/Cmd+Enter 统一换行(两页一致, 优先级高于 @/命令弹窗与发送)
      if (e.key === 'Enter' && (e.ctrlKey || e.metaKey)) {
        e.preventDefault();
        insertNewline();
        return;
      }
      if (o.onKey && o.onKey(e)) return;
      if (!enterToSend || e.key !== 'Enter' || e.shiftKey || e.ctrlKey || e.altKey || e.metaKey) return;
      e.preventDefault();
      if (!send.disabled && o.onSend) o.onSend();
    });
    send.addEventListener('click', function () { if (o.onSend) o.onSend(); });

    if (o.file) {
      o.file.addEventListener('change', function () {
        if (o.onFiles && o.file.files && o.file.files.length) o.onFiles(o.file.files);
        o.file.value = '';            // 同一个文件连选两次也要能触发 change
      });
      // ⚠ 按钮/菜单要从 o.file 往上找, 不能用 document.getElementById:
      //   单页壳(spa.js)把各视图 keep-alive 在一起, #btnUpload/#upMenu 在 DOM 里有多份
      //   (群聊一份、控制台一份…), getElementById 永远返回文档里的第一份 —— 于是在控制台
      //   点 📎, 开合的却是群聊那份菜单(藏在 hidden 视图里), 看起来就是"点了没反应"。
      //   #fUp 与 #upPick 是兄弟节点(都在 .jz-composer 里), closest('.jz-composer') 即可定位。
      const host = o.file.closest('.jz-composer') || o.file.parentNode || document;
      const menu = host.querySelector('#upMenu');
      const btn = host.querySelector('#btnUpload');
      // 老页面(整页时代)没有 .jz-composer 包裹时退化到全局查一次, 行为不变。
      const menuEl = menu || document.getElementById('upMenu');
      const btnEl = btn || document.getElementById('btnUpload');
      const closeMenu = function () {
        if (menuEl) menuEl.classList.add('hidden');
        if (btnEl) btnEl.setAttribute('aria-expanded', 'false');
      };
      if (btnEl && menuEl) {
        btnEl.addEventListener('click', function (e) {
          e.stopPropagation();
          const open = menuEl.classList.contains('hidden');
          menuEl.classList.toggle('hidden', !open);
          btnEl.setAttribute('aria-expanded', open ? 'true' : 'false');
        });
        menuEl.addEventListener('click', function (e) {
          const it = e.target && e.target.closest ? e.target.closest('[data-kind]') : null;
          if (!it) return;
          e.stopPropagation();
          o.file.setAttribute('accept', fileAcceptOf(it.dataset.kind) || '*/*');
          closeMenu();
          o.file.click();
        });
        // 点菜单外面 / Esc 都关掉(与模型下拉同款交互)
        document.addEventListener('click', function (e) {
          if (e.target && e.target.closest && e.target.closest('#upMenu, #btnUpload')) return;
          closeMenu();
        });
        document.addEventListener('keydown', function (e) { if (e.key === 'Escape') closeMenu(); });
      }
    }
    if (o.imgList && o.onDelImg) {
      o.imgList.addEventListener('click', function (e) {
        const b = e.target.closest ? e.target.closest('[data-del]') : null;
        if (b) o.onDelImg(Number(b.dataset.del));
      });
    }
    // 粘贴: 剪贴板里的图片**内联到光标处**, 不再进上方缩略图条 ——
    // 这样"这段话配哪张图"在输入时就是明确的, 发送时按出现顺序还原(见 splitImgTokens / richEditorText)。
    //   · 非 rich(textarea): o.onPasteImg(f, done) 自己插 {{img:N}} 占位符, done 只负责 grow。
    //   · rich(contenteditable): o.onPasteImg(f, done) 自己插内联 chip, done 只负责 grow;
    //     纯文本粘贴按纯文本插, 避免把外站 HTML 样式带进编辑器。
    input.addEventListener('paste', function (e) {
      const items = (e.clipboardData && e.clipboardData.items) || [];
      const files = [];
      Array.prototype.forEach.call(items, function (it) {
        if (it.kind === 'file' && /^image\//.test(it.type)) {
          const f = it.getAsFile();
          if (f) files.push(f);
        }
      });
      if (files.length && o.onFiles) {
        e.preventDefault();
        files.forEach(function (f) {
          if (!o.onPasteImg) { o.onFiles([f]); return; }
          // done 只做 grow: 占位符/chip 由页面侧 onPasteImg 自己插(修掉以前插两次的 bug)
          o.onPasteImg(f, function () { grow(); });
        });
        return;
      }
      if (rich && !o.onKey) {
        // contenteditable 纯文本粘贴: 取 text/plain, 手动插纯文本节点(外站富文本不进 DOM)
        const txt = (e.clipboardData || window.clipboardData)
          ? (e.clipboardData || window.clipboardData).getData('text/plain') : '';
        e.preventDefault();
        const sel = window.getSelection();
        if (sel && sel.rangeCount) {
          const r = sel.getRangeAt(0);
          r.deleteContents();
          const node = document.createTextNode(txt);
          r.insertNode(node);
          r.setStartAfter(node); r.collapse(true);
          sel.removeAllRanges(); sel.addRange(r);
        } else {
          input.appendChild(document.createTextNode(txt));
        }
        grow();
        if (o.onInput) o.onInput();
      }
    });
    root.addEventListener('dragover', function (e) { e.preventDefault(); });
    root.addEventListener('drop', function (e) {
      const files = e.dataTransfer && e.dataTransfer.files;
      if (files && files.length && o.onFiles) { e.preventDefault(); o.onFiles(files); }
    });
    grow();
    return {
      root: root, input: input, send: send,
      grow: grow,
      clear: function () {
        if (rich) input.innerHTML = ''; else input.value = '';
        grow();
      },
      focus: function () { input.focus(); },
      placeholder: function (s) {
        if (rich) input.setAttribute('data-ph', s || hint); else input.placeholder = s || hint;
      },
      disabled: function (v) { input.disabled = !!v; send.disabled = !!v; }
    };
  }

  // 小图标: 和控制台侧栏标题栏(index.html .ag-side__hd)里那三个是同一套 path,
  // 返回完整 <svg> 字符串, 直接塞进按钮的 innerHTML。
  const ICON_PATH = {
    newFile: '<path d="M9.4 1.9H5A1.2 1.2 0 0 0 3.8 3.1v9.8A1.2 1.2 0 0 0 5 14.1h6a1.2 1.2 0 0 0 1.2-1.2V5.1z"/>' +
      '<path d="M9.4 1.9v3.2h3.2"/><path d="M8 7.7v3.1M6.5 9.25h3"/>',
    newDir: '<path d="M2 4.7a1.2 1.2 0 0 1 1.2-1.2h2.5l1.2 1.4h5.9A1.2 1.2 0 0 1 14 6.1v5.7a1.2 1.2 0 0 1-1.2 1.2H3.2A1.2 1.2 0 0 1 2 11.8z"/>' +
      '<path d="M8 7.5v3M6.5 9h3"/>',
    refresh: '<path d="M13.4 8a5.4 5.4 0 1 1-1.6-3.8"/><path d="M13.6 2.1v3h-3"/>',
    upload: '<path d="M8 11.2V3.4"/><path d="M4.9 6.5 8 3.4l3.1 3.1"/>' +
      '<path d="M2.6 10.4v2.2a1.2 1.2 0 0 0 1.2 1.2h8.4a1.2 1.2 0 0 0 1.2-1.2v-2.2"/>',
    collapse: '<rect x="2.3" y="3.6" width="11.4" height="8.8" rx="1.4"/><path d="M5.4 8h5.2"/>'
  };

  function icon(name) {
    const p = ICON_PATH[name];
    if (!p) return '';
    return '<svg viewBox="0 0 16 16" width="15" height="15" fill="none" stroke="currentColor" ' +
      'stroke-width="1.2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">' +
      p + '</svg>';
  }

  // 可拖的分隔条(调列宽)，控制台 / 群聊 / 管理台共用:
  // 拖的时候写 CSS 变量, 松手存 localStorage, 双击清掉回默认。
  //   o.bar    分隔条元素
  //   o.host   写变量的元素(通常是 #layout)
  //   o.cssVar 变量名, 如 '--chat-side-w'
  //   o.target 被拖的那一列(取实时宽度当起点)
  //   o.side   'left' = 条在列的右边(右拖变宽, 默认) | 'right' = 在列的左边(左拖变宽)
  //   o.min/o.max 像素上下限
  //   o.key    localStorage 键
  function splitter(o) {
    const bar = o.bar, host = o.host;
    if (!bar || !host) return;
    const key = o.key || '';
    const min = o.min || 160;
    const max = o.max || 560;
    const side = o.side === 'right' ? 'right' : 'left';
    const clamp = function (w) {
      return Math.max(min, Math.min(max, Math.min(w, Math.floor(window.innerWidth * 0.6))));
    };
    const apply = function (w) { host.style.setProperty(o.cssVar, Math.round(w) + 'px'); };
    const current = function () {
      return parseInt(getComputedStyle(host).getPropertyValue(o.cssVar), 10) || 0;
    };

    if (key) {
      try {
        const v = parseInt(localStorage.getItem(key) || '', 10);
        if (v > 0) apply(clamp(v));            // 上次拖到的宽度
      } catch (e) {}
    }

    let dragging = false, startX = 0, startW = 0, pid = null;
    bar.addEventListener('pointerdown', function (e) {
      if (e.button != null && e.button !== 0) return;
      dragging = true; pid = e.pointerId;
      startX = e.clientX;
      startW = (o.target && o.target.getBoundingClientRect().width) || current();
      bar.classList.add('is-drag');
      document.body.classList.add('is-col-resize');
      try { bar.setPointerCapture(e.pointerId); } catch (err) {}
      e.preventDefault();
    });
    bar.addEventListener('pointermove', function (e) {
      if (!dragging) return;
      const dx = e.clientX - startX;
      apply(clamp(startW + (side === 'left' ? dx : -dx)));
    });
    const endDrag = function () {
      if (!dragging) return;
      dragging = false;
      bar.classList.remove('is-drag');
      document.body.classList.remove('is-col-resize');
      if (key) {
        const w = Math.round(current());
        try { if (w) localStorage.setItem(key, String(w)); } catch (e) {}
      }
      if (pid != null) {
        try { bar.releasePointerCapture(pid); } catch (err) {}
        pid = null;
      }
    };
    bar.addEventListener('pointerup', endDrag);
    bar.addEventListener('pointercancel', endDrag);
    bar.addEventListener('dblclick', function () {     // 双击 = 回到默认宽度
      host.style.removeProperty(o.cssVar);
      if (key) { try { localStorage.removeItem(key); } catch (e) {} }
    });
  }

  // 标准 Markdown 渲染: 本地 vendored markdown-it (CommonMark + GFM 表格/列表/删除线等),
  // 群聊与控制台共用这一套, 不再各自维护手写正则。模型输出不可信: html:false 转义原始 HTML,
  // 且 markdown-it 默认拦 javascript:/data: 等危险链接; linkify 让裸 URL 可点。
  // KaTeX 数学用 markdown-it 插件处理(块级 $$...$$ / 行内 $...$), 避开代码块里的 $ 误判,
  // trust:false 防注入; 未加载 katex 时原样回落。
  function mathHtml(tex, display) {
    if (!window.katex || typeof katex.renderToString !== 'function')
      return esc(display ? '$$' + tex + '$$' : '$' + tex + '$');
    try {
      const html = katex.renderToString(tex, {
        displayMode: !!display,
        throwOnError: false,
        trust: false,
        strict: 'ignore'
      });
      return display ? '<div class="jz-math">' + html + '</div>' : html;
    } catch (e) {
      return esc(display ? '$$' + tex + '$$' : '$' + tex + '$');
    }
  }
  function mathPlugin(mdEngine) {
    // 块级 $$ 独占一行
    mdEngine.block.ruler.before('fence', 'jz_math_block', function (state, startLine, endLine, silent) {
      const pos = state.bMarks[startLine] + state.tShift[startLine];
      const line = state.src.slice(pos, state.eMarks[startLine]);
      if (line.trim() !== '$$') return false;
      let next = startLine + 1;
      for (; next < endLine; next++) {
        const p = state.bMarks[next] + state.tShift[next];
        if (state.src.slice(p, state.eMarks[next]).trim() === '$$') break;
      }
      if (next >= endLine) return false;
      if (silent) return true;
      const tok = state.push('jz_math_block', '', 0);
      tok.content = state.getLines(startLine + 1, next, 0, false);
      tok.map = [startLine, next + 1];
      state.line = next + 1;
      return true;
    });
    mdEngine.renderer.rules.jz_math_block = function (tokens, idx) {
      return mathHtml(tokens[idx].content, true);
    };
    // 行内 $...$ (含同行的 $$...$$), 不跨行
    mdEngine.inline.ruler.before('escape', 'jz_math_inline', function (state, silent) {
      const pos = state.pos, src = state.src;
      if (src.charCodeAt(pos) !== 36) return false;
      const display = src.charCodeAt(pos + 1) === 36;
      const dollar = display ? 2 : 1, start = pos + dollar;
      let end = -1;
      for (let i = start; i < src.length; i++) {
        const c = src.charCodeAt(i);
        if (c === 10) break;                       // 不跨行
        if (c === 92) { i++; continue; }           // 跳过反斜杠转义
        if (c === 36 && (!display || src.charCodeAt(i + 1) === 36)) { end = i; break; }
      }
      if (end <= start) return false;
      if (!silent) {
        const tok = state.push('jz_math_inline', '', 0);
        tok.content = src.slice(start, end);
        tok.display = display;
      }
      state.pos = end + dollar;
      return true;
    });
    mdEngine.renderer.rules.jz_math_inline = function (tokens, idx) {
      return mathHtml(tokens[idx].content, tokens[idx].display);
    };
  }
  const MD_ENGINES = {};
  function mdEngine(codeClass) {
    if (MD_ENGINES[codeClass]) return MD_ENGINES[codeClass];
    if (typeof window.markdownit !== 'function') return null;
    const e = window.markdownit({ html: false, linkify: true, breaks: true, typographer: false });
    // 代码块沿用各自视图的既有 class, 保持高亮/配色样式不变
    e.renderer.rules.fence = function (tokens, idx) {
      const t = tokens[idx];
      const lang = (t.info || '').trim().split(/\s+/)[0];
      return '<pre class="' + codeClass + '"><code' + (lang ? ' class="language-' + esc(lang) + '"' : '')
        + '>' + esc(t.content.replace(/\n$/, '')) + '</code></pre>';
    };
    // 链接一律新标签页打开: 标准 <a href> 默认当前页, 站内 /space 链接会把 SPA 冲掉
    const linkOpen = e.renderer.rules.link_open ||
      function (tokens, idx, options, env, self) { return self.renderToken(tokens, idx, options); };
    e.renderer.rules.link_open = function (tokens, idx, options, env, self) {
      const t = tokens[idx];
      t.attrSet('target', '_blank');
      t.attrSet('rel', 'noopener noreferrer');
      return linkOpen(tokens, idx, options, env, self);
    };
    mathPlugin(e);
    MD_ENGINES[codeClass] = e;
    return e;
  }
  function mdHtml(s, codeClass) {
    const e = mdEngine(codeClass || 'jz-code');
    if (!e) return esc(String(s == null ? '' : s));
    return e.render(String(s == null ? '' : s).replace(/\r\n?/g, '\n'));
  }
  function md(s) { return mdHtml(s, 'jz-code'); }

  // 从正文里抽站内页面链接(/space/*.html), 给群聊渲染 iframe 预览卡片。
  // 纯呈现逻辑: 文件本身就在群空间里(agent 用 file_sync 推上去), 链接由 agent 按提示词
  // 给的绝对前缀写进回复; 前端拿同一段文本再取一次即可, 服务端不参与解析/改写。
  // ⚠ 只预览本站页面: 绝对地址的 host 必须与当前页面一致。外部站点哪怕路径也长成
  //   /space/x.html 也不渲染 —— 不然等于给第三方页面在群里开一张同款预览卡。
  function pageLinks(s) {
    const out = [];
    const seen = {};
    // 代码块里的 URL 不算(模型常把链接写进示例命令)。掩码要等长(只把非换行替换成空格),
    // 否则 m.index 与原文错位, 卡片就插不到对应那一行的上面。
    const text = String(s == null ? '' : s).replace(/```[\s\S]*?```/g, function (b) {
      return b.replace(/[^\n]/g, ' ');
    });
    const re = /(?:https?:\/\/|\/space\/)[^\s<>"'`\u3000-\u303f\u4e00-\u9fff\uff00-\uffef]+/g;
    let m;
    while ((m = re.exec(text)) !== null) {
      // 去掉 query/fragment / 句末标点再判重(同一页带锚点只出一张卡片)
      let url = m[0].replace(/[?#].*$/, '').replace(/[.,;:!?)\]}]+$/, '');
      if (/^https?:\/\//i.test(url)) {
        let u = null;
        try { u = new URL(url); } catch (e) { continue; }
        if (u.host !== location.host) continue;   // 外部域名: 不预览
        url = u.pathname;
      }
      if (!/^\/space\//.test(url) || !/\.html?$/i.test(url) || seen[url]) continue;
      seen[url] = 1;
      // at: 链接在原文里的起始下标(卡片按它插到"这一行"上面); len: 原文匹配长度
      out.push({ url: url, title: url.slice(url.lastIndexOf('/') + 1) || '页面预览',
        at: m.index, len: m[0].length });
    }
    return out;
  }

  // Esc 关闭手写的 div 弹窗(chat.js / manage.js 的 <div class="jz-dialog" hidden>):
  // 原生 <dialog> showModal() 打开时 Esc 由浏览器处理(cancel/close), 这里不能去 close 它们 ——
  // 否则不可关的告警(dismissible:false, 靠 preventDefault(cancel) 守住)会被这里强关。
  document.addEventListener('keydown', function (e) {
    if (e.key !== 'Escape' || e.defaultPrevented) return;
    const nodes = document.querySelectorAll('.jz-dialog:not(dialog):not([hidden])');
    let top = null;
    for (let i = nodes.length - 1; i >= 0; i--) {
      if (nodes[i].getClientRects().length) { top = nodes[i]; break; }
    }
    if (!top) return;
    e.preventDefault();
    top.hidden = true;
  });

  return { api: api, esc: esc, fmtTime: fmtTime, fmtDuration: fmtDuration, toast: toast, md: md, mdHtml: mdHtml, pageLinks: pageLinks,
    fileMenuHtml: fileMenuHtml, fileAcceptOf: fileAcceptOf, FILE_KINDS: FILE_KINDS,
    kindMeta: kindMeta,
    splitImgTokens: splitImgTokens, insertImgToken: insertImgToken,
    fileRow: fileRow, composer: composer, icon: icon, splitter: splitter,
    sessionKicked: sessionKicked, authFail: authFail, loginUrl: loginUrl };
})();
