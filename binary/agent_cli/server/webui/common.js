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

  let toastTimer = null;
  function toast(text, kind) {
    let el = document.getElementById('jzToast');
    if (!el) {
      el = document.createElement('div');
      el.id = 'jzToast';
      el.className = 'jz-toast';
      document.body.appendChild(el);
    }
    el.className = 'jz-toast' + (kind ? ' jz-toast--' + kind : '');
    el.textContent = text;
    el.classList.add('is-show');
    clearTimeout(toastTimer);
    toastTimer = setTimeout(function () { el.classList.remove('is-show'); }, 2600);
  }

  // 极简 markdown: 代码块 / 行内代码 / 粗体 / 链接 / 换行。
  // 群聊里没必要上完整解析器, 但链接必须能被点(体验页快照就靠它)。
  function md(s) {
    const blocks = [];
    let text = String(s == null ? '' : s);
    text = text.replace(/```([\s\S]*?)```/g, function (_, code) {
      blocks.push('<pre class="jz-code">' + esc(code.replace(/^\w*\n/, '')) + '</pre>');
      return '\u0000' + (blocks.length - 1) + '\u0000';
    });
    text = esc(text);
    text = text.replace(/`([^`]+)`/g, '<code>$1</code>');
    text = text.replace(/\*\*([^*]+)\*\*/g, '<strong>$1</strong>');
    text = text.replace(/\[([^\]]*)\]\(([^)\s]+)\)/g, function (_, label, href) {
      const safe = /^(https?:\/\/|\/)/.test(href) ? href : '#';
      return '<a href="' + safe + '" target="_blank" rel="noopener">' + label + '</a>';
    });
    text = text.replace(/\n/g, '<br>');
    text = text.replace(/\u0000(\d+)\u0000/g, function (_, i) { return blocks[+i]; });
    return text;
  }

  return { api: api, esc: esc, fmtTime: fmtTime, toast: toast, md: md };
})();
