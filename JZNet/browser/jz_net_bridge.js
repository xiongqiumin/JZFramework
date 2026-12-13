// =============================================================================
// JZNet 浏览器桥 —— C++ 侧的"传输层"由它代劳
//
// 角色: JZNetObject.cpp 在 Windows 上把 socket/事件交给 mongoose; 在 wasm 上交给本文件。
//   C++ -> JS: JZNet.httpRequest / wsOpen / wsSend / wsClose / abort
//   JS -> C++: Module._jz_net_on_event(kind, conn, ptr, len, code)  (事件回灌队列)
//
// 事件 kind(与 JZNetObjectBrowser.cpp 的 JzBrowserNetKind 一一对应):
//   1 HTTP_HEAD   2 HTTP_BODY   3 HTTP_DONE   4 HTTP_ERROR
//   5 WS_OPEN     6 WS_MSG      7 WS_CLOSE    8 WS_ERROR
//
// 为什么 HTTP 要自己拼响应头: 上层(JZNetworkAccessManager)拿的是**原始响应字节**,
// 自己用 mg_http_parse 解析。所以这里把 fetch 的 status/headers 重组成报文头,
// 并对 fetch 已经处理过的两个头做修正:
//   * 去掉 Transfer-Encoding —— fetch 的 body 已经是解好的, 留着上层会再按 chunked 解
//   * 去掉 Content-Encoding   —— 浏览器已自动解压, 留着上层会再解压一次
// =============================================================================
(function (global) {
  'use strict';

  var K = {
    HTTP_HEAD: 1,
    HTTP_BODY: 2,
    HTTP_DONE: 3,
    HTTP_ERROR: 4,
    WS_OPEN: 5,
    WS_MSG: 6,
    WS_CLOSE: 7,
    WS_ERROR: 8,
  };

  var enc = new TextEncoder();
  var httpConns = new Map(); // conn -> AbortController
  var wsConns = new Map();   // conn -> WebSocket

  // 排查桥接问题(事件没到 C++ / 到得不对)时打开
  var DEBUG = false;

  // 无头浏览器/自动化里拿不到 console 时的旁路: 置成 '/log' 之类的地址, 桥的每一步都 POST 回去
  // (test/net/ws/serve.py 有这个口子; 默认空 = 完全不发请求)
  var DEBUG_URL = '';
  function dbg(s) {
    if (!DEBUG_URL || typeof fetch !== 'function') return;
    var where = (typeof document !== 'undefined') ? 'main' : 'worker';
    try { fetch(DEBUG_URL + '?line=' + encodeURIComponent('[bridge ' + where + '] ' + s)); } catch (e) { }
  }

  function push(kind, conn, bytes, code) {
    var n = bytes ? bytes.length : 0;
    if (DEBUG && typeof console !== 'undefined')
      console.error('[jznet] push kind=' + kind + ' conn=' + conn + ' len=' + n);
    if (!n) {
      dbg('push call kind=' + kind + ' conn=' + conn);
      Module.ccall('jz_net_on_event', null,
        ['number', 'number', 'number', 'number', 'number'],
        [kind, conn >>> 0, 0, 0, code || 0]);
      return;
    }
    var p = Module._malloc(n);
    // HEAPU8 是 emcc 输出文件主作用域的变量(post-js 就在同一作用域里);
    // Module.HEAPU8 在新版 emscripten 里默认不导出, 所以优先用裸名, 再退回 Module。
    var mem = (typeof HEAPU8 !== 'undefined') ? HEAPU8 : Module.HEAPU8;
    mem.set(bytes, p);
    Module.ccall('jz_net_on_event', null,
      ['number', 'number', 'number', 'number', 'number'],
      [kind, conn >>> 0, p, n, code || 0]);
    Module._free(p);
  }

  function pushText(kind, conn, text, code) {
    push(kind, conn, enc.encode(text), code);
  }

  function rebuildHead(res) {
    var head = 'HTTP/1.1 ' + res.status + ' ' + (res.statusText || '') + '\r\n';
    res.headers.forEach(function (value, key) {
      var lk = key.toLowerCase();
      if (lk === 'transfer-encoding') return; // 已解码
      if (lk === 'content-encoding') return;   // 已解压
      head += key + ': ' + value + '\r\n';
    });
    return head + '\r\n';
  }

  var JZNet = {
    // 发一个 HTTP 请求。method/url/headersJson/body 都来自 C++ 侧解析出的请求报文。
    httpRequest: function (conn, method, url, headersJson, body) {
      var ctl = new AbortController();
      httpConns.set(conn, ctl);

      var headers = {};
      try { headers = JSON.parse(headersJson || '{}'); } catch (e) { headers = {}; }
      // 浏览器不允许设置的几个头(fetch 会自己带), 静默丢掉
      delete headers['host'];
      delete headers['content-length'];
      delete headers['connection'];

      var init = {
        method: method,
        headers: headers,
        signal: ctl.signal,
        credentials: 'include',   // 与桌面端一样带 cookie
        redirect: 'follow',
      };
      if (method !== 'GET' && method !== 'HEAD' && body && body.length) {
        init.body = body;
      }

      fetch(url, init).then(function (res) {
        pushText(K.HTTP_HEAD, conn, rebuildHead(res));
        if (!res.body || !res.body.getReader) {
          return res.arrayBuffer().then(function (ab) {
            var u8 = new Uint8Array(ab);
            if (u8.length) push(K.HTTP_BODY, conn, u8, 0);
          });
        }
        var reader = res.body.getReader();
        function pumpBody() {
          return reader.read().then(function (r) {
            if (r.done) return;
            if (r.value && r.value.length) push(K.HTTP_BODY, conn, r.value, 0);
            return pumpBody();
          });
        }
        return pumpBody();
      }).then(function () {
        push(K.HTTP_DONE, conn, null, 0);
      }).catch(function (e) {
        var msg = (e && e.message) ? e.message : String(e);
        if (e && e.name === 'AbortError') msg = 'aborted';
        pushText(K.HTTP_ERROR, conn, msg);
      }).then(function () {
        httpConns.delete(conn);
      });
    },

    abort: function (conn) {
      var ctl = httpConns.get(conn);
      if (ctl) ctl.abort();
      httpConns.delete(conn);
      var ws = wsConns.get(conn);
      if (ws) {
        try { ws.close(); } catch (e) { }
        wsConns.delete(conn);
      }
    },

    // protocols: 逗号分隔的子协议列表(可为空)。浏览器不允许自定义握手头,
    // 需要鉴权的端点请把 token 放到 URL query 或子协议里(见 docs)。
    wsOpen: function (conn, url, protocols) {
      var proto = undefined;
      if (protocols && protocols.length) {
        proto = protocols.split(',').filter(function (s) { return s.length > 0; });
        if (proto.length === 0) proto = undefined;
      }
      var ws;
      dbg('wsOpen conn=' + conn + ' url=' + url + (proto ? ' proto=' + proto : ''));
      try {
        ws = proto ? new WebSocket(url, proto) : new WebSocket(url);
      } catch (e) {
        dbg('wsOpen throw: ' + ((e && e.message) ? e.message : String(e)));
        pushText(K.WS_ERROR, conn, (e && e.message) ? e.message : String(e));
        return;
      }
      ws.binaryType = 'arraybuffer';
      wsConns.set(conn, ws);

      ws.onopen = function () {
        dbg('ws onopen conn=' + conn);
        push(K.WS_OPEN, conn, null, 0);
      };
      ws.onmessage = function (ev) {
        var n = (typeof ev.data === 'string') ? ev.data.length : (ev.data.byteLength || 0);
        dbg('ws onmessage conn=' + conn + ' len=' + n);
        if (typeof ev.data === 'string') push(K.WS_MSG, conn, enc.encode(ev.data), 1);
        else push(K.WS_MSG, conn, new Uint8Array(ev.data), 2);
      };
      ws.onclose = function (ev) {
        dbg('ws onclose conn=' + conn + ' code=' + (ev.code || 0));
        wsConns.delete(conn);
        push(K.WS_CLOSE, conn, null, ev.code || 0);
      };
      ws.onerror = function () {
        dbg('ws onerror conn=' + conn);
        pushText(K.WS_ERROR, conn, 'websocket error');
      };
    },

    wsSend: function (conn, bytes, isBinary) {
      var ws = wsConns.get(conn);
      if (!ws || ws.readyState !== 1 /* OPEN */) {
        dbg('wsSend dropped conn=' + conn + ' state=' + (ws ? ws.readyState : 'none'));
        return false;
      }
      try {
        // ⚠ -pthread 构建里 wasm 线性内存是 SharedArrayBuffer, 传进来的 typed view 也是"shared",
        //   而 WebSocket.send 明确拒绝 SharedArrayBuffer 视图("must not be shared")。
        //   所以先拷一份普通 Uint8Array 再发。
        var copy = new Uint8Array(bytes.length);
        copy.set(bytes);
        ws.send(isBinary ? copy : new TextDecoder().decode(copy));
        dbg('wsSend conn=' + conn + ' len=' + copy.length + ' bin=' + isBinary);
        return true;
      } catch (e) {
        dbg('wsSend throw: ' + e);
        return false;
      }
    },

    wsClose: function (conn, code, reason) {
      var ws = wsConns.get(conn);
      if (!ws) return;
      try { ws.close(code || 1000, reason || ''); } catch (e) { }
      wsConns.delete(conn);
    },

    // 诊断用
    httpPending: function () { return httpConns.size; },
    wsPending: function () { return wsConns.size; },
  };

  global.JZNet = JZNet;
})(typeof globalThis !== 'undefined' ? globalThis : this);
