/* 通用按需列表 —— 首屏数据由调用方给, 之后按游标双向翻页 + overscan 缓冲 + 局部 patch。
 *
 * 数据层只维护 Map<key,item> + 游标 + hasMore; DOM 层只做 append/prepend/upsert/remove
 * 的局部 patch, 不整栏 innerHTML 重建。行 HTML 由 renderRow 生成(复用各页面现有模板)。
 *
 * 用法:
 *   var list = JZ.lazyList.create({
 *     mount: element,                       // 滚动容器
 *     keyOf: function(m){ return m.id; },
 *     renderRow: function(m){ return '<div data-id="...">...</div>'; },
 *     fetchPage: function(dir, cursor, size){ return promise of
 *        { items: [...], cursor: next, hasMore: bool }; },   // 可选, 不传就不翻页
 *     pageSize: 40, overscan: 1,            // 每次取 (1+overscan) 页作为内存缓冲
 *     onPatch: function(op, nodes) {},      // patch 后钩子(重扫 IO / 贴底等)
 *     emptyHtml: '...'
 *   });
 *   list.setItems(initial);                 // 首屏(不触发 fetchPage)
 *   list.setCursor(prev, next, hasPrev, hasNext);
 *   list.append(xs); list.prepend(xs); list.upsert(x); list.remove(key);
 *   list.loadPrev(); list.loadNext();
 *
 * ⚠ 这是"数据窗口 + DOM 局部更新", 不是真虚拟滚动(不卸载视口外节点):
 *   聊天卡片高度不定且含 iframe/图片, 卸载会打断预览与滚动锚点。
 *   overscan 在这里 = 每次多取一页数据缓存在内存, 避免频繁请求。
 */
