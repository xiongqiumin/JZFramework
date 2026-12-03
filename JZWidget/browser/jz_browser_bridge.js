// JZBrowserWindowBackend 的 JS 侧桥接(窗口 = canvas, 输入 = 透明 textarea)。
//
// ⚠ 本文件尚未在真实浏览器里跑过(本机无 emscripten 工具链), 落地验证前先按本文末尾
//   "接入步骤" 把页面搭起来。协议与 C++ 侧一一对应(见 JZBrowserWindowBackend.cpp 末尾)。
//
// 两块职责:
//   1) 窗口: 建 canvas + 定位/显隐/z 序, 把 DOM 鼠标/滚轮事件翻译成框架事件;
//   2) 输入法: canvas 拿不到键盘焦点, 也没有输入法 —— 用一块**透明 textarea** 承接焦点
//      与 IME。浏览器负责候选窗/组字下划线/中英状态, 我们只把 composition 事件转成
//      JZImeEvent(组字串仍由 JZAbstractTextEdit 自绘, 所以 textarea 里不显示任何文字)。
//
// 编译/链接要求:
//   - EXPORTED_FUNCTIONS 里包含 jzBrowser 前缀的 C 函数 (C++ 侧带 EMSCRIPTEN_KEEPALIVE 自动导出);
//   - EXPORTED_RUNTIME_METHODS=['ccall']  (字符串参数走 ccall 自动分配/释放)。
(function (global) {
  'use strict';

  // JZImeEvent::Flag 的数值(两处必须一致, 见 JZImeEvent.h)
  var IME_START  = 0x0001;
  var IME_END    = 0x0002;
  var IME_COMP   = 0x0008;
  var IME_CURSOR = 0x0080;
  var IME_RESULT = 0x0800;

  var wins = Object.create(null);   // handle -> 窗口记录

  function modsOf(e) {
    return (e.shiftKey ? 1 : 0) | (e.ctrlKey ? 2 : 0) | (e.altKey ? 4 : 0);
  }

  function fn(name) {
    return (typeof Module !== 'undefined' && Module['_' + name]) ? Module['_' + name] : null;
  }

  function ccall(name, ret, types, args) {
    if (typeof Module === 'undefined' || !Module.ccall) return 0;
    return Module.ccall(name, ret, types, args);
  }

  // 主循环不在 JS 里: wasm 双线程(-sPROXY_TO_PTHREAD), main()/业务循环在 worker,
  // JS 主线程只把 DOM 事件转发给 wasm(那些导出函数再投递到 worker) + Canvas 回放。
  // 这里没有 requestAnimationFrame 循环。

  // ---- 显示适配: 逻辑尺寸(cssW x cssH) 1:1 铺到 CSS 像素上 ----
  // 语义与 Windows 一致: 那里的窗口 800x600 是**逻辑像素**(DIP), 物理是 800*dpr;
  // 浏览器里 canvas 物理同样 = cssW*dpr, CSS 尺寸就取 cssW —— 不做任何整体缩放。
  // 窗口"变小"应该由宿主改逻辑尺寸(视口 -> JZWindow::resize, 见 shooter 的 main_wasm.cpp),
  // 而不是把一张大图缩小显示(那样字会变小且发虚)。
  // ⚠ 保留 fit 字段与坐标换算: 万一将来允许缩放显示, 输入换算仍然正确。
  function fitWindow(win) {
    if (!win || !win.cssW || !win.cssH) return;
    win.fit = 1;
    win.canvas.style.width = win.cssW + 'px';
    win.canvas.style.height = win.cssH + 'px';
    win.canvas.style.left = '0px';
    win.canvas.style.top = '0px';
  }

  // 视口变化: 主线程监听 -> jzBrowserResize(handle, w, h) 投递到 worker 改 JZWindow 尺寸。
  // (不用 emscripten_set_resize_callback_on_thread: PROXY_TO_PTHREAD 下有 deadlock issue。)
  var fitBound = false;
  function bindFit() {
    if (fitBound) return;
    fitBound = true;
    global.addEventListener('resize', function () {
      var f = fn('jzBrowserResize');
      if (!f) return;
      var vw = Math.max(1, global.innerWidth || 800);
      var vh = Math.max(1, global.innerHeight || 600);
      for (var h in wins) {
        if (wins.hasOwnProperty(h)) f(parseInt(h, 10), vw, vh);
      }
    });
  }

  // CSS 显示比例: 逻辑像素 -> CSS 像素(1:1 时为 1)
  function fitOf(w, rect) {
    if (!w.cssW || !rect.width) return 1;
    return rect.width / w.cssW;
  }

  function mouseEvent(w, type, button, e) {
    var f = fn('jzBrowserMouse');
    if (!f) return;
    var r = w.canvas.getBoundingClientRect();
    var s = fitOf(w, r);                 // CSS -> 逻辑像素
    var gx = Math.round(e.clientX);
    var gy = Math.round(e.clientY);
    var lx = Math.round((e.clientX - r.left) / s);
    var ly = Math.round((e.clientY - r.top) / s);
    f(w.handle, type, button, gx, gy, lx, ly, 0, modsOf(e));
  }

  // DOM button(0=左,1=中,2=右) -> JZMouseEvent::Button(NoButton,Left,Right,Middle)
  function domButton(button) {
    if (button === 0) return 1;   // LeftButton
    if (button === 1) return 3;   // MiddleButton
    if (button === 2) return 2;   // RightButton
    return 0;
  }

  function attachEvents(w) {
    if (w.eventsAttached) return;
    w.eventsAttached = true;

    var c = w.canvas;
    var ta = w.ta;
    var id = w.handle;

    // ---- 鼠标: pointer 事件统一鼠标/触摸/笔 ----
    c.addEventListener('pointerdown', function (e) {
      // canvas 不能持有键盘焦点: 每次按下都把焦点交回 textarea(输入法/键盘才有去处)。
      // preventScroll: 否则浏览器会把页面滚到 textarea 处。
      try { ta.focus({ preventScroll: true }); } catch (err) { ta.focus(); }
      mouseEvent(w, 0, domButton(e.button), e);          // 0 = Press
      try { c.setPointerCapture(e.pointerId); } catch (err) {}
      e.preventDefault();
    });

    c.addEventListener('pointerup', function (e) {
      mouseEvent(w, 1, domButton(e.button), e);          // 1 = Release
      try { c.releasePointerCapture(e.pointerId); } catch (err) {}
    });

    c.addEventListener('pointermove', function (e) {
      mouseEvent(w, 2, 0, e);                            // 2 = Move
    });

    // 移出画布: 没有按钮按下时不需要事件; 按下拖拽由 setPointerCapture 保证继续收到。
    c.addEventListener('wheel', function (e) {
      var f = fn('jzBrowserMouse');
      if (!f) return;
      var r = c.getBoundingClientRect();
      // deltaMode: 0=像素 1=行 2=页; 归一到像素后按 Windows 一格 120 折算成"格数"
      var d = e.deltaY;
      if (e.deltaMode === 1) d *= 16;
      else if (e.deltaMode === 2) d *= 100;
      var steps = -d / 120;
      var wheel = steps > 0 ? Math.max(1, Math.round(steps))
                            : Math.min(-1, Math.round(steps));
      var fs = fitOf(w, r);
      f(id, 3, 0,                                      // 3 = Wheel
        Math.round(e.clientX), Math.round(e.clientY),
        Math.round((e.clientX - r.left) / fs), Math.round((e.clientY - r.top) / fs),
        wheel, modsOf(e));
      e.preventDefault();                              // 不让页面跟着滚
    }, { passive: false });

    c.addEventListener('contextmenu', function (e) { e.preventDefault(); });

    // ---- 键盘: 焦点在 textarea 上 ----
    ta.addEventListener('keydown', function (e) {
      // 组字期间按键属于输入法(选词/翻页/取消), 一律不进控件 —— 与 Windows 的
      // VK_PROCESSKEY 分支同一语义(见 JZWin32WindowBackend 的 WM_KEYDOWN)。
      if (e.isComposing || e.keyCode === 229) return;

      var f = fn('jzBrowserKey');
      var handled = f ? f(id, e.keyCode, modsOf(e), 1, e.repeat ? 1 : 0) : 0;
      // 控件认了才吞默认行为: 例如 Tab 由框架移动焦点、Backspace/方向键由控件处理;
      // 普通字符键控件不认 -> 浏览器照常写进 textarea -> input 事件上报文本。
      if (handled) e.preventDefault();
    });

    ta.addEventListener('keyup', function (e) {
      if (e.isComposing || e.keyCode === 229) return;
      var f = fn('jzBrowserKey');
      if (f) f(id, e.keyCode, modsOf(e), 0, 0);
    });

    // ---- 直接输入(非 IME): 字符/粘贴都走这里 ----
    ta.addEventListener('input', function (e) {
      if (w.composing) return;
      // IME 上屏的那一次 input 已经被 compositionend 上报过, 再插一次就是重复上屏
      if (e.inputType === 'insertCompositionText' ||
          e.inputType === 'insertFromComposition') return;

      var text = (e.data != null) ? e.data : ta.value;   // 粘贴/自动填充: 整段 value
      ta.value = '';                                     // textarea 只是管道, 文本归控件
      if (text) ccall('jzBrowserText', null, ['number', 'string'], [id, text]);
    });

    // ---- 输入法(IME): 浏览器自己负责候选窗/组字, 这里只上报文本与光标 ----
    ta.addEventListener('compositionstart', function () {
      w.composing = true;
      ccall('jzBrowserIme', null, ['number', 'number', 'string', 'string', 'number'],
            [id, IME_START, '', '', 0]);
    });

    ta.addEventListener('compositionupdate', function (e) {
      var s = e.data || '';
      // 组字光标 = 组字串末尾(UTF-16 下标, 与 JZImeEvent 的口径一致)
      ccall('jzBrowserIme', null, ['number', 'number', 'string', 'string', 'number'],
            [id, IME_COMP | IME_CURSOR, s, '', s.length]);
    });

    ta.addEventListener('compositionend', function (e) {
      w.composing = false;
      // Safari/旧 Android 的 compositionend.data 可能为空 -> 退回 textarea.value
      var s = e.data || ta.value || '';
      ta.value = '';
      ccall('jzBrowserIme', null, ['number', 'number', 'string', 'string', 'number'],
            [id, IME_RESULT | IME_END, '', s, 0]);
    });

    // ---- 窗口焦点: textarea 就是本窗口的"焦点代理" ----
    ta.addEventListener('focus', function () {
      ccall('jzBrowserFocus', null, ['number', 'number'], [id, 1]);
    });
    ta.addEventListener('blur', function () {
      ccall('jzBrowserFocus', null, ['number', 'number'], [id, 0]);
    });
  }

  function makeTextarea(cssId) {
    var ta = document.createElement('textarea');
    ta.className = 'jz-ime-input';
    ta.id = cssId + '_ime';
    ta.setAttribute('autocomplete', 'off');
    ta.setAttribute('autocorrect', 'off');
    ta.setAttribute('autocapitalize', 'off');
    ta.setAttribute('spellcheck', 'false');
    ta.setAttribute('aria-hidden', 'true');
    // ⚠ 必须"看得见地不可见": display:none / visibility:hidden 会让元素失去焦点与输入法;
    //   opacity:0 则是 VS Code / Monaco 同款做法 —— 候选窗照样按 caret 显示。
    var s = ta.style;
    s.position = 'fixed';
    s.left = '0px';
    s.top = '0px';
    s.width = '1px';
    s.height = '1em';
    s.opacity = '0';
    s.border = '0';
    s.padding = '0';
    s.margin = '0';
    s.resize = 'none';
    s.overflow = 'hidden';
    s.background = 'transparent';
    s.color = 'transparent';
    s.caretColor = 'transparent';   // 组字串/插入点都由控件自绘
    s.zIndex = '2147483647';
    s.borderRadius = '0';
    s.boxShadow = 'none';
    s.outline = 'none';
    s.pointerEvents = 'none';   // 焦点由 JS 主动 focus(), 不要让这块 1px 代理吃掉鼠标
    document.body.appendChild(ta);
    return ta;
  }

  var api = {
    // ---- 窗口生命周期 ----

    // 建(或复用) canvas: cssId 同时是 canvas 的 DOM id, 也是 JZCanvas2DBackend 的 target。
    createWindow: function (handle, cssId, title, w, h, dpr) {
      if (!w || !h) return false;
      var canvas = document.getElementById(cssId);
      if (!canvas) {
        canvas = document.createElement('canvas');
        canvas.id = cssId;
        canvas.className = 'jz-window';
        document.body.appendChild(canvas);
      }
      canvas.style.position = 'absolute';
      canvas.style.left = '0px';
      canvas.style.top = '0px';
      canvas.style.width = w + 'px';
      canvas.style.height = h + 'px';
      canvas.width = Math.max(1, Math.round(w * dpr));
      canvas.height = Math.max(1, Math.round(h * dpr));
      if (title) canvas.title = title;

      wins[handle] = {
        handle: handle,
        cssId: cssId,
        canvas: canvas,
        ta: makeTextarea(cssId),
        dpr: dpr || 1,
        cssW: w,             // 逻辑尺寸(框架侧定, 不随视口变)
        cssH: h,
        fit: 1,              // 当前显示缩放(CSS 像素 / 逻辑像素)
        composing: false,
        imeOn: true,
        eventsAttached: false
      };
      fitWindow(wins[handle]);   // 铺不满/超出视口时等比缩放居中(见 fitWindow)
      bindFit();
      return true;
    },

    destroyWindow: function (handle) {
      var w = wins[handle];
      if (!w) return;
      if (w.ta && w.ta.parentNode) w.ta.parentNode.removeChild(w.ta);
      if (w.canvas && w.canvas.parentNode) w.canvas.parentNode.removeChild(w.canvas);
      delete wins[handle];
    },

    attachEvents: function (handle) {
      var w = wins[handle];
      if (w) attachEvents(w);
    },

    show: function (handle, on) {
      var w = wins[handle];
      if (w) w.canvas.style.display = on ? 'block' : 'none';
    },

    setTitle: function (handle, title) {
      var w = wins[handle];
      if (w) w.canvas.title = title || '';
    },

    // 逻辑尺寸 + 物理尺寸(canvas.width/height)一起改; 框架侧随后会重建渲染目标。
    setClientSize: function (handle, w, h, dpr) {
      var win = wins[handle];
      if (!win) return;
      win.dpr = dpr || win.dpr || 1;
      win.cssW = w;
      win.cssH = h;
      win.canvas.width = Math.max(1, Math.round(w * win.dpr));
      win.canvas.height = Math.max(1, Math.round(h * win.dpr));
      fitWindow(win);            // 尺寸变了重新算显示缩放(不直接写 style, 避免和 fit 打架)
    },

    setScreenPos: function (handle, x, y) {
      var win = wins[handle];
      if (!win) return;
      win.canvas.style.left = x + 'px';
      win.canvas.style.top = y + 'px';
    },

    setTop: function (handle, on) {
      var win = wins[handle];
      if (win) win.canvas.style.zIndex = on ? '2147483640' : '0';
    },

    activate: function (handle) {
      var win = wins[handle];
      if (!win) return;
      try { win.ta.focus({ preventScroll: true }); } catch (err) { win.ta.focus(); }
    },

    setCursor: function (handle, cssCursor) {
      var win = wins[handle];
      if (win) win.canvas.style.cursor = cssCursor || 'default';
    },

    devicePixelRatio: function () {
      return (global.devicePixelRatio || 1);
    },

    // 视口(CSS 像素)坐标: 框架里"屏幕逻辑坐标"在浏览器就是视口坐标。
    // ⚠ canvas 可能被 fitWindow 等比缩放, 这里要按比例换算(逻辑像素 <-> CSS 像素)。
    clientToScreen: function (handle, x, y) {
      var win = wins[handle];
      if (!win) return { x: x, y: y };
      var r = win.canvas.getBoundingClientRect();
      var s = fitOf(win, r);
      return { x: r.left + x * s, y: r.top + y * s };
    },

    screenToClient: function (handle, x, y) {
      var win = wins[handle];
      if (!win) return { x: x, y: y };
      var r = win.canvas.getBoundingClientRect();
      var s = fitOf(win, r);
      return { x: (x - r.left) / s, y: (y - r.top) / s };
    },

    // 抓一帧 (物理像素, RGBA)。仅供 grabClient/调试; 常规取帧走 device->snapshot。
    grabPixels: function (handle) {
      var win = wins[handle];
      if (!win) return null;
      var ctx = win.canvas.getContext('2d');
      if (!ctx) return null;
      var d = ctx.getImageData(0, 0, win.canvas.width, win.canvas.height);
      return d.data;
    },

    // ---- 输入法 ----

    imeAttach: function (handle) {
      var win = wins[handle];
      if (!win) return;
      attachEvents(win);   // 幂等: 保证 composition/key 监听已挂上
    },

    imeSetFont: function (handle, px) {
      var win = wins[handle];
      if (!win) return;
      // 字号影响 caret 高度 -> 候选窗的垂直间距; 字体族取框架默认(微软雅黑/无衬线)
      win.ta.style.font = (px > 0 ? px : 14) + 'px "Microsoft YaHei", sans-serif';
    },

    // show=false: 焦点不接受输入法。浏览器没法"关掉输入法", 但可以把这块代理挪到视口外,
    // 候选窗随之落到屏幕外(= 不可见), 而 textarea 仍持有焦点 -> 键盘事件不丢。
    imeSetEnabled: function (handle, on) {
      var win = wins[handle];
      if (!win) return;
      win.imeOn = !!on;
      if (!on) {
        win.ta.style.left = '-10000px';
        win.ta.style.top = '-10000px';
      } else {
        // 位置由 imeSetPosition 重新给
        win.ta.style.left = '0px';
        win.ta.style.top = '0px';
      }
    },

    // 组字/候选框的锚点: 框架给的屏幕逻辑坐标 = 视口 CSS 坐标, 直接当 fixed 定位用。
    // 浏览器按这块 textarea 的 caret 摆候选窗, 所以定位要跟着输入行(而不是鼠标)。
    imeSetPosition: function (handle, x, y, w, h) {
      var win = wins[handle];
      if (!win || !win.imeOn) return;
      var ta = win.ta;
      ta.style.left = Math.round(x) + 'px';
      ta.style.top = Math.round(y) + 'px';
      ta.style.width = Math.max(1, Math.round(w)) + 'px';
      ta.style.height = Math.max(1, Math.round(h)) + 'px';
      // 位置变化后确保 textarea 里 caret 在末尾(浏览器按它摆候选窗)
      var n = ta.value.length;
      try { ta.setSelectionRange(n, n); } catch (err) {}
    },

    // 放弃未上屏的组字: 清空代理内容并重新聚焦(= 让浏览器丢掉当前 composition)
    imeCancel: function (handle) {
      var win = wins[handle];
      if (!win) return;
      win.composing = false;
      win.ta.value = '';
      if (document.activeElement === win.ta) {
        win.ta.blur();
        try { win.ta.focus({ preventScroll: true }); } catch (err) { win.ta.focus(); }
      }
    }
  };

  global.JZBrowser = api;
})(typeof globalThis !== 'undefined' ? globalThis : this);

