/* ===========================================================================
   spa.js —— 单页外壳的客户端路由
   · 一个文档 + 客户端路由: /login /register /chat /agent /manage 都在本页内切换,
     不再整页重载(SSE/滚动/输入状态全程保留)。
   · 每个视图第一次进入时拉取 views/<frag>.frag.html + 按序加载它的脚本, 之后常驻
     (隐藏), 切回来只切 CSS + 显示 —— 现有页面脚本都是"加载即绑定", 不重跑最安全。
   · 视图 CSS 按路由动态挂载/卸载: chat.css 与 app.css 对 .msg 等有同名但不同的规则,
     同时挂着会互相覆盖。
   · 鉴权在路由层一次完成: /api/auth/me → 未登录白名单(/login,/register), 非管理员
     不能进 /agent /manage。
   ========================================================================== */
(function () {
  'use strict';

  var DEFAULT_ROUTE = '/chat';

  // 静态资源统一不带 ?v= : server 的 webFiles 设了 setCacheMaxAge(0), 每次回源校验
  // ETag, 改文件刷新即生效 —— 版本号不用手写维护。
  // jz-ui.js 由 app.html 全局先加载(在 common.js 之前), 各视图不再重复引。
  var VIEWS = {
    '/login': {
      key: 'auth-login', frag: 'auth-login', auth: true, title: '登录',
      css: ['/views/auth-login.css'],
      scripts: ['/login.js']
    },
    '/register': {
      key: 'auth-register', frag: 'auth-register', auth: true, title: '注册',
      css: ['/views/auth-register.css'],
      scripts: ['/register.js']
    },
    '/chat': {
      key: 'chat', frag: 'chat', title: '消息',
      css: ['/chat.css'],
      scripts: ['/chat.js']
    },
    '/manage': {
      key: 'manage', frag: 'manage', admin: true, title: '管理后台',
      css: ['/views/manage.css'],
      scripts: ['/manage.js']
    },
    '/agent': {
      key: 'agent', frag: 'agent', admin: true, title: '控制台',
      css: ['/app.css', '/vendor/atom-one-dark.min.css',
            '/vendor/katex/katex.min.css'],
      scripts: ['/vendor/highlight.min.js', '/vendor/katex/katex.min.js',
                '/app.js', '/shared-view.js', '/desktop-ui.js']
    }
  };

  // 手机: 独立的控制台 UI(主机 → 会话), 与桌面 UI 完全分开
  if (document.body.classList.contains('is-mobile')) {
    VIEWS['/agent'] = {
      key: 'agent-mobile', frag: 'agent-mobile', admin: true, title: '控制台',
      css: ['/mobile.css', '/vendor/atom-one-dark.min.css',
            '/vendor/katex/katex.min.css'],
      scripts: ['/vendor/highlight.min.js', '/vendor/katex/katex.min.js',
                '/app.js', '/shared-view.js', '/mobile-ui.js']
    };
  }

  var root = document.getElementById('viewRoot');
  var header = document.getElementById('siteHeader');
  var me = null;
  var mounted = {};          // key -> { el: div }
  var curKey = '';
  var renderSeq = 0;         // 路由切换序号: 异步加载晚到的旧路由请求直接丢弃
  var nfHost = null;         // 客户端 404 视图(仅在站内跳到未知路径时出现)

  function isAdmin(role) {
    return role === 'admin' || role === 'superadmin';
  }

  function pathOf() {
    var p = location.pathname;
    if (p.length > 1 && p.charAt(p.length - 1) === '/') p = p.slice(0, -1);
    return p || '/';
  }

  // ------------------------------------------------------------------ CSS
  // 每个路由的样式只下载一次: 平时挂 media="not all"(下载 + 解析, 但不上样式), 轮到它时
  // 翻成 "all", 其余翻回 "not all"。切回已看过的 tab 不再重新拉/重新解析。
  //
  // ⚠ 绝对不能"先把旧 <link> 摘掉, 再插新的等加载": 摘掉到新样式生效之间, **当前还显示着
  //   的旧视图是无样式的**, 切 tab 时那一下闪就是它(2026-12-10 修)。换装和 showView 放在同
  //   一个任务里做完, 浏览器只重算一次样式、只画一帧, 中间没有任何可被看到的瞬间。
  var cssByKey = {};          // route.key -> { links: [link], ready: Promise }
  function cssFor(route) {
    var slot = cssByKey[route.key];
    if (!slot) {
      var links = [], waits = [];
      var urls = route.css || [];
      for (var i = 0; i < urls.length; i++) {
        (function (url) {
          var l = document.createElement('link');
          l.rel = 'stylesheet';
          l.href = url;
          l.media = 'not all';     // 不匹配的媒体也会照常下载, 只是不参与渲染
          l.setAttribute('data-spa-css', '1');
          waits.push(new Promise(function (res) {
            l.onload = res;
            l.onerror = res;       // 加载失败也放行: 宁可样式缺失也别卡住页面
          }));
          document.head.appendChild(l);
          links.push(l);
        })(urls[i]);
      }
      slot = cssByKey[route.key] = { links: links, ready: Promise.all(waits) };
    }
    return slot.ready;
  }

  // 一次性换装(同步): 目标路由生效, 其它路由停用但不摘掉
  function swapCss(route) {
    var key;
    for (key in cssByKey) {
      var on = (key === route.key);
      var links = cssByKey[key].links;
      for (var i = 0; i < links.length; i++) links[i].media = on ? 'all' : 'not all';
    }
  }

  // ------------------------------------------------------------------ 脚本
  function loadScript(src) {
    return new Promise(function (res) {
      var s = document.createElement('script');
      s.src = src;
      s.async = false;                       // 保持配置里的先后顺序
      s.onload = res;
      s.onerror = res;
      document.body.appendChild(s);
    });
  }

  function loadScripts(list) {
    var p = Promise.resolve();
    for (var i = 0; i < list.length; i++) {
      (function (src) { p = p.then(function () { return loadScript(src); }); })(list[i]);
    }
    return p;
  }

  // ------------------------------------------------------------------ 视图
  // 首次进入某视图要"取片段 + 跑它的脚本"。这两步必须：
  //   ① 同一个视图只做一次 —— 来回点 tab 时上一份还没装完就又发起一份, 会插出两个
  //      #view-agent、把 app.js 执行第二遍(顶层 const 重声明直接抛错, SSE/定时器也跟着重来);
  //   ② 全局串行 —— 视图脚本靠 window.__JZ_VIEW__ 找自己的 DOM, 两个视图同时加载会互相
  //      覆盖这个指针, 脚本就绑到别人的片段上(表现为点了没反应/报 null)。
  var loading = {};                 // route.key -> Promise(el)
  var loadChain = Promise.resolve();

  function mountView(route) {
    var host = document.createElement('div');
    host.className = 'spa-view' + (route.auth ? ' is-auth' : '');
    host.id = 'view-' + route.key;
    host.hidden = true;
    root.appendChild(host);

    return fetch('/views/' + route.frag + '.frag.html', { credentials: 'same-origin' })
      .then(function (r) {
        if (!r.ok) throw new Error('视图片段加载失败: ' + r.status);
        return r.text();
      })
      .then(function (html) {
        host.innerHTML = html;               // 先有 DOM, 视图脚本加载时才能绑事件
        // 各视图脚本里的 $() 用它把查询范围限在自己的片段里 —— 视图常驻时
        // #thread / #btnSend / #dlg 这些 id 会同时存在多份, document.getElementById
        // 永远返回第一个(别的视图), 不隔离就会操作错 DOM。
        window.__JZ_VIEW__ = host;
        return loadScripts(route.scripts).then(function () {
          delete window.__JZ_VIEW__;
        });
      })
      .then(function () {
        mounted[route.key] = { el: host };
        return host;
      })
      .catch(function (e) {
        if (host.parentNode) host.parentNode.removeChild(host);   // 别留半死不活的空壳
        throw e;
      });
  }

  function loadView(route) {
    var v = mounted[route.key];
    if (v) return Promise.resolve(v.el);
    if (loading[route.key]) return loading[route.key];

    var p = loadChain.then(function () { return mountView(route); });
    loadChain = p.then(function () { }, function () { });   // 一次失败不能堵住后面的加载
    loading[route.key] = p;
    var done = function () { delete loading[route.key]; };
    p.then(done, done);
    return p;
  }

  function showView(host, route) {
    swapCss(route);                  // 与下面的显示动作同一个任务: 只重算一次样式
    var all = root.querySelectorAll('.spa-view');
    for (var i = 0; i < all.length; i++) all[i].hidden = true;
    host.hidden = false;
    curKey = route.key;

    // 登录/注册不显示页头; 手机端已登录统一隐藏顶部页头, 改由底部 m-tabbar 导航
    var isMobile = document.body.classList.contains('is-mobile');
    var hideHeader = !!route.auth || isMobile;
    header.hidden = hideHeader;

    // 手机底部主导航(消息 / 控制台): 仅手机端已登录显示, 按当前路由高亮
    var tabbar = document.getElementById('mTabbar');
    if (tabbar) {
      tabbar.hidden = !!route.auth || !isMobile;
      var here = pathOf();
      Array.prototype.forEach.call(tabbar.querySelectorAll('a[data-tab]'), function (a) {
        var t = a.getAttribute('data-tab');
        var active = (t === '/agent' && here === '/agent') || (t === here);
        a.classList.toggle('is-active', active);
      });
    }

    document.title = route.title + ' · JZ Agent';
    // 页头高亮/用户信息由 site-header.js 提供; 路由切换后重算一次当前项
    if (window.JZHeader && window.JZHeader.refresh) window.JZHeader.refresh();
  }

  // 站内跳到未知路径(目前只有调试/手输): 显示 404, 不静默改成默认路由。
  // 直接访问未知 URL 时服务端已回 404.html, 走不到这里。
  function renderNotFound(p) {
    if (!nfHost) {
      nfHost = document.createElement('div');
      nfHost.className = 'spa-view is-auth';
      nfHost.id = 'view-notfound';
      root.appendChild(nfHost);
    }
    nfHost.innerHTML =
      '<div style="max-width:420px;box-sizing:border-box;padding:28px 24px 22px;border-radius:12px;' +
      'background:var(--jz-panel);border:1px solid var(--jz-border);box-shadow:var(--jz-shadow-2)">' +
      '<h1 style="font-size:18px;margin:0 0 6px">页面不存在</h1>' +
      '<p style="font-size:12.5px;color:var(--jz-muted);line-height:1.7;margin:0 0 18px">' +
      '这个地址没有对应的页面：<span style="font-family:var(--jz-mono)">' +
      (window.JZ ? JZ.esc(p) : p) + '</span></p>' +
      '<a class="jz-btn jz-btn--primary" href="/" data-spa-link>回到首页</a></div>';
    var all = root.querySelectorAll('.spa-view');
    for (var i = 0; i < all.length; i++) all[i].hidden = (all[i] !== nfHost);
    header.hidden = false;
    var tabbar = document.getElementById('mTabbar');
    if (tabbar) tabbar.hidden = true;
    curKey = '__404__';
    document.title = '页面不存在 · JZ Agent';
    if (window.JZHeader && window.JZHeader.refresh) window.JZHeader.refresh();
  }

  function renderError(msg) {
    root.innerHTML = '<div style="padding:32px;color:var(--jz-muted)">' +
      (window.JZ ? JZ.esc(msg) : msg) + '</div>';
  }

  // ------------------------------------------------------------------ 路由
  function render() {
    var p = pathOf();
    if (p === '/') {
      history.replaceState({}, '', DEFAULT_ROUTE);
      p = DEFAULT_ROUTE;
    }
    var route = VIEWS[p];
    if (!route) {
      if (!me) {                        // 未登录还谈不到 404: 先去登录
        history.replaceState({}, '', '/login');
        p = '/login';
        route = VIEWS[p];
      } else {
        renderNotFound(p);
        return;
      }
    }

    if (!me) {                          // 未登录只放行登录/注册
      if (!route.auth) {
        history.replaceState({}, '', '/login');
        route = VIEWS['/login'];
      }
    } else {
      if (route.auth) {                 // 已登录不再看登录页
        history.replaceState({}, '', DEFAULT_ROUTE);
        route = VIEWS[DEFAULT_ROUTE];
      } else if (route.admin && !isAdmin(me.role)) {   // 普通用户只有群聊
        history.replaceState({}, '', DEFAULT_ROUTE);
        route = VIEWS[DEFAULT_ROUTE];
      }
    }

    if (route.key === curKey && mounted[route.key]) return;

    // 样式与片段并行准备; 都就绪后才切 —— 期间旧路由的样式和视图一直原样显示。
    // 连点两个 tab 时, 先发的那次晚到也不能再切回来(否则地址是一页、画面是另一页)。
    var seq = ++renderSeq;
    Promise.all([cssFor(route), loadView(route)])
      .then(function (r) {
        if (seq !== renderSeq) return;
        showView(r[1], route);
      })
      .catch(function (e) {
        if (seq !== renderSeq) return;
        renderError((e && e.message) || '页面加载失败');
      });
  }

  function navigate(p, replace) {
    if (!p) p = DEFAULT_ROUTE;
    if (p === '/') p = DEFAULT_ROUTE;
    if (replace) history.replaceState({}, '', p);
    else history.pushState({}, '', p);
    render();
  }

  // ------------------------------------------------------------------ 启动
  fetch('/api/auth/me', { credentials: 'same-origin', cache: 'no-store' })
    .then(function (r) {
      if (r.ok) return r.json();
      if (r.status === 401) {
        // 会话被顶掉/改密/删号: 只记一笔, 由登录页说明原因(login.js)。
        // ⚠ 这里**不能**弹 common.js 的遮罩: render() 随后就会落到 /login, 遮罩会把登录表单
        //   盖住, 点「重新登录」只是重载 /login 又拿到同一个 401 —— 页面永远进不去(实测死循环)。
        //   遮罩只留给"已经站在页面里"的实时踢人(长连 session_revoked / 请求 401)。
        return r.json().catch(function () { return {}; }).then(function (j) {
          if (j && j.reason === 'revoked') {
            try { sessionStorage.setItem('jz.kicked', '1'); } catch (e) { /* 隐私模式 */ }
          }
          return null;
        });
      }
      return null;
    })
    .then(function (u) {
      me = u;
      // 视图脚本也要用当前用户(手机 ⋯ 菜单里显示"我是谁"、按角色决定要不要给
      // 「管理后台」项)。挂在 window 上, 各视图脚本随时可读 —— 别各自再拉一次 /api/auth/me。
      window.JZ_ME = u || null;
      // 页头用户信息/管理员入口由这里统一填: site-header.js 在单页壳里不再自己拉 me,
      // 整页只请求一次 /api/auth/me。
      if (window.JZHeader && window.JZHeader.fillUser) window.JZHeader.fillUser(u);
      render();
    })
    .catch(function () {
      me = null;
      window.JZ_ME = null;
      if (window.JZHeader && window.JZHeader.fillUser) window.JZHeader.fillUser(null);
      render();
    });

  // 站内链接一律走客户端路由(只拦路由表里认识的路径)
  document.addEventListener('click', function (e) {
    if (e.defaultPrevented || e.button !== 0 || e.metaKey || e.ctrlKey || e.shiftKey || e.altKey)
      return;
    var a = e.target && e.target.closest ? e.target.closest('a[href]') : null;
    if (!a || a.target || a.hasAttribute('download')) return;
    var u;
    try { u = new URL(a.href, location.href); } catch (_) { return; }
    if (u.origin !== location.origin) return;
    var p = u.pathname;
    if (p.length > 1 && p.charAt(p.length - 1) === '/') p = p.slice(0, -1);
    if (p !== '/' && !VIEWS[p]) return;    // 静态资源/接口链接交给浏览器

    // 进了路由表的链接一律拦下(哪怕点的是当前 tab)。
    // ⚠ 不能"在点当前 tab 时直接 return": 那样浏览器会执行 <a> 的默认导航 —— 同一个 URL
    //   也会**整页重载**, 反复点控制台就是在反复重载(白屏/卡死, 2026-12-10 实测)。
    e.preventDefault();
    if (p === pathOf() && p !== '/') return;    // 已经是这一页: 什么都不做
    navigate(p);
  });

  window.addEventListener('popstate', function () { render(); });

  // 供视图脚本/调试用: 站内跳转统一入口(不重载文档)
  window.JZNavigate = navigate;
})();
