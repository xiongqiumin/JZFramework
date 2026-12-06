// 登录页: token 就是凭据, 登录成功后服务端写 cookie(jz_user), 之后靠它免登陆。
(function () {
  'use strict';

  const form = document.getElementById('loginForm');
  const input = document.getElementById('token');
  const errBox = document.getElementById('err');
  const btn = document.getElementById('submitBtn');

  function showErr(msg) {
    errBox.textContent = msg || '';
  }

  // 已经登录过: 直接按角色跳走, 不用再输一次
  fetch('/api/auth/me', { credentials: 'same-origin' })
    .then(function (r) { return r.ok ? r.json() : null; })
    .then(function (me) {
      if (!me) return;
      location.replace(me.role === 'admin' ? '/manage' : '/chat');
    })
    .catch(function () {});

  form.addEventListener('submit', function (e) {
    e.preventDefault();
    const token = (input.value || '').trim();
    if (!token) {
      showErr('请输入 token');
      input.focus();
      return;
    }
    showErr('');
    btn.disabled = true;
    btn.textContent = '登录中…';

    fetch('/api/auth/login', {
      method: 'POST',
      credentials: 'same-origin',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ token: token })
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
      location.replace(res.j.role === 'admin' ? '/manage' : '/chat');
    }).catch(function (err) {
      btn.disabled = false;
      btn.textContent = '登录';
      showErr('网络错误: ' + err);
    });
  });
})();
