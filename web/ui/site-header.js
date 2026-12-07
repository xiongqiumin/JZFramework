/* ===========================================================================
   site-header.js —— 统一页头的角色/当前项/退出行为
   页面只放静态骨架; 这里按 /api/auth/me 控制管理员入口、用户名和退出。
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

  markActive();
  fetch('/api/auth/me', { credentials: 'same-origin', cache: 'no-store' })
    .then(function (r) { return r.ok ? r.json() : null; })
    .then(fillUser)
    .catch(function () { fillUser(null); });
})();
