/* ===========================================================================
   site-header.js —— 统一页头的角色/当前项/退出
   页面只放静态骨架; 这里按 /api/auth/me 控制管理员入口、用户名和退出。
   改密弹窗只给管理后台「自己」那行复用(顶层入口已移除)。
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
  // 用原生 <dialog> + components.css 的 .jz-dialog 一套(焦点陷阱/Esc/焦点恢复/
  // 顶层渲染都由浏览器给); 本文件不再自研 div 遮罩、也不再往 <style> 注样式。
  // 成功后服务端已换发新 cookie, 这里只管关窗。
  // ---------------------------------------------------------------------------
  var pwOpen = false;
  var pwDlg = null;
  var pwHistoryPushed = false;

  function closeDialog() {
    if (!pwDlg) { pwOpen = false; return; }
    var dlg = pwDlg;
    pwDlg = null;
    pwOpen = false;
    if (dlg.open && typeof dlg.close === 'function') dlg.close();
    if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
    if (!document.querySelector('dialog.jz-dialog[open]')) {
      document.body.classList.remove('jz-dialog-open');
    }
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

  function openPasswordDialog() {
    if (pwOpen) return;
    pwOpen = true;

    var dlg = document.createElement('dialog');
    dlg.className = 'jz-dialog';
    dlg.setAttribute('aria-labelledby', 'jz-pwd-t');
    // 紧凑单行拼接: .jz-dialog__bd 是 pre-wrap, 源码缩进/换行会被当正文空白显示
    dlg.innerHTML =
      '<div class="jz-dialog__hd">' +
        '<h2 class="jz-dialog__title" id="jz-pwd-t">修改密码</h2>' +
        '<button type="button" class="jz-dialog__x" aria-label="关闭" data-pwd-cancel>×</button>' +
      '</div>' +
      '<div class="jz-dialog__bd jz-stack">' +
        '<p class="jz-dialog__desc">改完后其它设备上的登录立即失效，当前设备保持登录。</p>' +
        '<div class="jz-field"><label for="jz-pwd-old">旧密码</label>' +
          '<input type="password" id="jz-pwd-old" class="jz-input" autocomplete="current-password"></div>' +
        '<div class="jz-field"><label for="jz-pwd-new">新密码（6~128 个字符）</label>' +
          '<input type="password" id="jz-pwd-new" class="jz-input" autocomplete="new-password"></div>' +
        '<div class="jz-field"><label for="jz-pwd-new2">确认新密码</label>' +
          '<input type="password" id="jz-pwd-new2" class="jz-input" autocomplete="new-password"></div>' +
        '<p class="jz-form-err" id="jz-pwd-err" role="alert"></p>' +
      '</div>' +
      '<div class="jz-dialog__ft">' +
        '<button type="button" class="jz-btn" data-pwd-cancel>取消</button>' +
        '<button type="button" class="jz-btn jz-btn--primary" data-pwd-ok>保存</button>' +
      '</div>';
    document.body.appendChild(dlg);
    document.body.classList.add('jz-dialog-open');
    pwDlg = dlg;
    try {
      history.pushState({ jzPwdDialog: 1 }, '', location.href);
      pwHistoryPushed = true;
    } catch (e) { /* 非 http 场景没有 history, 只能靠取消按钮 */ }

    var oldEl = dlg.querySelector('#jz-pwd-old');
    var newEl = dlg.querySelector('#jz-pwd-new');
    var new2El = dlg.querySelector('#jz-pwd-new2');
    var errEl = dlg.querySelector('#jz-pwd-err');
    var okBtn = dlg.querySelector('[data-pwd-ok]');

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
    Array.prototype.forEach.call(dlg.querySelectorAll('[data-pwd-cancel]'), function (b) {
      b.addEventListener('click', cancelDialog);
    });
    [oldEl, newEl, new2El].forEach(function (el) {
      el.addEventListener('keydown', function (e) {
        if (e.key === 'Enter') { e.preventDefault(); submit(); }
      });
    });
    // Esc: 走取消流程(顺带压掉那条历史), 不让浏览器直接关窗
    dlg.addEventListener('cancel', function (e) { e.preventDefault(); cancelDialog(); });
    // 被外部关掉(如账号被顶号时统一关弹窗)也要复位状态并摘掉节点
    dlg.addEventListener('close', function () {
      if (pwDlg !== dlg) return;
      pwDlg = null;
      pwOpen = false;
      if (dlg.parentNode) dlg.parentNode.removeChild(dlg);
      if (!document.querySelector('dialog.jz-dialog[open]')) {
        document.body.classList.remove('jz-dialog-open');
      }
    });
    dlg.showModal();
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
    // 顶层改密入口已移除; 弹窗只由管理后台「自己」那行通过 JZPassword.open 使用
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

  // 单页壳(spa.js)切换路由后要重算"当前项"; 用户信息由 spa.js 拿到 me 后调 fillUser。
  window.JZHeader = {
    refresh: function () { markActive(); },
    fillUser: function (me) { fillUser(me); }
  };

  markActive();
  // ⚠ 单页壳(app.html 有 #viewRoot)自己已经拉过 /api/auth/me, 由 spa.js 调 fillUser(me);
  //   这里只在独立页面兜底拉一次, 避免同一页对 /api/auth/me 发两次请求。
  if (!document.getElementById('viewRoot')) {
    fetch('/api/auth/me', { credentials: 'same-origin', cache: 'no-store' })
      .then(function (r) { return r.ok ? r.json() : null; })
      .then(fillUser)
      .catch(function () { fillUser(null); });
  }
})();
