// 注册页: 邀请链接里带 code, 填名字 + 两次密码建号并直接登录。
(function () {
  'use strict';

  const form = document.getElementById('regForm');
  const nameInput = document.getElementById('name');
  const pwInput = document.getElementById('password');
  const pwConfirmInput = document.getElementById('passwordConfirm');
  const errBox = document.getElementById('err');
  const btn = document.getElementById('submitBtn');
  const code = new URLSearchParams(location.search).get('invite') || '';

  function showErr(msg) { errBox.textContent = msg || ''; }

  if (!code) {
    showErr('这个地址缺少邀请码。请让管理员在「管理后台 · 用户」里生成一条邀请链接。');
    btn.disabled = true;
    btn.textContent = '需要邀请链接';
    return;
  }

  form.addEventListener('submit', function (e) {
    e.preventDefault();
    const name = (nameInput.value || '').trim();
    const password = pwInput.value || '';
    if (!name) { showErr('请填写名字'); nameInput.focus(); return; }
    if (password.length < 6) { showErr('密码至少 6 位'); pwInput.focus(); return; }
    if (password !== (pwConfirmInput.value || '')) {
      showErr('两次输入的密码不一致'); pwConfirmInput.focus(); return;
    }

    showErr('');
    btn.disabled = true;
    btn.textContent = '创建中…';

    fetch('/api/auth/register', {
      method: 'POST',
      credentials: 'same-origin',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ code: code, name: name, password: password })
    }).then(function (r) {
      return r.json().catch(function () { return {}; }).then(function (j) {
        return { ok: r.ok, status: r.status, j: j };
      });
    }).then(function (res) {
      if (!res.ok) {
        btn.disabled = false;
        btn.textContent = '创建账号并进入';
        showErr(res.j.error || ('注册失败 (HTTP ' + res.status + ')'));
        return;
      }
      // 与 login.js 同一套落地规则: 有 ?next= 回跳(路径式兜底入口由 nginx 补 next=/chat), 否则回 '/'
      var next = new URLSearchParams(location.search).get('next') || '';
      var okNext = next.charAt(0) === '/' && next.charAt(1) !== '/' ? next : '';
      location.replace(okNext || '/');
    }).catch(function (err) {
      btn.disabled = false;
      btn.textContent = '创建账号并进入';
      showErr('网络错误: ' + err);
    });
  });
})();