// ============================================================================
// 接入步骤(落地时按这个顺序做, 每步都能单独验证):
//
//   1) 页面里先加载本文件与 jz_canvas2d_bridge.js (顺序任意), 再加载 emscripten 产物;
//   2) emcc 链接参数:
//        -sEXPORTED_RUNTIME_METHODS=['ccall']
//        -sEXPORTED_FUNCTIONS=['_main','_jzBrowserMouse','_jzBrowserKey','_jzBrowserText',
//                              '_jzBrowserIme','_jzBrowserFocus','_jzBrowserResize']
//      (EMSCRIPTEN_KEEPALIVE 已能导出, 上面只是显式列一遍便于排查)
//   3) 双线程(-sPROXY_TO_PTHREAD): main()/业务循环在 worker, JZApplication::exec()
//      阻塞在 JZWebThread::run(); 本文件只做 DOM 事件转发(回调里调导出的 C 函数,
//      那些函数把事件投递到 worker) + JZCanvas2D 命令回放。页面需 COOP/COEP 头。
//      ⚠ 键盘返回值现在恒为"已接收", 原 preventDefault 判定需异步回传(待补);
//   4) 验证输入法: 点进文本框 -> 切中文 -> 打 "nihao" -> 应看到组字串 + 候选窗压在
//      输入行下方; 上屏后文本进控件, textarea 里不残留任何字符。
// ============================================================================
