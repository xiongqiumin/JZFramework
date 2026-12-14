/* ===========================================================================
   site-header.js —— 统一页头的角色/当前项/退出/改密
   页面只放静态骨架; 这里按 /api/auth/me 控制管理员入口、用户名、退出和改密弹窗。
   =========================================================================== */
(function () {
  'use strict';

  var isAdminRole = function (role) { return role === 'admin' || role === 'superadmin'; };

  function markActive() {
    var here = location.pathname.replace(/\/+$/, '') || '/';
    Array.prototype.forEach.call(document.querySelectorAll('.jz-site-nav a'), function (a) {
      var path = new URL(a.href, location.href).pathname.replace(/\/+$/, '') || '/';
      var active = path === here || (path === '/' && here === '/chat');
      if (active) a.classList.add('is-active');
      else a.classList.remove('is-active');
    });
  }

  // ---------------------------------------------------------------------------
  // 修改密码弹窗(所有登录用户, 含超级管理员; 需要旧密码)
  // 用的是原生 DOM + 内联样式: 三个页面(chat/agent/manage)都引了本文件, 但未必都引
  // 同一套组件样式, 自带一份最稳。成功后服务端已换发新 cookie, 这里只管关窗。
  // ---------------------------------------------------------------------------
  var pwOpen = false;
  var pwBox = null;
  var pwHistoryPushed = false;

  function closeDialog() {
    pwOpen = false;
    document.body.classList.remove('jz-pwd-open');
    if (pwBox && pwBox.parentNode) pwBox.parentNode.removeChild(pwBox);
    pwBox = null;
  }

  // 弹窗压一条历史, 手机返回键才能关窗(而不是直接离开当前页/没反应)
  function clearPwHistory() {
    if (!pwHistoryPushed) return;
    pwHistoryPushed = false;
    var st = {}, cur = history.state || {};
    Object.keys(cur).forEach(function (k) { if (k !== 'jzPwdDialog') st[k] = cur[k]; });
    history.replaceState(st, '', location.href);
  }
  function cancelDialog() {
    if (!pwOpen) return;
    closeDialog();
    if (pwHistoryPushed) {
      pwHistoryPushed = false;
      history.back();
    }
  }
  window.addEventListener('popstate', function () {
    if (!pwOpen) return;
    // 这次返回弹掉的就是弹窗那条历史, 不要再 back 一次(否则连页面一起退)
    pwHistoryPushed = false;
    closeDialog();
  });

  function ensurePwCss() {
    if (document.getElementById('jz-pwd-css')) return;
    var st = document.createElement('style');
    st.id = 'jz-pwd-css';
    st.textContent = [
      '.jz-pwd{position:fixed;inset:0;z-index:2147483000;display:flex;align-items:center;',
      'justify-content:center;padding:24px;background:rgba(23,26,31,.55);',
      '-webkit-backdrop-filter:blur(3px);backdrop-filter:blur(3px)}',
      '.jz-pwd__box{width:min(400px,100%);box-sizing:border-box;padding:24px;border-radius:14px;',
      'background:var(--jz-panel,#fff);color:var(--jz-text,#1f2328);',
      'box-shadow:0 20px 52px rgba(0,0,0,.28);',
      'font:14px/1.6 system-ui,-apple-system,"Segoe UI",sans-serif}',
      '.jz-pwd__t{margin:0 0 6px;font-size:16px;font-weight:600}',
      '.jz-pwd__d{margin:0 0 16px;font-size:12.5px;color:var(--jz-muted,#6b7280)}',
      '.jz-pwd__f{margin-bottom:12px}',
      '.jz-pwd__f label{display:block;margin-bottom:5px;font-size:12.5px;color:var(--jz-muted,#6b7280)}',
      '.jz-pwd__f input{width:100%;box-sizing:border-box;padding:9px 11px;border-radius:8px;',
      'border:1px solid var(--jz-border,#d7dbe2);background:var(--jz-panel-2,#f7f8fa);',
      'color:inherit;font:inherit;outline:none}',
      '.jz-pwd__f input:focus{border-color:var(--jz-accent,#2f6fed)}',
      '.jz-pwd__err{min-height:18px;margin:0 0 6px;font-size:12.5px;color:#d9534f}',
      '.jz-pwd__ft{display:flex;gap:8px;justify-content:flex-end}',
      '.jz-pwd__ft button{padding:8px 16px;border-radius:8px;cursor:pointer;font:inherit;font-weight:600}',
      '.jz-pwd__ghost{border:1px solid var(--jz-border,#d7dbe2);background:transparent;color:inherit}',
      '.jz-pwd__ok{border:0;background:var(--jz-accent,#2f6fed);color:#fff}',
      '.jz-pwd__ok:disabled{opacity:.6;cursor:default}',
      'body.jz-pwd-open{overflow:hidden}'
    ].join('');
    document.head.appendChild(st);
  }

  function openPasswordDialog() {
    if (pwOpen) return;
    pwOpen = true;
    ensurePwCss();

    var box = document.createElement('div');
    box.className = 'jz-pwd';
    box.setAttribute('role', 'dialog');
    box.setAttribute('aria-modal', 'true');
    box.setAttribute('aria-labelledby', 'jz-pwd-t');
    box.innerHTML =
      '<div class="jz-pwd__box">' +
        '<h2 class="jz-pwd__t" id="jz-pwd-t">修改密码</h2>' +
        '<p class="jz-pwd__d">改完后其它设备上的登录立即失效，当前设备保持登录。</p>' +
        '<div class="jz-pwd__f"><label for="jz-pwd-old">旧密码</label>' +
          '<input type="password" id="jz-pwd-old" autocomplete="current-password"></div>' +
        '<div class="jz-pwd__f"><label for="jz-pwd-new">新密码（6~128 个字符）</label>' +
          '<input type="password" id="jz-pwd-new" autocomplete="new-password"></div>' +
        '<div class="jz-pwd__f"><label for="jz-pwd-new2">确认新密码</label>' +
          '<input type="password" id="jz-pwd-new2" autocomplete="new-password"></div>' +
        '<p class="jz-pwd__err" id="jz-pwd-err" role="alert"></p>' +
        '<div class="jz-pwd__ft">' +
          '<button type="button" class="jz-pwd__ghost" data-pwd-cancel>取消</button>' +
          '<button type="button" class="jz-pwd__ok" data-pwd-ok>保存</button>' +
        '</div>' +
      '</div>';
    document.body.appendChild(box);
    document.body.classList.add('jz-pwd-open');
    pwBox = box;
    try {
      history.pushState({ jzPwdDialog: 1 }, '', location.href);
      pwHistoryPushed = true;
    } catch (e) { /* 非 http 场景没有 history, 只能靠取消按钮 */ }

    var oldEl = box.querySelector('#jz-pwd-old');
    var newEl = box.querySelector('#jz-pwd-new');
    var new2El = box.querySelector('#jz-pwd-new2');
    var errEl = box.querySelector('#jz-pwd-err');
    var okBtn = box.querySelector('[data-pwd-ok]');

    function fail(msg) { errEl.textContent = msg || '修改失败'; okBtn.disabled = false; }

    function submit() {
      var o = oldEl.value, n = newEl.value, n2 = new2El.value;
      if (!o) { fail('请输入旧密码'); oldEl.focus(); return; }
      if (n.length < 6 || n.length > 128) { fail('新密码长度必须在 6~128 个字符之间'); newEl.focus(); return; }
      if (n !== n2) { fail('两次输入的新密码不一致'); new2El.focus(); return; }
      if (n === o) { fail('新密码不能与旧密码相同'); newEl.focus(); return; }
      okBtn.disabled = true;
      errEl.textContent = '';
      fetch('/api/auth/password', {
        method: 'POST', credentials: 'same-origin',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ oldPassword: o, newPassword: n })
      }).then(function (r) {
        return r.json().catch(function () { return {}; }).then(function (j) {
          if (r.status === 401) {   // 会话已失效: 交给统一入口(遮罩 / 去登录页)
            clearPwHistory(); closeDialog();
            if (window.JZ && JZ.authFail) JZ.authFail(j && j.reason);
            else location.replace('/login');
            return;
          }
          if (!r.ok) { fail((j && j.error) || ('HTTP ' + r.status)); return; }
          clearPwHistory(); closeDialog();
          // 改密不再自动续期: 当前会话也已失效, 统一弹窗提示重新登录
          if (window.JZ && JZ.sessionKicked) JZ.sessionKicked('password_changed');
          else location.replace('/login');
        });
      }).catch(function () { fail('网络异常，请稍后再试'); });
    }

    okBtn.addEventListener('click', submit);
    box.querySelector('[data-pwd-cancel]').addEventListener('click', cancelDialog);
    [oldEl, newEl, new2El].forEach(function (el) {
      el.addEventListener('keydown', function (e) {
        if (e.key === 'Enter') { e.preventDefault(); submit(); }
      });
    });
    box.addEventListener('keydown', function (e) {
      if (e.key === 'Escape') cancelDialog();
    });
    oldEl.focus();
  }

  // 管理台的"自己"那行也走这里, 免得复制一份表单
  window.JZPassword = { open: openPasswordDialog };

  function fillUser(me) {
    var label = '';
    if (me) {
      label = me.name + (me.role === 'superadmin' ? ' · 超级管理员'
                              : (me.role === 'admin' ? ' · 管理员' : ''));
    }
    Array.prototype.forEach.call(document.querySelectorAll('[data-user-name]'), function (el) {
      el.textContent = label;
    });
    Array.prototype.forEach.call(document.querySelectorAll('[data-admin-only]'), function (el) {
      el.hidden = !(me && isAdminRole(me.role));
    });
    Array.prototype.forEach.call(document.querySelectorAll('[data-password]'), function (btn) {
      btn.hidden = !me;
      if (btn.dataset.pwBound) return;
      btn.dataset.pwBound = '1';
      btn.addEventListener('click', openPasswordDialog);
    });
    Array.prototype.forEach.call(document.querySelectorAll('[data-logout]'), function (btn) {
      btn.hidden = !me;
      if (btn.dataset.bound) return;
      btn.dataset.bound = '1';
      btn.addEventListener('click', function () {
        fetch('/api/auth/logout', { method: 'POST', credentials: 'same-origin' })
          .then(function () { location.replace('/login'); })
          .catch(function () { location.replace('/login'); });
      });
    });
  }

  // 单页壳(spa.js)切换路由后要重算"当前项"; 用户信息沿用本文件自己拉的那一次。
  window.JZHeader = {
    refresh: function () { markActive(); },
    fillUser: function (me) { fillUser(me); }
  };

  markActive();
  fetch('/api/auth/me', { credentials: 'same-origin', cache: 'no-store' })
    .then(function (r) { return r.ok ? r.json() : null; })
    .then(fillUser)
    .catch(function () { fillUser(null); });
})();