(function () {
  'use strict';
  var JZ = window.JZ || (window.JZ = {});
  var uid = 0;

  function create(opt) {
    var mount = opt.mount;
    if (!mount) throw new Error('lazyList: mount 不能为空');
    var keyOf = opt.keyOf || function (x) { return x && x.id; };
    var renderRow = opt.renderRow;
    var fetchPage = opt.fetchPage;
    var pageSize = opt.pageSize || 40;
    var overscan = opt.overscan == null ? 1 : opt.overscan;
    var onPatch = opt.onPatch || function () {};
    var emptyHtml = opt.emptyHtml || '';

    var items = [];                    // 当前已加载, 顺序 = DOM 顺序
    var byKey = Object.create(null);
    var prevCursor = null, nextCursor = null;
    var hasPrev = false, hasNext = false;
    var loadingPrev = false, loadingNext = false;
    var epoch = ++uid;

    function key(x) { return String(keyOf(x)); }
    function rowEl(k) {
      return mount.querySelector('[data-id="' + String(k).replace(/"/g, '\\"') + '"]');
    }
    function dropEmpty() {
      var e = mount.querySelector('.jz-lazy-empty');
      if (e && e.parentNode) e.parentNode.removeChild(e);
    }
    function ensureEmpty() {
      if (items.length || !emptyHtml || mount.querySelector('.jz-lazy-empty')) return;
      mount.insertAdjacentHTML('afterbegin', '<div class="jz-lazy-empty">' + emptyHtml + '</div>');
    }
    function rowNodes(xs) {
      var out = [];
      xs.forEach(function (x) { var el = rowEl(key(x)); if (el) out.push(el); });
      return out;
    }

    // atEnd=true → 插到容器尾部(消息流: 旧→新); false → 插到头部(倒序列表: 新→旧)。
    function addRows(xs, atEnd) {
      var add = [];
      (xs || []).forEach(function (x) { if (x && !byKey[key(x)]) add.push(x); });
      if (!add.length) return [];
      var html = add.map(renderRow).join('');
      mount.insertAdjacentHTML(atEnd ? 'beforeend' : 'afterbegin', html);
      add.forEach(function (x) {
        byKey[key(x)] = x;
        if (atEnd) items.push(x); else items.unshift(x);
      });
      dropEmpty();
      onPatch(atEnd ? 'append' : 'prepend', rowNodes(add));
      return add;
    }

    function upsert(x) {
      if (!x) return false;
      var k = key(x), el = rowEl(k);
      if (el) {
        var tmp = document.createElement('div');
        tmp.innerHTML = renderRow(x);
        var fresh = tmp.firstElementChild;
        if (!fresh) return false;
        el.parentNode.replaceChild(fresh, el);
        byKey[k] = x;
        for (var i = 0; i < items.length; i++) {
          if (key(items[i]) === k) { items[i] = x; break; }
        }
        onPatch('upsert', [fresh]);
        return true;
      }
      return addRows([x], true).length > 0;
    }

    function remove(k) {
      k = String(k);
      var el = rowEl(k);
      if (el && el.parentNode) el.parentNode.removeChild(el);
      if (byKey[k]) delete byKey[k];
      for (var i = 0; i < items.length; i++) {
        if (key(items[i]) === k) { items.splice(i, 1); break; }
      }
      ensureEmpty();
      onPatch('remove', []);
    }

    function setItems(list) {
      epoch++;
      loadingPrev = loadingNext = false;
      items.length = 0;                // 原地清空: 外部持有的 items 引用始终有效
      byKey = Object.create(null);
      (list || []).forEach(function (x) {
        if (!x || byKey[key(x)]) return;
        byKey[key(x)] = x;
        items.push(x);
      });
      mount.innerHTML = items.length ? items.map(renderRow).join('')
        : (emptyHtml ? '<div class="jz-lazy-empty">' + emptyHtml + '</div>' : '');
      onPatch('replace', []);
    }

    function load(dir) {
      var busy = dir === 'prev' ? loadingPrev : loadingNext;
      var cursor = dir === 'prev' ? prevCursor : nextCursor;
      var more = dir === 'prev' ? hasPrev : hasNext;
      if (busy || !more || cursor == null || !fetchPage) return Promise.resolve(null);
      if (dir === 'prev') loadingPrev = true; else loadingNext = true;
      var mine = epoch;
      var size = Math.max(1, pageSize * (1 + overscan));
      var h0 = mount.scrollHeight, top0 = mount.scrollTop;
      return Promise.resolve(fetchPage(dir, cursor, size)).then(function (r) {
        if (dir === 'prev') loadingPrev = false; else loadingNext = false;
        if (mine !== epoch) return null;        // 期间换群/换任务: 丢弃旧结果
        r = r || {};
        var got = r.items || [];
        if (dir === 'prev') {
          addRows(got, false);
          if (r.cursor != null) prevCursor = r.cursor;
          hasPrev = !!r.hasMore;
          mount.scrollTop = top0 + (mount.scrollHeight - h0);   // 滚动锚点
        } else {
          addRows(got, true);
          if (r.cursor != null) nextCursor = r.cursor;
          hasNext = !!r.hasMore;
        }
        return got;
      }, function () {
        if (dir === 'prev') loadingPrev = false; else loadingNext = false;
        return null;
      });
    }

    return {
      get items() { return items; },
      setItems: setItems,
      upsert: upsert,
      remove: remove,
      append: function (xs) { return addRows(xs, true); },
      prepend: function (xs) { return addRows(xs, false); },
      loadPrev: function () { return load('prev'); },
      loadNext: function () { return load('next'); },
      setCursor: function (prev, next, hasP, hasN) {
        prevCursor = prev; nextCursor = next;
        hasPrev = !!hasP; hasNext = !!hasN;
      },
      destroy: function () { epoch++; items.length = 0; byKey = Object.create(null); }
    };
  }

  JZ.lazyList = { create: create };

  /* ---- 单向 keyed 子节点补丁(数据与显示分离) ----
     items: [{ key, html }], 顺序即目标 DOM 顺序; html 须为单个根元素。
     只替换 html 变化的、插入新增的、删除消失的 key, 未变节点的 DOM 完全不碰,
     于是 hover / 焦点 / <details open> / 滚动位置都保住, 不再整容器 innerHTML 闪。
     与 lazyList 同源思想, 但更通用: 不负责翻页/游标, 只做「数据数组 -> 子节点」的 patch。 */
  function htmlToNode(html) {
    var tpl = document.createElement('template');
    tpl.innerHTML = html;
    return tpl.content.firstElementChild;
  }
  function patchChildren(container, items) {
    items = items || [];
    var oldMap = Object.create(null);
    for (var i = 0; i < container.children.length; i++) {
      var k = container.children[i].getAttribute('data-jz-key');
      if (k != null) oldMap[k] = container.children[i];
    }
    var want = Object.create(null);
    var added = 0, removed = 0, updated = 0;
    var anchor = null;                       // 从后往前对齐, anchor = 下一个已就位的节点
    for (var i = items.length - 1; i >= 0; i--) {
      var it = items[i];
      if (!it) continue;
      var key = String(it.key);
      want[key] = true;
      var el = oldMap[key];
      if (el) {
        if (el.__jzHtml !== it.html) {
          var fresh = htmlToNode(it.html);
          if (!fresh) continue;
          fresh.setAttribute('data-jz-key', key);
          fresh.__jzHtml = it.html;
          el.parentNode.replaceChild(fresh, el);
          el = fresh; updated++;
        }
        if (el.nextSibling !== anchor) container.insertBefore(el, anchor);
      } else {
        var fresh = htmlToNode(it.html);
        if (!fresh) continue;
        fresh.setAttribute('data-jz-key', key);
        fresh.__jzHtml = it.html;
        container.insertBefore(fresh, anchor);
        el = fresh; added++;
      }
      anchor = el;
    }
    // 删掉已消失的 key(以及容器里残留的非托管节点, 如空态占位)
    for (var i = 0; i < container.children.length; ) {
      var c = container.children[i];
      var ck = c.getAttribute('data-jz-key');
      if (ck == null || !want[ck]) { container.removeChild(c); removed++; }
      else i++;
    }
    return { changed: !!(added || removed || updated), added: added, removed: removed, updated: updated };
  }

  JZ.patchChildren = patchChildren;
})();
