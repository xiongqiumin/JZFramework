// 群聊页 / 后台页共用的小工具(不引框架、不打包)
window.JZ = (function () {
  'use strict';

  // 401 统一跳登录: 所有接口都走这里, 避免每个调用点各写一次
  function api(path, opts) {
    opts = opts || {};
    opts.credentials = 'same-origin';
    if (opts.body && typeof opts.body !== 'string') {
      opts.headers = Object.assign({ 'Content-Type': 'application/json' }, opts.headers || {});
      opts.body = JSON.stringify(opts.body);
    }
    return fetch(path, opts).then(function (r) {
      if (r.status === 401) {
        location.replace('/login');
        throw new Error('未登录');
      }
      return r.json().catch(function () { return {}; })
        .then(function (j) {
          if (!r.ok) throw new Error(j.error || ('HTTP ' + r.status));
          return j;
        });
    });
  }

  // 浏览器后退可能从 bfcache 恢复整页(此时不会重新请求 HTML, JZ.api 也不会被调用)。
  // 恢复时探一次会话, 已退出就立刻踢回登录页, 避免看到退出前的旧数据。
  window.addEventListener('pageshow', function (e) {
    if (!e.persisted) return;
    fetch('/api/auth/me', { credentials: 'same-origin', cache: 'no-store' })
      .then(function (r) {
        if (r.status === 401) location.replace('/login');
      })
      .catch(function () { location.replace('/login'); });
  });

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

  // 从正文里抽站内页面链接(/space/*.html), 给群聊渲染 iframe 快照卡片。
  // 纯呈现逻辑: 文件本身就在群空间里(agent 用 file_sync 推上去), 链接由 agent 按提示词
  // 给的绝对前缀写进回复; 前端拿同一段文本再取一次即可, 服务端不参与解析/改写。
  function pageLinks(s) {
    const out = [];
    const seen = {};
    // 代码块里的 URL 不算(模型常把链接写进示例命令)
    const text = String(s == null ? '' : s).replace(/```[\s\S]*?```/g, ' ');
    const re = /\/space\/[^\s<>"'`\u3000-\u303f\u4e00-\u9fff\uff00-\uffef]+/g;
    let m;
    while ((m = re.exec(text)) !== null) {
      // 只认页面文件; 去掉 query/fragment 再判重(同一页带锚点只出一张卡片)
      const url = m[0].replace(/[?#].*$/, '');
      if (!/\.html?$/i.test(url) || seen[url]) continue;
      seen[url] = 1;
      out.push({ url: url, title: url.slice(url.lastIndexOf('/') + 1) || '页面快照' });
    }
    return out;
  }

  return { api: api, esc: esc, fmtTime: fmtTime, toast: toast, md: md, pageLinks: pageLinks };
})();
