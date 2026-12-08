/* ===========================================================================
   boot.js —— 管理台的"看门人"

   鉴权是账号密码 + 随机会话 token(见 JZAgentAuth.h):
     · 没登录              → 整页跳 /login
     · 会话失效(被顶号/改密/删号) → 弹「账号已在别处登录」遮罩, 用户点按钮再去登录
     · 登录了但不是管理员  → 整页跳 /chat(普通用户只有群聊)
     · 管理员              → 动态加载 app.js

   为什么要这一段而不是在 index.html 里直接 <script src="/app.js">:
   普通用户也会不小心打开 `/`, 让 app.js 先跑一遍再被 403 挡掉, 会闪一堆空面板;
   这里先问一句 /api/auth/me 再决定, 体验上就是"一次干净的重定向"。

   遮罩实现在 common.js(JZ.sessionKicked), 页面里要按 common.js → boot.js 的顺序引入。
   ========================================================================== */
(function () {
  var APP_SRC = '/app.js?v=200';

  function go(url) {
    location.replace(url);
  }

  // 401 有两种原因(服务端在响应体里给 reason):
  //   revoked = 带着 token 但已被删(被顶号/改密/删号) → 弹遮罩, 让用户知道发生了什么
  //   none    = 根本没登录过                          → 直接去登录页
  function onFail(r) {
    return r.json().catch(function () { return {}; }).then(function (j) {
      if (r.status === 401 && j && j.reason === 'revoked' && window.JZ) JZ.sessionKicked();
      else go('/login');
      return null;
    });
  }

  function probe(cache) {
    return fetch('/api/auth/me', { credentials: 'same-origin', cache: cache || 'default' })
      .then(function (r) { return r.ok ? r.json() : onFail(r); });
  }

  probe().then(function (me) {
    if (!me) return;                                  // 失效已在 onFail 里处理
    if (me.role !== 'admin' && me.role !== 'superadmin') { go('/chat'); return; }
    var s = document.createElement('script');
    s.src = APP_SRC;
    document.body.appendChild(s);
  }).catch(function () { go('/login'); });

  // 后退从 bfcache 恢复整页时不会重新跑上面的鉴权; 这里补一次, 已失效就同样处置。
  window.addEventListener('pageshow', function (e) {
    if (!e.persisted) return;
    probe('no-store').then(function (me) {
      if (me && me.role !== 'admin' && me.role !== 'superadmin') go('/chat');
    }).catch(function () { go('/login'); });
  });
})();
