/* ===========================================================================
   boot.js —— 管理台的"看门人"

   鉴权是账号密码 + 随机会话 token(见 JZAgentAuth.h):
     · 没登录/会话失效   → 整页跳 /login
     · 登录了但不是管理员 → 整页跳 /chat(普通用户只有群聊)
     · 管理员           → 动态加载 app.js

   为什么要这一段而不是在 index.html 里直接 <script src="/app.js">:
   普通用户也会不小心打开 `/`, 让 app.js 先跑一遍再被 403 挡掉, 会闪一堆空面板;
   这里先问一句 /api/auth/me 再决定, 体验上就是"一次干净的重定向"。
   ========================================================================== */
(function () {
  var APP_SRC = '/app.js?v=200';

  function go(url) {
    location.replace(url);
  }

  fetch('/api/auth/me', { credentials: 'same-origin' })
    .then(function (r) {
      if (r.status === 401) { go('/login'); return null; }
      if (!r.ok) { go('/login'); return null; }
      return r.json();
    })
    .then(function (me) {
      if (!me) return;
      if (me.role !== 'admin' && me.role !== 'superadmin') { go('/chat'); return; }
      var s = document.createElement('script');
      s.src = APP_SRC;
      document.body.appendChild(s);
    })
    .catch(function () { go('/login'); });

  // 后退从 bfcache 恢复整页时不会重新跑上面的鉴权; 这里补一次, 已退出就踢回登录页。
  window.addEventListener('pageshow', function (e) {
    if (!e.persisted) return;
    fetch('/api/auth/me', { credentials: 'same-origin', cache: 'no-store' })
      .then(function (r) {
        if (!r.ok) { go('/login'); return null; }
        return r.json();
      })
      .then(function (me) {
        if (me && me.role !== 'admin' && me.role !== 'superadmin') go('/chat');
      })
      .catch(function () { go('/login'); });
  });
})();
