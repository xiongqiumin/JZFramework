// JZCanvas2DBackend 的 JS 侧桥接。
// 在 wasm 启动前 loaded 即可：globalThis.JZCanvas2D = ...
(function (global) {
  'use strict';

  var canvases = Object.create(null);
  var images = Object.create(null);
  var currentId = null;
  var nextImageId = 1;

  function ctxOf(id) {
    var c = canvases[id] || document.getElementById(id);
    return c ? c.getContext('2d') : null;
  }

  function currentCtx() {
    return currentId ? ctxOf(currentId) : null;
  }

  function makeCanvas(w, h) {
    if (typeof OffscreenCanvas !== 'undefined') {
      return new OffscreenCanvas(Math.max(1, w), Math.max(1, h));
    }
    var c = document.createElement('canvas');
    c.width = Math.max(1, w);
    c.height = Math.max(1, h);
    return c;
  }

  function cssColor(r, g, b, a) {
    return 'rgba(' + (r | 0) + ',' + (g | 0) + ',' + (b | 0) + ',' + a + ')';
  }

  function addStops(gradient, stops) {
    for (var i = 0; i < stops.length; ++i) {
      var s = stops[i];
      gradient.addColorStop(s[0], cssColor(s[1], s[2], s[3], s[4]));
    }
    return gradient;
  }

  // 极简折行/省略：只按字符宽度切，够原型看效果；不追求 DirectWrite 的断行规则。
  function layoutLines(ctx, text, maxWidth, wrap, elideFlag) {
    if (!wrap || maxWidth <= 0) {
      if (maxWidth > 0 && ctx.measureText(text).width > maxWidth && elideFlag) {
        var s = text;
        while (s.length && ctx.measureText(s + '\u2026').width > maxWidth) {
          s = s.slice(0, -1);
        }
        return [s + '\u2026'];
      }
      return [text];
    }
    var lines = [];
    var line = '';
    for (var i = 0; i < text.length; ++i) {
      var ch = text[i];
      if (ch === '\n') { lines.push(line); line = ''; continue; }
      var next = line + ch;
      if (line && ctx.measureText(next).width > maxWidth) {
        lines.push(line);
        line = ch;
      } else {
        line = next;
      }
    }
    lines.push(line);
    return lines;
  }

  var api = {
    canvas: function (id) {
      return canvases[id] || document.getElementById(id) || null;
    },

    init: function (id, w, h) {
      var c = document.getElementById(id);
      if (!c) return false;
      c.width = w;
      c.height = h;
      canvases[id] = c;
      currentId = id;
      return !!c.getContext('2d');
    },

    initOffscreen: function (id, w, h) {
      var c = makeCanvas(w, h);
      c.width = w;
      c.height = h;
      canvases[id] = c;
      currentId = id;
      return !!c.getContext('2d');
    },

    resize: function (id, w, h) {
      var c = canvases[id];
      if (!c) return;
      c.width = w;
      c.height = h;
    },

    destroy: function (id) {
      delete canvases[id];
      if (currentId === id) currentId = null;
    },

    beginFrame: function (id, clear) {
      currentId = id;
      var ctx = currentCtx();
      if (!ctx) return;
      var c = canvases[id];
      ctx.setTransform(1, 0, 0, 1, 0, 0);
      ctx.globalAlpha = 1;
      ctx.globalCompositeOperation = 'source-over';
      if (clear) ctx.clearRect(0, 0, c.width, c.height);
    },

    endFrame: function () {},

    setTransform: function (a, b, c, d, e, f) {
      var ctx = currentCtx();
      if (ctx) ctx.setTransform(a, b, c, d, e, f);
    },

    save: function () { var ctx = currentCtx(); if (ctx) ctx.save(); },
    restore: function () { var ctx = currentCtx(); if (ctx) ctx.restore(); },

    clipRect: function (x, y, w, h) {
      var ctx = currentCtx();
      if (!ctx) return;
      ctx.beginPath();
      ctx.rect(x, y, w, h);
      ctx.clip();
    },

    setImageSmoothing: function (on) {
      var ctx = currentCtx();
      if (!ctx) return;
      ctx.imageSmoothingEnabled = !!on;
    },

    setGlobalAlpha: function (a) { var ctx = currentCtx(); if (ctx) ctx.globalAlpha = a; },
    setFillStyle: function (s) { var ctx = currentCtx(); if (ctx) ctx.fillStyle = s; },
    setStrokeStyle: function (s) { var ctx = currentCtx(); if (ctx) ctx.strokeStyle = s; },
    setLineWidth: function (w) { var ctx = currentCtx(); if (ctx) ctx.lineWidth = w; },
    setLineCap: function (v) { var ctx = currentCtx(); if (ctx) ctx.lineCap = v; },
    setLineJoin: function (v) { var ctx = currentCtx(); if (ctx) ctx.lineJoin = v; },
    setMiterLimit: function (v) { var ctx = currentCtx(); if (ctx) ctx.miterLimit = v; },
    setLineDash: function (a) { var ctx = currentCtx(); if (ctx) ctx.setLineDash(Array.from(a)); },

    beginPath: function () { var ctx = currentCtx(); if (ctx) ctx.beginPath(); },
    closePath: function () { var ctx = currentCtx(); if (ctx) ctx.closePath(); },
    moveTo: function (x, y) { var ctx = currentCtx(); if (ctx) ctx.moveTo(x, y); },
    lineTo: function (x, y) { var ctx = currentCtx(); if (ctx) ctx.lineTo(x, y); },
    bezierCurveTo: function (a, b, c, d, e, f) {
      var ctx = currentCtx(); if (ctx) ctx.bezierCurveTo(a, b, c, d, e, f);
    },
    quadraticCurveTo: function (a, b, c, d) {
      var ctx = currentCtx(); if (ctx) ctx.quadraticCurveTo(a, b, c, d);
    },
    fill: function (evenOdd) {
      var ctx = currentCtx(); if (ctx) ctx.fill(evenOdd ? 'evenodd' : 'nonzero');
    },
    stroke: function () { var ctx = currentCtx(); if (ctx) ctx.stroke(); },

    fillRect: function (x, y, w, h) { var ctx = currentCtx(); if (ctx) ctx.fillRect(x, y, w, h); },
    strokeRect: function (x, y, w, h) { var ctx = currentCtx(); if (ctx) ctx.strokeRect(x, y, w, h); },

    roundRectPath: function (x, y, w, h, r) {
      var ctx = currentCtx();
      if (!ctx) return;
      r = Math.max(0, Math.min(r, Math.min(w, h) * 0.5));
      ctx.beginPath();
      if (ctx.roundRect) {
        ctx.roundRect(x, y, w, h, r);
        return;
      }
      ctx.moveTo(x + r, y);
      ctx.lineTo(x + w - r, y);
      ctx.arcTo(x + w, y, x + w, y + r, r);
      ctx.lineTo(x + w, y + h - r);
      ctx.arcTo(x + w, y + h, x + w - r, y + h, r);
      ctx.lineTo(x + r, y + h);
      ctx.arcTo(x, y + h, x, y + h - r, r);
      ctx.lineTo(x, y + r);
      ctx.arcTo(x, y, x + r, y, r);
      ctx.closePath();
    },

    arc: function (cx, cy, r, a0, a1) {
      var ctx = currentCtx();
      if (ctx) { ctx.beginPath(); ctx.arc(cx, cy, Math.max(0, r), a0, a1, false); }
    },

    fillEllipse: function (cx, cy, rx, ry) {
      var ctx = currentCtx();
      if (!ctx) return;
      ctx.beginPath();
      if (ctx.ellipse) ctx.ellipse(cx, cy, Math.max(0, rx), Math.max(0, ry), 0, 0, Math.PI * 2);
      else ctx.arc(cx, cy, Math.max(0, rx), 0, Math.PI * 2);
      ctx.fill();
    },

    createLinearGradient: function (x0, y0, x1, y1, stops) {
      var ctx = currentCtx();
      if (!ctx) return '#000';
      return addStops(ctx.createLinearGradient(x0, y0, x1, y1), stops);
    },

    createRadialGradient: function (x0, y0, r0, x1, y1, r1, stops) {
      var ctx = currentCtx();
      if (!ctx) return '#000';
      return addStops(ctx.createRadialGradient(x0, y0, r0, x1, y1, r1), stops);
    },

    uploadRGBA: function (view, w, h) {
      var bytes = new Uint8ClampedArray(view); // 立刻拷贝，脱离 WASM 内存视图
      var imgData = new ImageData(bytes, w, h);
      var c = makeCanvas(w, h);
      c.getContext('2d').putImageData(imgData, 0, 0);
      var id = nextImageId++;
      images[id] = c;
      return id;
    },

    drawImage: function (id) {
      var ctx = currentCtx();
      var img = images[id];
      if (!ctx || !img) return;
      var a = arguments;
      if (a.length >= 9) {
        ctx.drawImage(img, a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]);
      } else {
        ctx.drawImage(img, a[1], a[2], a[3], a[4]);
      }
    },

    drawText: function (text, x, y, w, h, flags, font, r, g, b, a) {
      var ctx = currentCtx();
      if (!ctx) return;
      ctx.save();
      ctx.font = font;
      ctx.fillStyle = cssColor(r, g, b, a);

      var halign = 'left';
      if (flags & 0x0004) halign = 'center';
      else if (flags & 0x0002) halign = 'right';
      ctx.textAlign = halign;

      var baseline = 'top';
      if (flags & 0x0040) baseline = 'middle';
      else if (flags & 0x0020) baseline = 'bottom';
      else if (flags === 0) baseline = 'alphabetic';
      ctx.textBaseline = baseline;

      var anchorX = x;
      if (flags) {
        if (halign === 'center') anchorX = x + w * 0.5;
        else if (halign === 'right') anchorX = x + w;
      }
      var anchorY = (flags === 0) ? (y + (parseInt(font, 10) || 12)) : y;

      var elide = (flags & 0x0200) || (flags & 0x0400) || (flags & 0x0800);
      var lines = layoutLines(ctx, text, flags ? w : 0, !!(flags & 0x0100), elide);
      var lh = (parseInt(font, 10) || 12) * 1.2;
      for (var i = 0; i < lines.length; ++i) {
        var ly = anchorY;
        if (baseline === 'middle') ly = anchorY + h * 0.5 - (lines.length - 1) * lh * 0.5;
        else if (baseline === 'bottom') ly = anchorY + h - (lines.length - 1) * lh;
        else if (baseline === 'top') ly = anchorY + i * lh;
        ctx.fillText(lines[i], anchorX, ly);
      }
      ctx.restore();
    }
  };

  global.JZCanvas2D = api;
})(typeof globalThis !== 'undefined' ? globalThis : this);
