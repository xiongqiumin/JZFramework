// 登录页: 用户名 + 密码换一条随机会话 token; 服务端写 cookie(jz_user), 之后靠它免登陆。
(function () {
  'use strict';

  const form = document.getElementById('loginForm');
  const nameInput = document.getElementById('name');
  const pwInput = document.getElementById('password');
  const errBox = document.getElementById('err');
  const btn = document.getElementById('submitBtn');

  function showErr(msg) {
    errBox.classList.remove('is-note');
    errBox.textContent = msg || '';
  }

  // 被顶号/改密/删号后被送回登录页: 说清"为什么掉线"(橙色提示, 不是登录失败的红字)。
  // spa.js 启动时若 401 带 reason=revoked 会留一个 sessionStorage 标记, 这里读完即清。
  var KICKED_NOTE = '账号已在别处登录，当前设备已退出，请重新登录';
  var kickedFlag = false;
  try {
    kickedFlag = sessionStorage.getItem('jz.kicked') === '1';
    sessionStorage.removeItem('jz.kicked');
  } catch (e) { /* 隐私模式 */ }
  function showNote(msg) {
    errBox.classList.add('is-note');
    errBox.textContent = msg || '';
  }

  // /site/... 这类页面未登录会 302 到 /login?next=..., 登录后回跳;
  // 只接受站内绝对路径, 避免 ?next=//evil.com 变成开放重定向。
  function safeNext() {
    const next = new URLSearchParams(location.search).get('next') || '';
    return next.charAt(0) === '/' && next.charAt(1) !== '/' ? next : '';
  }
  // 落地页: 有 ?next= 回跳, 否则回 '/' —— 主页由 server 的 onDashboard 决定
  // (已登录 → 桌面给 chat.html / 手机管理员给 mobile.html, 未登录 → 302 /login)。
  // ⚠ 只有当 '/' 不归本服务时(例如 www/IP 的路径式兜底入口, '/' 是官网静态页)才需要
  //   显式给 next —— 那种情况由部署层解决(nginx 给 /login 补 next=/chat), 不在前端写死主页。
  function landing(me) {
    return safeNext() || '/';
  }

  // 已经登录过: 直接按角色跳走, 不用再输一次
  fetch('/api/auth/me', { credentials: 'same-origin', cache: 'no-store' })
    .then(function (r) {
      if (r.ok) return r.json();
      return r.json().catch(function () { return {}; }).then(function (j) {
        // 401 有两种: 没登录过(正常, 什么都不说) / 带着已失效的 token(被顶号、改密、删号)。
        // 后者要在表单上方说明一句 —— 否则用户只会看到"莫名其妙又回到登录页"。
        if (kickedFlag || (j && j.reason === 'revoked')) showNote(KICKED_NOTE);
        return null;
      });
    })
    .then(function (me) {
      if (!me) return;
      location.replace(landing(me));
    })
    .catch(function () {});

  form.addEventListener('submit', function (e) {
    e.preventDefault();
    const name = (nameInput.value || '').trim();
    const password = pwInput.value || '';
    if (!name || !password) {
      showErr('请输入用户名和密码');
      (!name ? nameInput : pwInput).focus();
      return;
    }
    showErr('');
    btn.disabled = true;
    btn.textContent = '登录中…';

    fetch('/api/auth/login', {
      method: 'POST',
      credentials: 'same-origin',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ name: name, password: password })
    }).then(function (r) {
      return r.json().catch(function () { return {}; }).then(function (j) {
        return { ok: r.ok, status: r.status, j: j };
      });
    }).then(function (res) {
      if (!res.ok) {
        btn.disabled = false;
        btn.textContent = '登录';
        if (res.status === 429) {
          showErr(res.j.error || '尝试次数过多, 请稍后再试');
        } else {
          showErr(res.j.error || ('登录失败 (HTTP ' + res.status + ')'));
        }
        return;
      }
      location.replace(landing(res.j));
    }).catch(function (err) {
      btn.disabled = false;
      btn.textContent = '登录';
      showErr('网络错误: ' + err);
    });
  });
})();
