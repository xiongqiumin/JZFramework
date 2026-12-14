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

  function ensureKickedCss() {
    if (document.getElementById('jz-kicked-css')) return;
    var st = document.createElement('style');
    st.id = 'jz-kicked-css';
    st.textContent = [
      '.jz-kicked{position:fixed;inset:0;z-index:2147483000;display:flex;',
      'align-items:center;justify-content:center;padding:24px;',
      'background:rgba(23,26,31,.55);-webkit-backdrop-filter:blur(3px);backdrop-filter:blur(3px)}',
      '.jz-kicked__box{width:min(420px,100%);box-sizing:border-box;padding:26px 24px 20px;',
      'border-radius:14px;background:var(--jz-panel,#fff);color:var(--jz-text,#1f2328);',
      'box-shadow:0 20px 52px rgba(0,0,0,.28);',
      'font:14px/1.6 system-ui,-apple-system,"Segoe UI",sans-serif}',
      '.jz-kicked__ico{display:flex;align-items:center;justify-content:center;width:40px;height:40px;',
      'border-radius:50%;margin-bottom:12px;font-size:20px;font-weight:700;',
      'background:var(--jz-warn-weak,#fff4e0);color:var(--jz-warn,#a86400)}',
      '.jz-kicked__t{margin:0 0 6px;font-size:16px;font-weight:600}',
      '.jz-kicked__d{margin:0 0 18px;font-size:13px;color:var(--jz-muted,#6b7280)}',
      '.jz-kicked__btn{display:block;width:100%;padding:10px 14px;border:0;border-radius:8px;',
      'cursor:pointer;font:inherit;font-weight:600;color:#fff;background:var(--jz-accent,#2f6fed)}',
      '.jz-kicked__btn:hover{background:var(--jz-accent-2,#1f5bd0)}',
      '.jz-kicked__btn:focus-visible{outline:2px solid var(--jz-accent,#2f6fed);outline-offset:2px}',
      'body.jz-kicked-open{overflow:hidden}'
    ].join('');
    document.head.appendChild(st);
  }

  // 同一页只弹一次(长连推帧 + 随后某个请求 401 会各来一次)
  function sessionKicked(reason) {
    if (kickedShown) return;
    kickedShown = true;
    // SSE 建连时服务端发现根本没带 token(会话已过期/被清), 直接去登录页, 不弹"被顶号"遮罩
    if (reason === 'none') { location.replace(loginUrl()); return; }
    var byPassword = reason === 'password_changed';
    // 已打开的对话框(showModal 的 <dialog> 在 top layer)会盖住普通遮罩 —— 直接关掉
    var opened = document.querySelectorAll('dialog[open], .jz-dialog:not([hidden])');
    for (var i = 0; i < opened.length; i++) {
      try {
        if (opened[i].tagName === 'DIALOG' && typeof opened[i].close === 'function') opened[i].close();
        else opened[i].hidden = true;
      } catch (_) {}
    }
    ensureKickedCss();
    var box = document.createElement('div');
    box.className = 'jz-kicked';
    box.setAttribute('role', 'alertdialog');
    box.setAttribute('aria-modal', 'true');
    box.setAttribute('aria-labelledby', 'jz-kicked-t');
    box.innerHTML =
      '<div class="jz-kicked__box">' +
        '<div class="jz-kicked__ico" aria-hidden="true">!</div>' +
        '<h2 class="jz-kicked__t" id="jz-kicked-t">' +
          (byPassword ? '密码已修改' : '账号已在别处登录') + '</h2>' +
        '<p class="jz-kicked__d">' +
          (byPassword ? '当前设备已退出登录，请使用新密码重新登录。'
                      : '当前设备已退出登录，页面不再更新。如果不是你本人的操作，请立即修改密码。') +
        '</p>' +
        '<button type="button" class="jz-kicked__btn">重新登录</button>' +
      '</div>';
    document.body.appendChild(box);
    document.body.classList.add('jz-kicked-open');
    var btn = box.querySelector('.jz-kicked__btn');
    btn.addEventListener('click', function () { location.replace(loginUrl()); });
    btn.focus();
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

  function toast(text, kind) {
    // 优先用共享 UI 框架的实现; 群聊/后台页没引 jz-ui.js 时按同一套 DOM 结构兜底,
    // 否则裸 .jz-toast 是普通块级元素, 会横向铺满整个 body。
    if (window.JzUI && typeof JzUI.toast === 'function') {
      JzUI.toast(text, kind, 2600);
      return;
    }
    let host = document.getElementById('jz-toasts');
    if (!host) {
      host = document.createElement('div');
      host.id = 'jz-toasts';
      host.setAttribute('role', 'status');
      host.setAttribute('aria-live', 'polite');
      document.body.appendChild(host);
    }
    while (host.children.length >= 3) host.removeChild(host.firstChild);
    const item = document.createElement('div');
    item.className = 'jz-toast' + (kind ? ' jz-toast--' + kind : '');
    item.textContent = text;
    host.appendChild(item);
    setTimeout(function () {
      if (item.parentNode) item.parentNode.removeChild(item);
    }, 2600);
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

  // 聊天输入框: 控制台(/agent) 和 群聊(/chat) 共用这一个控件。
  // 页面只给 DOM 节点 + 回调, 回车语义/输入法保护/自动增高/附图全在这里, 两边行为必然一致。
  //   o.root      整个输入区(图片拖进来落在这里)
  //   o.input     textarea; o.send 发送按钮(回车与点击走同一个 onSend)
  //   o.onSend()  发送; o.onInput() 文本变化; o.onKey(e) 先过一遍, 返回 true = 已处理(群里的 @/命令弹窗)
  //   o.imgBtn/o.file/o.imgList + o.onFiles(files)/o.onDelImg(i) 附图三件套(可选)
  //   o.enterToSend=false 时回车只换行(手机靠输入法/按钮发送)
  function composer(o) {
    if (!o || !o.root || !o.input || !o.send) return null;
    const root = o.root, input = o.input, send = o.send;
    const hint = o.placeholder || 'Enter 发送 / Shift+Enter 换行';
    const enterToSend = o.enterToSend !== false;
    const cap = o.maxHeight || function () { return Math.round((window.innerHeight || 800) * 0.3); };

    input.setAttribute('enterkeyhint', enterToSend ? 'send' : 'enter');
    if (!o.keepPlaceholder) input.placeholder = hint;

    function grow() {
      input.style.height = 'auto';
      const top = typeof cap === 'function' ? cap() : cap;
      input.style.height = Math.min(top, Math.max(76, input.scrollHeight)) + 'px';
    }
    input.addEventListener('input', function () {
      grow();
      if (o.onInput) o.onInput();
    });
    input.addEventListener('keydown', function (e) {
      // 输入法组字时的回车是"确认候选词", 不能当发送
      if (e.isComposing || e.keyCode === 229) return;
      if (o.onKey && o.onKey(e)) return;
      if (!enterToSend || e.key !== 'Enter' || e.shiftKey || e.ctrlKey || e.altKey || e.metaKey) return;
      e.preventDefault();
      if (!send.disabled && o.onSend) o.onSend();
    });
    send.addEventListener('click', function () { if (o.onSend) o.onSend(); });

    if (o.imgBtn && o.file) {
      o.imgBtn.addEventListener('click', function () { o.file.click(); });
      o.file.addEventListener('change', function () {
        if (o.onFiles && o.file.files && o.file.files.length) o.onFiles(o.file.files);
        o.file.value = '';            // 同一张图连选两次也要能触发 change
      });
      if (o.imgList) {
        o.imgList.addEventListener('click', function (e) {
          const b = e.target.closest ? e.target.closest('[data-del]') : null;
          if (b && o.onDelImg) o.onDelImg(Number(b.dataset.del));
        });
      }
      input.addEventListener('paste', function (e) {
        const items = (e.clipboardData && e.clipboardData.items) || [];
        const files = [];
        Array.prototype.forEach.call(items, function (it) {
          if (it.kind === 'file' && /^image\//.test(it.type)) {
            const f = it.getAsFile();
            if (f) files.push(f);
          }
        });
        if (files.length && o.onFiles) { e.preventDefault(); o.onFiles(files); }
      });
      root.addEventListener('dragover', function (e) { e.preventDefault(); });
      root.addEventListener('drop', function (e) {
        const files = e.dataTransfer && e.dataTransfer.files;
        if (files && files.length && o.onFiles) { e.preventDefault(); o.onFiles(files); }
      });
    }
    grow();
    return {
      root: root, input: input, send: send,
      grow: grow,
      clear: function () { input.value = ''; grow(); },
      focus: function () { input.focus(); },
      placeholder: function (s) { input.placeholder = s || hint; },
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

  // 极简 markdown: 代码块 / 行内代码 / 粗体 / 链接 / 裸 URL / 换行。
  // 群聊里没必要上完整解析器, 但链接必须能被点(体验页快照就靠它)。
  // 裸 URL 也要转: 模型经常直接吐 http://... 而不是 [文字](http://...), 不转就只能看不能点。
  function md(s) {
    const blocks = [];
    const anchors = [];
    let text = String(s == null ? '' : s);
    text = text.replace(/```([\s\S]*?)```/g, function (_, code) {
      blocks.push('<pre class="jz-code">' + esc(code.replace(/^\w*\n/, '')) + '</pre>');
      return '\u0000' + (blocks.length - 1) + '\u0000';
    });
    text = esc(text);
    text = text.replace(/`([^`]+)`/g, '<code>$1</code>');
    text = text.replace(/\*\*([^*]+)\*\*/g, '<strong>$1</strong>');
    // markdown 链接先占位: 否则下一步会把 href 里的 URL 再包一层 <a>
    text = text.replace(/\[([^\]]*)\]\(([^)\s]+)\)/g, function (_, label, href) {
      const safe = /^(https?:\/\/|\/)/.test(href) ? href : '#';
      anchors.push('<a href="' + safe + '" target="_blank" rel="noopener">' + label + '</a>');
      return '\u0000L' + (anchors.length - 1) + '\u0000';
    });
    // 裸 URL: 排除中文/全角标点(URL 后面常紧跟"。"或"、"), 结尾的英文句读剥回文本
    text = text.replace(/\bhttps?:\/\/[^\s<>"'`\u3000-\u303f\u4e00-\u9fff\uff00-\uffef]+/g, function (url) {
      const m = url.match(/[.,;:!?)\]}]+$/);
      const tail = m ? m[0] : '';
      const href = tail ? url.slice(0, -tail.length) : url;
      return '<a href="' + href + '" target="_blank" rel="noopener">' + href + '</a>' + tail;
    });
    text = text.replace(/\n/g, '<br>');
    text = text.replace(/\u0000(\d+)\u0000/g, function (_, i) { return blocks[+i]; });
    text = text.replace(/\u0000L(\d+)\u0000/g, function (_, i) { return anchors[+i]; });
    return text;
  }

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

  // Esc 关闭最上层的弹窗:
  //   · 原生 <dialog> 用 showModal() 打开时浏览器自己会关(还会发 cancel), 这里不冲突;
  //   · show() / 非模态, 以及 chat.js / manage.js 用 <div class="jz-dialog" hidden> 手写的
  //     弹窗, 浏览器不会管 —— 统一在这里兜住(看得见的最上面那个关掉)。
  document.addEventListener('keydown', function (e) {
    if (e.key !== 'Escape' || e.defaultPrevented) return;
    const nodes = document.querySelectorAll('dialog.jz-dialog[open], .jz-dialog:not([hidden])');
    let top = null;
    for (let i = nodes.length - 1; i >= 0; i--) {
      if (nodes[i].getClientRects().length) { top = nodes[i]; break; }
    }
    if (!top) return;
    e.preventDefault();
    if (top.tagName === 'DIALOG' && typeof top.close === 'function') top.close();
    else top.hidden = true;
  });

  return { api: api, esc: esc, fmtTime: fmtTime, toast: toast, md: md, pageLinks: pageLinks,
    fileRow: fileRow, composer: composer, icon: icon, splitter: splitter,
    sessionKicked: sessionKicked, authFail: authFail, loginUrl: loginUrl };
})();
