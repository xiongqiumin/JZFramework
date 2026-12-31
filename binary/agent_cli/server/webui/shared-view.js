/* ===========================================================================
   shared-view.js —— 桌面 / 手机共用的端无关展示组件
   只做数据到 HTML 的转换与输入/附件/模型/Goal 等通用控件；不关心页面布局。
   依赖 app.js 的通用核心状态与函数。
   ========================================================================== */
/* 工具块末尾的展开/收起箭头(HTML 片段, 复制与验证输出共用)。 */
const TOOL_CHEV = '<button class="cs-tool__chev" type="button" title="展开/收起" aria-label="展开/收起"></button>';
/* 工具块「复制」的内容 = 命令 + 输出两段, 中间空一行。
   args 是 JSON 对象时: 只有一个字符串字段(terminal 的 cmd、read_file 的 path 之类)
   就直接给字段值, 免得贴出来是一串转义; 其余按缩进 JSON 摆开。 */
function toolCopyText(b) {
  const name = b.name || 'tool';
  let arg = b.args;
  if (arg && typeof arg === 'object') {
    const keys = Object.keys(arg);
    if (keys.length === 1 && typeof arg[keys[0]] === 'string') arg = arg[keys[0]];
    else { try { arg = JSON.stringify(arg, null, 2); } catch (e) { arg = String(arg); } }
  } else {
    arg = arg == null ? '' : String(arg);
  }
  const head = name + (arg ? (arg.indexOf('\n') >= 0 ? '\n' + arg : ' ' + arg) : '');
  const out = b.result == null ? '' : String(b.result);
  return head + (out ? '\n\n' + out : '');
}
function blockHtml(b, key, open) {
  const attr = open ? ' open' : '';
  // 内容太大时服务端只推了前 512 字节: 小中等的滚到可见自动回拉, 确实大的保留点击确认。
  const loadSeq = b.truncated ? (b.resultSeq || b.seq || 0) : 0;
  const loadKey = AG.sel + ':' + loadSeq;
  const tooLarge = (Number(b.bytes) || 0) > AUTO_LOAD_MAX;
  const tried = FULL_LOAD_TRIED.has(loadKey);
  const autoLoad = !!loadSeq && !tooLarge && !tried;
  const more = b.truncated
    ? `<div class="cs-load${autoLoad ? ' cs-load--auto' : ''}" data-seq="${loadSeq}">`
      + (tooLarge ? `内容很大（${fmtBytes(b.bytes)}），点击加载完整内容`
        : tried ? `内容较大（${fmtBytes(b.bytes)}），自动加载失败，点击重试`
          : `内容较大（${fmtBytes(b.bytes)}），滚动到此处自动加载`)
      + `</div>`
    : '';
  if (b.kind === 'thinking') {
    return `<details class="cs-think" data-open="${esc(key)}"${attr}>
      <summary>思考（${b.text.length} 字${b.truncated ? '，已截断' : ''}）</summary>
      <div class="cs-think__body">${richHtml(b.text)}${more}</div></details>`;
  }
  if (b.kind === 'reply') {
    // 标准 Markdown 渲染: 图片按 ![alt](url) 原地显示, 链接按 [label](url) 可点,
    // 不再额外从正文抽 /space 媒体链接拼到末尾。
    const text = b.text || '…';
    return `<div class="jz-msg jz-msg--agent"><div class="jz-bubble">${richHtml(text)}${more}</div></div>`;
  }
  if (b.kind === 'user') {
    // 正文里的 [图N] 是发送时由 {{img:N}} 换来的编号(见 JZ.splitImgTokens) —— 渲染回小缩略图,
    // 让"这句话配哪张图"在会话区也看得出来。b.images 的顺序与编号一一对应。
    const imgs = b.images || [];
    let n = 0;
    const bodyHtml = esc(b.text || '').replace(/\[图(\d+)\]/g, (all, k) => {
      const src = imgs[Number(k) - 1];
      if (!src) return all;
      n++;
      return `<img class="cs-inline-img" src="${esc(src)}" alt="[图${k}]">`;
    });
    // 没被正文引用的图(拖进来但没落位): 排在末尾, 不静默丢掉
    const rest = imgs.slice(n).map(src => `<img class="cs-inline-img" src="${esc(src)}" alt="">`).join('');
    // 其余附件(文件在公共空间: 音视频给播放器, 文档/其他给下载链接)
    const media = (b.media || []).map(a => chatMediaHtml(a)).join('');
    return `<div class="jz-msg jz-msg--user"><div class="jz-bubble">${bodyHtml}${rest}${media}</div></div>`;
  }
  if (b.kind === 'tool') {
    const dot = b.result === null ? 'run' : (b.ok ? 'ok' : 'fail');
    const head = (b.name ? '<code>' + esc(b.name) + '</code>' : '<span class="muted">工具</span>')
      + (b.args ? ' <span class="muted cs-tool__args">' + esc(String(b.args).slice(0, 140)) + '</span>' : '');
    // 复制按钮: 贴着 summary 右侧, 悬停才出现(见 app.css .cs-tool__copy)。
    // 复制的是**命令 + 输出**: 只有结果的话贴出去看不出当时跑了什么。
    if (b.result != null) TOOL_OUT[key] = toolCopyText(b);
    const copy = b.result == null ? ''
      : `<button class="cs-tool__copy" type="button" data-copy="${esc(key)}" title="复制命令和输出">复制</button>`;
    // 展开/收起箭头: 常显, 而且只有点它才 toggle(见 renderThread 里的 summary 监听)。
    return `<details class="cs-tool" data-open="${esc(key)}"${attr}>
      <summary><span class="cs-tool__dot ${dot}"></span>${head}${copy}${TOOL_CHEV}</summary>
      <pre class="jz-log">${esc(b.result == null ? '（等待结果…）' : (b.result || '（空）'))}</pre>${more}
    </details>`;
  }
  if (b.kind === 'verify_start') {
    // 验证进行中: 可点击跳到独立验证子任务上下文看 goal 的推理/核验/verdict
    const href = b.verifyTaskId
      ? '/agent?id=' + encodeURIComponent(AG.id || '') + '&task=' + encodeURIComponent(b.verifyTaskId)
      : '';
    return `<div class="cs-verify"><div class="jz-step cs-step--verify"><span class="jz-step__dot"></span>
        <span class="jz-step__tag">验证中</span>
        <div class="jz-step__body">${href
          ? `<a class="cs-verify__link" href="${esc(href)}" target="_blank" rel="noopener">查看验证上下文 ↗</a>`
          : '正在验收…'}</div>
      </div></div>`;
  }
  if (b.kind === 'verify') {
    const verdict = b.passed ? '通过' : ('未通过' + (b.exit != null ? '（退出码 ' + esc(String(b.exit)) + '）' : ''));
    const label = (b.output || '').indexOf('[LLM 验证]') === 0 ? 'LLM 验证' : '验证命令';
    const round = (Number(b.round) || 0) + 1;
    const href = b.verifyTaskId
      ? '/agent?id=' + encodeURIComponent(AG.id || '') + '&task=' + encodeURIComponent(b.verifyTaskId)
      : '';
    // 单根容器(patchChildren 要求每项单根), 内部 gap 与 .cs-conv 一致, 视觉等价
    return `<div class="cs-verify"><div class="jz-step cs-step--verify"><span class="jz-step__dot"></span>
        <span class="jz-step__tag">验证 ${round}</span>
        <div class="jz-step__body">${esc(label + ' · ' + verdict)}${href
          ? ` <a class="cs-verify__link" href="${esc(href)}" target="_blank" rel="noopener">查看验证上下文 ↗</a>`
          : ''}</div>
      </div>${b.output ? `<pre class="jz-log cs-verify-out">${esc(b.output)}</pre>` : ''}</div>`;
  }
  const txt = String(b.text == null ? '' : b.text);
  return `<div class="jz-step cs-step--${esc(b.type || 'event')}">
      <span class="jz-step__dot"></span>
      <span class="jz-step__tag">${esc(stepLabel(b.type))}</span>
      <div class="jz-step__body">${esc(txt.length > 900 ? txt.slice(0, 900) + ' …' : txt)}</div>
    </div>`;
}
/* 会话区 = 外壳(.cs-task) + 一组 keyed 块(.cs-conv)。
   块列表交给 JZ.patchChildren 做单向 diff, 未变块的 DOM 不碰 —— 工具块上的
   「复制」按钮 hover 态、折叠态、滚动位置都保住, 流式接收时不再整屏闪。
   TOOL_OUT 只在切换任务时清空, 同任务内由 blockHtml 增量补写。 */
function convItems(t) {
  const id = taskId(t);
  const running = isRunning(t);
  const blocks = groupEvents(t);
  const hasReply = blocks.some(b => b.kind === 'reply');
  const hasVerify = blocks.some(b => b.kind === 'verify');
  const items = blocks.map((b, i) => {
    const key = id + ':' + (b.key != null ? b.key : i);
    return { key, html: blockHtml(b, key, !!AG.openMap[key]) };
  });
  if (!items.length) {
    const key = id + ':__empty';
    items.push({ key, html: running
      ? `<div class="jz-bubble cs-live"><span class="cs-dot cs-dot--run"></span>${esc(stateText(t))}…</div>`
      : `<div class="jz-bubble" style="color:var(--jz-muted)">（没有过程记录）</div>` });
  }
  // 历史任务(cli 的 recent)没有逐轮事件: 用最终回复/验证输出兜底
  const finalReply = (!running && !hasReply) ? replyText(t) : '';
  if (finalReply) items.push({ key: id + ':__final',
    html: `<div class="jz-msg jz-msg--agent"><div class="jz-bubble">${richHtml(finalReply)}</div></div>` });
  const vout = (!running && !hasVerify) ? verifyText(t) : '';
  if (vout) items.push({ key: id + ':__vout',
    html: `<details class="cs-tool"><summary>验证输出${TOOL_CHEV}</summary><pre class="jz-log">${esc(vout)}</pre></details>` });
  return items;
}
function convTailHtml(t) {
  const err = !isRunning(t) ? statusMessage(t) : '';
  const metaTxt = taskMetaText(t);
  return {
    err: err ? `<div class="jz-msg jz-msg--error"><div class="jz-bubble">${esc(err)}</div></div>` : '',
    meta: `<div class="jz-msg__meta cs-task__meta">
      <span class="jz-badge ${BADGE[stateOf(t)] || ''}">${esc(stateText(t))}</span>
      ${metaTxt ? `<span title="${esc(taskUsageTip(t))}">${esc(metaTxt)}</span>` : ''}
      ${taskContextRing(t)}
    </div>`
  };
}
function convShellHtml(t) {
  const tail = convTailHtml(t);
  return `<div class="cs-task" data-task="${esc(taskId(t))}">
    <div class="cs-conv"></div>${tail.err}${tail.meta}
  </div>`;
}
/* 外壳尾部(error / meta)不含 hover 复制按钮, 按 html 缓存增量替换即可 */
function setHtmlMarked(el, html) {
  if (el && el.__jzHtml === html) return el;
  const wrap = document.createElement('div');
  wrap.innerHTML = html;
  const fresh = wrap.firstElementChild;
  if (!fresh || !el) return el;
  fresh.__jzHtml = html;
  el.parentNode.replaceChild(fresh, el);
  return fresh;
}
function welcomeHtml() {
  return `<div class="jz-empty cs-welcome">
    <div class="cs-welcome__logo">JZ</div>
    <div class="cs-welcome__title">给 agent 派活</div>
    <div>在下面写清楚要做的事，${UI.isMobile ? '点「发送」按钮' : 'Enter 发送'}。每提交一次 = 一个任务队列。</div>
    <div class="cs-welcome__tips">
      ${UI.isMobile
        ? '看某条任务的多轮对话：点顶栏 <b>☰</b>（会话记录）；开新任务点 <b>＋</b>。'
        : '点左边某条任务看它内部的多轮对话。'}
    </div>
  </div>`;
}

/* ---------------- 附图（多模态） ----------------
   上限与后端 JZAgentCli::extractImages 对齐: 8 张 / 单张 8M 字符(data URL)。
   前端先拦一道, 省得几 MB 的图传完才被后端 400 打回。 */
const IMG_MAX = 8;
const IMG_MAX_CHARS = 8 * 1024 * 1024;
let PENDING_IMGS = [];      // [{name, dataUrl, w, h, bytes}]

function fmtBytes(n) {
  if (!n) return '未知大小';
  if (n < 1024) return n + ' B';
  if (n < 1024 * 1024) return Math.round(n / 1024) + ' KB';
  return (n / 1024 / 1024).toFixed(1) + ' MB';
}

/* 输入框内的缩略图条: 图片缩略图 + 音视频图标块, 共用同一条带。
   实现在下面的 renderMedia() 里(函数声明提升, 所以这里能直接调)。 */
function renderImgs() {
  renderMedia();
}

function clearImgs() {
  PENDING_IMGS = [];
  renderImgs();
}

function readImageFile(file) {
  return new Promise((resolve, reject) => {
    const fr = new FileReader();
    fr.onerror = () => reject(new Error('读取失败'));
    fr.onload = () => {
      const dataUrl = String(fr.result || '');
      const probe = new Image();
      const done = (w, h) => resolve({
        name: file.name || '粘贴的图片', dataUrl, w, h, bytes: file.size || 0
      });
      probe.onload = () => done(probe.naturalWidth, probe.naturalHeight);
      probe.onerror = () => done(0, 0);
      probe.src = dataUrl;
    };
    fr.readAsDataURL(file);
  });
}

async function addImageFiles(files) {
  const msg = $('msg');
  const picked = Array.from(files || []).filter(f => f && /^image\//.test(f.type || ''));
  if (!picked.length) { msg.textContent = '只能加图片文件'; return; }
  const caret = saveEditorCaret();
  for (const f of picked) {
    if (PENDING_IMGS.length >= IMG_MAX) { msg.textContent = `最多 ${IMG_MAX} 张图`; break; }
    try {
      const im = await readImageFile(f);
      if (im.dataUrl.length > IMG_MAX_CHARS) {
        msg.textContent = `「${im.name}」太大（超过 8MB），压缩后再试`;
        continue;
      }
      im.name = randomImgName(f);
      PENDING_IMGS.push(im);
      insertEditorHtml(imgChipHtml(im, PENDING_IMGS.length - 1) + '\u200b', caret);
      msg.textContent = '';
    } catch (e) {
      msg.textContent = '有一张图没读出来：' + (e && e.message ? e.message : e);
    }
  }
  renderImgs();
}

/* ---- 控制台富文本输入框(contenteditable): 图片是内联 chip ----
   粘贴/选进来的图片读成 data URL 存进 PENDING_IMGS, 在光标处插一个不可编辑的 chip
   (图标 + 随机名, 类似剪贴板给的 UUID.png), 发送时按 chip 出现顺序还原成 [图N] + images 数组。
   群聊(/chat)仍用 textarea + {{img:N}}, 两边互不影响。 */
const IMG_CHIP_ICON = '<svg viewBox="0 0 16 16" width="14" height="14" fill="none" '
  + 'stroke="currentColor" stroke-width="1.3" aria-hidden="true">'
  + '<rect x="2" y="2.5" width="12" height="11" rx="1.6"/>'
  + '<circle cx="5.8" cy="6" r="1.1"/>'
  + '<path d="M2.5 11.5 6 8.4l2.4 2.2 2-1.8L13.5 11"/></svg>';

// 剪贴板图片给的那种随机名(UUID.png), 仅用于 chip 显示与 @image: 标记
function randomImgName(file) {
  const m = /\.[a-z0-9]{2,5}$/i.exec((file && file.name) || '');
  const ext = m ? m[0].toLowerCase() : '.png';
  let u = '';
  try { if (window.crypto && crypto.randomUUID) u = crypto.randomUUID().toUpperCase(); } catch (e) {}
  if (!u) {
    const hex = '0123456789ABCDEF';
    u = 'XXXXXXXX-XXXX-4XXX-YXXX-XXXXXXXXXXXX'.replace(/[XY]/g, (c) => {
      const r = Math.floor(Math.random() * 16);
      return (c === 'X' ? r : (r & 3 | 8)).toString(16).toUpperCase();
    });
  }
  return u + ext;
}

function imgChipHtml(im, idx) {
  return '<span class="cs-img-chip" contenteditable="false" data-img="' + idx + '"'
    + ' title="' + esc(im.name) + '">' + IMG_CHIP_ICON
    + '<span class="cs-img-chip__name">' + esc(im.name) + '</span></span>';
}

function saveEditorCaret() {
  const sel = window.getSelection();
  return sel && sel.rangeCount ? sel.getRangeAt(0).cloneRange() : null;
}

// 在指定光标处(或编辑器末尾)插 HTML 片段, 并把光标移到其后
function insertEditorHtml(html, range) {
  const ed = $('fPrompt');
  if (!ed) return;
  let r = range;
  if (!r || !ed.contains(r.startContainer)) {
    r = document.createRange();
    r.selectNodeContents(ed);
    r.collapse(false);
  }
  r.deleteContents();
  const frag = document.createRange().createContextualFragment(html);
  const last = frag.lastChild;
  r.insertNode(frag);
  if (last) {
    r.setStartAfter(last); r.collapse(true);
    const sel = window.getSelection();
    if (sel) { sel.removeAllRanges(); sel.addRange(r); }
  }
  if (COMPOSER) COMPOSER.grow();
}

// 从 contenteditable 按顺序提取正文 + 图片: chip -> @image:<name>, 收集 dataUrl。
// 与 sendMessage 链路一致: 正文里的 @image: 由 splitImageMarkers 还原成 [图N] + images。
function richEditorText(ed) {
  let out = '';
  const imgs = [];
  function walk(node) {
    if (node.nodeType === 3) { out += node.nodeValue.replace(/\u200b/g, ''); return; }
    if (node.nodeType !== 1) return;
    if (node.classList && node.classList.contains('cs-img-chip')) {
      const idx = Number(node.getAttribute('data-img'));
      const im = PENDING_IMGS[idx];
      out += '@image:' + (im ? im.name : 'image.png');
      imgs.push(im ? im : { name: 'image.png', dataUrl: '' });
      return;
    }
    const tag = node.tagName;
    if (tag === 'BR') { out += '\n'; return; }
    const block = tag === 'DIV' || tag === 'P';
    if (block && out && !out.endsWith('\n')) out += '\n';
    for (const c of node.childNodes) walk(c);
    if (block && out && !out.endsWith('\n')) out += '\n';
  }
  walk(ed);
  return { text: out.trim(), images: imgs };
}

// 把正文里的 @image:<name> 按出现顺序还原成 [图N](给模型看的编号) + dataUrl 数组。
function splitImageMarkers(text, images) {
  const out = [];
  let missing = 0;
  const body = String(text == null ? '' : text).replace(/@image:([^\s@]+)/g, (all, name) => {
    const idx = images.findIndex(im => im.name === name);
    if (idx < 0) { missing++; return all; }
    out.push(images[idx].dataUrl || images[idx]);
    return '[图' + out.length + ']';
  });
  return { text: body, images: out, missing: missing };
}

// 粘贴的图片内联成 chip: 读成 data URL 存进 PENDING_IMGS, 在光标处插 chip。
function pasteImageInline(file, done) {
  const msg = $('msg');
  const caret = saveEditorCaret();   // 异步读图前先存光标
  if (PENDING_IMGS.length >= IMG_MAX) { if (msg) msg.textContent = `最多 ${IMG_MAX} 张图`; done(''); return; }
  readImageFile(file).then((im) => {
    if (im.dataUrl.length > IMG_MAX_CHARS) {
      if (msg) msg.textContent = `「${im.name}」太大（超过 8MB），压缩后再试`;
      done(''); return;
    }
    im.name = randomImgName(file);
    PENDING_IMGS.push(im);
    insertEditorHtml(imgChipHtml(im, PENDING_IMGS.length - 1) + '\u200b', caret);
    if (msg) msg.textContent = '';
    done('');
  }).catch(() => {
    if (msg) msg.textContent = '图片没读出来';
    done('');
  });
}

/* 读成 base64(不带 data URL 前缀)。与群聊 chat.js 里那个同名函数同一个写法,
   只是传文件内容给 /api/space/files/upload —— 那边要的是裸 base64。 */
function readFileBase64(file) {
  return new Promise((resolve, reject) => {
    const fr = new FileReader();
    fr.onerror = () => reject(new Error('读取失败'));
    fr.onload = () => {
      const s = String(fr.result || '');
      const comma = s.indexOf(',');
      resolve(comma >= 0 ? s.slice(comma + 1) : s);
    };
    fr.readAsDataURL(file);
  });
}

/* ---------------- 媒体附件（控制台的音频/视频） ----------------
   与"附图"是**两条不同的路**, 别混:
     图片 → data URL 直接进任务请求的 images 字段, 喂给多模态模型(vision)看图;
     音视频 → 太大(一条 10MB 视频 base64 后 13MB), 先传到公共空间
              (/api/space/files/upload, channelId=public), 请求里只带**相对路径**
              (media 字段)。
   播放时直接指 /space/public/<path> —— 服务端那条接口已支持 Range(拖进度条) +
   正确的 Content-Type。模型吃不进音视频, 所以 server 只把它"有什么文件、在哪"写进 prompt。 */
const MEDIA_MAX = 7 * 1024 * 1024;    // 与任务上传单次上限对齐(控制面单包 10MB 留余量), 超过直接拒收
const MEDIA_COUNT_MAX = 4;            // 与群聊的 kChatMaxAttachments 同量级
let PENDING_MEDIA = [];               // [{kind, path, name, size, mime, dur, space}] (已上传)

/* 媒体附件统一落公共空间(不绑任务/没有任务文件区), 上传发生在任务创建前, 也只有
   public 这条路不依赖 taskId。 */
function mediaSpaceId() {
  return 'public';
}

/* 附件的播放/下载地址: 按它自带的 space 拼(/space/<space>/<path>), 老数据没有 space
   字段时退回 public —— 与上传时的口径一致。 */
function mediaSrcOf(a) {
  const space = String((a && a.space) || 'public');
  return '/space/' + space.split('/').map(encodeURIComponent).join('/') + '/' +
    String((a && a.path) || '').split('/').map(encodeURIComponent).join('/');
}

/* 从 File 猜 kind; 认不出返回 '' */
function mediaKindOf(file) {
  const t = (file && file.type) || '';
  if (/^audio\//.test(t)) return 'audio';
  if (/^video\//.test(t)) return 'video';
  const n = ((file && file.name) || '').toLowerCase();
  if (/\.(mp3|m4a|aac|wav|ogg|oga|opus|flac)$/.test(n)) return 'audio';
  if (/\.(mp4|m4v|webm|ogv|mov|mkv)$/.test(n)) return 'video';
  return '';
}

/* 附件类型 -> 界面用的图标 + 名字(下拉菜单、待发附件块、会话里的播放器都用这一套) */
const KIND_META = {
  image: { ico: '🖼', name: '图片' },
  audio: { ico: '🎵', name: '音频' },
  video: { ico: '🎬', name: '视频' },
  doc:   { ico: '📄', name: '文档' },
  other: { ico: '📦', name: '文件' }
};
function kindMeta(kind) { return KIND_META[kind] || KIND_META.other; }

/* 非音视频/图片的文件归哪一类: 常见办公文档 -> 'doc', 其余 -> 'other'。
   (下拉菜单里那一档就是按这个口径配的 accept。) */
const DOC_EXT_RE = /\.(docx?|xlsx?|pptx?|csv|tsv|txt|md|markdown|pdf|rtf|od[tsp]|epub|xml|json|ya?ml|log|ini|conf|cfg)$/i;
function fileKindOf(file) {
  const n = String((file && file.name) || '');
  return DOC_EXT_RE.test(n) ? 'doc' : 'other';
}

function fmtDur(sec) {
  sec = Math.max(0, Math.round(sec || 0));
  const h = Math.floor(sec / 3600);
  const m = Math.floor((sec % 3600) / 60);
  const s = sec % 60;
  return (h ? h + ':' + String(m).padStart(2, '0') : String(m)) + ':' + String(s).padStart(2, '0');
}

/* 一条附件 -> HTML(播放器 / 文件链接)。a: {kind, path, name, size, dur, space?, url?}
   源地址: a.url 有就直接用(正文里抽出来的链接, 已含完整路径); 否则 mediaSrcOf(a) =
   /space/<a.space>/<a.path>。服务端那条接口按后缀给 Content-Type 并且**支持 Range**
   (拖进度条要它)。音视频用浏览器原生 controls —— 不自造按钮; 图片直接 <img>;
   文档/其他给一个可点的下载链接(点了由浏览器决定打开还是存盘)。 */
function chatMediaHtml(a) {
  if (!a) return '';
  const src = a.url || (a.path ? mediaSrcOf(a) : '');
  if (!src) return '';
  const label = esc(a.name || a.path || src);
  const meta = `${a.dur ? ' · ' + fmtDur(a.dur) : ''}${a.size ? ' · ' + fmtBytes(a.size) : ''}`;
  if (a.kind === 'video') {
    return `<div class="chat-media"><video class="chat-video" controls preload="metadata" src="${src}"></video>`
      + `<div class="chat-media__meta">${label}${meta}</div></div>`;
  }
  if (a.kind === 'image') {
    return `<div class="chat-media"><img class="chat-img" src="${src}" alt="${label}" loading="lazy">`
      + `<div class="chat-media__meta">${label}${meta}</div></div>`;
  }
  if (a.kind === 'audio') {
    return `<div class="chat-media"><audio class="chat-audio" controls preload="metadata" src="${src}"></audio>`
      + `<div class="chat-media__meta">🎵 ${label}${meta}</div></div>`;
  }
  // 文档(doc/csv/xlsx…)/其他(zip、没后缀…): 不自作聪明去渲染, 给一条能点开的链接
  return `<div class="chat-file"><a href="${src}" target="_blank" rel="noopener">`
    + `<span class="chat-file__ic">${kindMeta(a.kind || 'other').ico}</span>`
    + `<span class="chat-file__nm">${label}</span></a>`
    + `<div class="chat-media__meta">${kindMeta(a.kind || 'other').name}${meta}</div></div>`;
}

/* 读时长(秒): 元数据一到就 resolve, 拿不到就 0(只是显示用, 不阻塞发送) */
function probeDuration(file, kind) {
  return new Promise((resolve) => {
    let url = '';
    try { url = URL.createObjectURL(file); } catch (e) { resolve(0); return; }
    const el = document.createElement(kind === 'audio' ? 'audio' : 'video');
    let done = false;
    const finish = (d) => {
      if (done) return;
      done = true;
      try { URL.revokeObjectURL(url); } catch (e) {}
      resolve(isFinite(d) && d > 0 ? d : 0);
    };
    el.preload = 'metadata';
    el.onloadedmetadata = () => finish(el.duration);
    el.onerror = () => finish(0);
    setTimeout(() => finish(0), 5000);     // 读不出来就别等
    el.src = url;
  });
}

async function addMediaFiles(files) {
  const msg = $('msg');
  const all = Array.from(files || []).filter(Boolean);
  const picked = all.filter(f => !!mediaKindOf(f));
  if (!picked.length) { msg.textContent = '只能加音频或视频文件'; return; }
  for (const f of picked) {
    if (PENDING_MEDIA.length >= MEDIA_COUNT_MAX) { msg.textContent = `最多 ${MEDIA_COUNT_MAX} 个附件`; break; }
    if (f.size > MEDIA_MAX) { msg.textContent = `「${f.name}」超过 7MB，传不了`; continue; }
    const kind = mediaKindOf(f);
    const stamp = new Date().toISOString().replace(/[-:T.Z]/g, '').slice(0, 14);
    const safeName = String(f.name || 'clip').replace(/[\\/:*?"<>|]/g, '_');
    const storageName = stamp + '-' + safeName;
    msg.textContent = '上传中：' + f.name;
    try {
      const [b64, dur] = await Promise.all([readFileBase64(f), probeDuration(f, kind)]);
      // 上传要按文件大小给足超时(默认 15s 对 20MB 不够); 这里 60s 起步, 按每 MB 2s 加
      const upTimeout = Math.max(60000, Math.round((f.size / (1024 * 1024)) * 2000) + 30000);
      const r = await postJson(api('space/files/upload'), {
        channelId: mediaSpaceId(), dir: '', name: storageName, data: b64
      }, upTimeout);
      if (!r.ok) { msg.textContent = `「${f.name}」上传失败：${r.json.error || '未知错误'}`; continue; }
      const rel = (r.json && r.json.path) || storageName;
      PENDING_MEDIA.push({
        kind, path: rel, name: f.name || storageName,
        size: (r.json && r.json.size) || f.size || 0,
        mime: f.type || '', dur: dur || 0, space: mediaSpaceId(),
        // 同步落一份到 cli 工作区的 .jzagent/upload/<taskId>/ 用
        b64: b64
      });
      msg.textContent = '';
    } catch (e) {
      msg.textContent = `「${f.name}」上传失败：${(e && e.message) || e}`;
    }
  }
  renderMedia();
}

/* 文档 / 其他类附件(zip、没后缀的…): 与音视频同一条路 —— 先传公共空间,
   请求里只带相对路径 + kind:'doc'|'other'。模型吃不进它们, server 会把
   "有什么文件、在哪"写进 prompt, 让 agent 自己去 file_sync pull。 */
async function addOtherFiles(files) {
  const msg = $('msg');
  const all = Array.from(files || []).filter(Boolean);
  if (!all.length) return;
  for (const f of all) {
    if (PENDING_MEDIA.length >= MEDIA_COUNT_MAX) { msg.textContent = `最多 ${MEDIA_COUNT_MAX} 个附件`; break; }
    if (f.size > MEDIA_MAX) { msg.textContent = `「${f.name}」超过 7MB，传不了`; continue; }
    const kind = fileKindOf(f);           // 'doc' | 'other'
    const stamp = new Date().toISOString().replace(/[-:T.Z]/g, '').slice(0, 14);
    const safeName = String(f.name || 'file').replace(/[\\/:*?"<>|]/g, '_');
    const storageName = stamp + '-' + safeName;
    msg.textContent = '上传中：' + f.name;
    try {
      const b64 = await readFileBase64(f);
      const upTimeout = Math.max(60000, Math.round((f.size / (1024 * 1024)) * 2000) + 30000);
      const r = await postJson(api('space/files/upload'), {
        channelId: mediaSpaceId(), dir: '', name: storageName, data: b64
      }, upTimeout);
      if (!r.ok) { msg.textContent = `「${f.name}」上传失败：${r.json.error || '未知错误'}`; continue; }
      const rel = (r.json && r.json.path) || storageName;
      PENDING_MEDIA.push({
        kind, path: rel, name: f.name || storageName,
        size: (r.json && r.json.size) || f.size || 0,
        mime: f.type || '', dur: 0, space: mediaSpaceId(),
        b64: b64
      });
      msg.textContent = '';
    } catch (e) {
      msg.textContent = `「${f.name}」上传失败：${(e && e.message) || e}`;
    }
  }
  renderMedia();
}

function clearMedia() {
  PENDING_MEDIA = [];
  renderMedia();
}

/* 输入框内的附件条: 图片已是正文内联 chip, 这里只放其余文件(音频/视频/文档/其他)的图标块 */
function renderMedia() {
  const box = $('imgList');
  if (!box) return;
  if (!PENDING_MEDIA.length) {
    box.innerHTML = '';
    box.classList.add('hidden');
    return;
  }
  box.classList.remove('hidden');
  const imgs = '';
  const medias = PENDING_MEDIA.map((m, i) => {
    const meta = kindMeta(m.kind);
    return `
    <div class="cs-img cs-media">
      <div class="cs-media__ic">${meta.ico}</div>
      <button class="cs-img__x" type="button" data-delm="${i}" title="移除">×</button>
      <div class="cs-img__tip">${esc(m.name)}<br>${meta.name}${
        m.dur ? ' · ' + fmtDur(m.dur) : ''} · ${fmtBytes(m.size)}</div>
    </div>`;
  }).join('');
  box.innerHTML = imgs + medias;
}

function renderSendQueue() {
  const box = $('sendQueue');
  const list = $('sendQueueList');
  const count = $('sendQueueCount');
  if (!box || !list) return;
  const vis = visibleQueue();
  if (count) count.textContent = String(vis.length);
  box.classList.toggle('hidden', vis.length === 0);
  list.innerHTML = vis.map((q, i) => {
    const label = q.text || (q.images && q.images.length ? '[图片]'
      : (q.media && q.media.length ? '[附件]' : '(空)'));
    const hasAttach = (q.images && q.images.length) || (q.media && q.media.length);
    return '<div class="cs-queue__item" data-qi="' + q.id + '">'
      + '<span class="cs-queue__text" title="' + esc(label) + '">' + esc(label) + '</span>'
      + '<span class="cs-queue__ops">'
      + '<button type="button" class="cs-queue__op cs-queue__op--interject" data-qop="interject" data-qi="' + q.id + '"'
      + ' title="' + (hasAttach ? '带附件不支持插话，等当前任务结束后提交' : '立即插话（直接转为 addPendingRequest）') + '"'
      + ' aria-label="插话"' + (hasAttach ? ' disabled' : '') + '>插话</button>'
      + '<button type="button" class="cs-queue__op" data-qop="up" data-qi="' + q.id + '" title="上移" aria-label="上移"'
      + (i === 0 ? ' disabled' : '') + '>↑</button>'
      + '<button type="button" class="cs-queue__op" data-qop="edit" data-qi="' + q.id + '" title="撤销提交并编辑" aria-label="编辑">✎</button>'
      + '<button type="button" class="cs-queue__op" data-qop="del" data-qi="' + q.id + '" title="删除" aria-label="删除">🗑</button>'
      + '</span></div>';
  }).join('');
  list.querySelectorAll('[data-qop]').forEach(btn => {
    btn.onclick = (ev) => {
      ev.preventDefault(); ev.stopPropagation();
      const id = btn.dataset.qi;
      const op = btn.dataset.qop;
      const idx = SEND_QUEUE.findIndex(q => q.id === id);
      if (idx < 0) return;
      if (op === 'interject') {
        // 从队列摘掉再发, 避免任务终态时 pumpSendQueue 又提交一遍
        const it = SEND_QUEUE.splice(idx, 1)[0];
        renderSendQueue();
        if (window.interjectSend) window.interjectSend(it);
        else if (window.submitOne) window.submitOne(it);
        return;
      }
      if (op === 'up') {
        if (idx > 0) { const it = SEND_QUEUE.splice(idx, 1)[0]; SEND_QUEUE.splice(idx - 1, 0, it); }
      } else if (op === 'del') {
        SEND_QUEUE.splice(idx, 1);
      } else if (op === 'edit') {
        // 撤销提交: 从队列取出, 文字/图片放回富文本输入框。
        // 队列里存的是已还原过的 item(text 里是 [图N], images 是按序的 dataUrl),
        // 重建 PENDING_IMGS 并把 [图N] 换回内联 chip。
        const it = SEND_QUEUE.splice(idx, 1)[0];
        PENDING_IMGS = (it.images || []).map(i => {
          const dataUrl = typeof i === 'string' ? i : i.dataUrl;
          return { name: randomImgName(), dataUrl, w: 0, h: 0, bytes: 0 };
        });
        const ta = $('fPrompt');
        if (ta) {
          ta.innerHTML = String(it.text || '').replace(/\[图(\d+)\]/g, (all, k) => {
            const im = PENDING_IMGS[Number(k) - 1];
            return im ? imgChipHtml(im, Number(k) - 1) : all;
          });
          ta.style.height = ''; ta.focus();
        }
        PENDING_MEDIA = (it.media || []).slice();     // 媒体文件已在公共空间, 放回待发即可
        renderImgs();
        if (COMPOSER) COMPOSER.grow();
        syncComposer();
      }
      renderSendQueue();
    };
  });
}

/* ---- 模型选择 ----
   默认模型来自 /api/agent 的 info.modelName; 候选来自 info.modelList(llm.models),
   旧版只下发 modelWindows 时用它的键兜底。选中只存本机并发在每条任务上。 */
function modelOptions() {
  const info = AG.info || {};
  const opts = [];
  if (info.modelName) opts.push(String(info.modelName));
  let list = Array.isArray(info.modelList) ? info.modelList.slice() : [];
  if (!list.length && info.modelWindows && typeof info.modelWindows === 'object')
    list = Object.keys(info.modelWindows);
  list.forEach((n) => {
    n = String(n || '').trim();
    if (n && opts.indexOf(n) < 0) opts.push(n);
  });
  const saved = selectedModel();
  if (saved && opts.indexOf(saved) < 0) opts.push(saved);
  return opts;
}
function closeModelMenu() {
  const menu = $('modelMenu'), btn = $('btnModel');
  if (menu) menu.classList.add('hidden');
  if (btn) btn.setAttribute('aria-expanded', 'false');
}
function renderModel() {
  const label = $('modelLabel');
  if (!label) return;
  const saved = selectedModel();
  const def = (AG.info && AG.info.modelName) || '';
  const picked = saved || def;
  label.textContent = picked || '默认模型';
  label.title = saved ? ('本次任务: ' + saved) : (def ? ('默认: ' + def) : '未配置模型');
  const menu = $('modelMenu');
  if (!menu) return;
  const item = (name, text) => '<button type="button" class="model-item'
    + (name === saved ? ' is-on' : '') + '" data-model="' + esc(name) + '" role="menuitem">'
    + esc(text) + (name === saved ? '<span class="model-item__on">✓</span>' : '') + '</button>';
  menu.innerHTML = item('', '默认（跟随配置）') + modelOptions().map(n => item(n, n)).join('');
  menu.querySelectorAll('.model-item').forEach((b) => {
    b.onclick = (ev) => { ev.stopPropagation(); chooseModel(b.dataset.model || ''); };
  });
}
function chooseModel(name) {
  MODEL_MEM = (name || '').trim();
  closeModelMenu();
  renderModel();
}
function toggleModelMenu(ev) {
  if (ev && ev.stopPropagation) ev.stopPropagation();
  const menu = $('modelMenu'), btn = $('btnModel');
  if (!menu || !btn) return;
  const open = menu.classList.contains('hidden');
  menu.classList.toggle('hidden', !open);
  btn.setAttribute('aria-expanded', open ? 'true' : 'false');
}

/* ---- 设置弹窗: Goal ----
   输入目标 + 最大迭代次数, 保存后立刻下发一条任务开始跑。
   "持续运行"直接复用 cli 的 verify(LLM sub-agent 模式):
     - verifyMode='llm' 让 cli 每轮结束后用 JZVerifySubAgent 独立验收(默认契约, 不传 verifyPrompt);
       未通过会把"理由 + 改进建议"喂回 agent 继续改下一轮, 直到 passed=true。
     - maxVerifyRounds = 最大迭代次数, 达到仍未通过则任务以失败收尾。
   Goal 一律不记忆: 每次打开弹窗目标都是空的, 迭代次数是默认值(10)。
   老版本曾把上次填的内容存在本机 localStorage 和服务端用户设置里, 打开弹窗时清掉。 */
function setGoalMsg(text) {
  const el = $('goalMsg') || $('msg');
  if (el) el.textContent = text || '';
}
/* 清掉老版本留下的"上次 Goal"记录(本机 + 服务端用户设置), 以后不再记任何东西。
   清不掉也无所谓: 本弹窗本来就不读这些值。 */
async function purgeGoalSaved() {
  lsSet(GOAL_LS_KEY_OLD, ''); lsSet(GOAL_MAX_LS_KEY_OLD, '');
  try {
    await loadUserSettings();
    const d = USER_SETTINGS.data || {};
    if (GOAL_SETTING_OLD in d) await saveUserSetting(GOAL_SETTING_OLD, null, true);
    if (GOAL_MAX_SETTING_OLD in d) await saveUserSetting(GOAL_MAX_SETTING_OLD, null, true);
  } catch (e) { /* 服务端清不掉就算了 */ }
}
/* Goal 弹窗的模型下拉: 第一项固定为"默认(跟随配置)", 之后才是候选配置;
   每次打开都从默认开始, 不预选主界面当前模型, 也不另存(一次填一次用)。 */
function renderGoalModelOptions() {
  const sel = $('fGoalModel');
  if (!sel) return;
  sel.innerHTML = [''].concat(modelOptions()).map(n =>
    '<option value="' + esc(n) + '"' + (n === '' ? ' selected' : '') + '>'
    + (n ? esc(n) : '默认（跟随配置）') + '</option>').join('');
}
async function openSettings() {
  const dlg = $('dlgSettings');
  const fGoal = $('fGoal');
  const fMax = $('fGoalMaxIter');
  setGoalMsg('');
  // 每次都从空白开始: 不回填上次的目标, 迭代次数用默认值
  if (fGoal) fGoal.value = '';
  if (fMax) fMax.value = String(GOAL_MAX_DEFAULT);
  renderGoalModelOptions();
  if (typeof dlg.showModal === 'function') { if (!dlg.open) dlg.showModal(); }
  else dlg.setAttribute('open', '');
  purgeGoalSaved();   // 顺手删老版本记录(不阻塞弹窗)
}
function closeSettings() {
  const dlg = $('dlgSettings');
  if (typeof dlg.close === 'function') dlg.close(); else dlg.removeAttribute('open');
}
let GOAL_LOCK = false;
async function saveSettings() {
  const fGoal = $('fGoal');
  const fMax = $('fGoalMaxIter');
  const fModel = $('fGoalModel');
  const goal = fGoal ? fGoal.value.trim() : '';
  if (!goal) { setGoalMsg('请先填写 Goal 目标'); if (fGoal) fGoal.focus(); return; }
  if (!AG.id) { setGoalMsg('还没有选中 agent'); return; }
  const n = fMax ? parseInt(fMax.value, 10) : GOAL_MAX_DEFAULT;
  if (!isFinite(n) || n < 1) { setGoalMsg('最大迭代次数必须是 >= 1 的整数'); if (fMax) fMax.focus(); return; }
  const maxIter = Math.min(n, 100);
  if (GOAL_LOCK) return;
  GOAL_LOCK = true;
  const btn = $('btnSetSave');
  if (btn) btn.disabled = true;
  // Goal 目标和迭代次数都不保存(一次填一次用), 直接下发任务
  try {
    // Goal 继续本任务: 有选中任务就追加到它(不新建), 新建态才开新任务。
    const r = await sendMessage({
      agentId: AG.id,
      prompt: goal,
      modelName: fModel ? (fModel.value || '').trim() : selectedModel(),
      verifyMode: 'llm',
      maxVerifyRounds: maxIter,
      rootDir: workdir(),
      taskId: AG.sel || '',
      contextId: AG.sel ? '' : ctxMem(AG.id)
    });
    if (!r.ok) {
      setGoalMsg('启动 Goal 失败：' + (r.error || '下发失败'));
      if (window.JzUI) JzUI.toast('启动 Goal 失败', 'fail');
      return;
    }
    closeSettings();
    const msg = $('msg');
    if (msg) msg.textContent = '';
    if (window.JzUI) JzUI.toast('Goal 已启动（最多 ' + maxIter + ' 次迭代）', 'ok');
    // 与提交一致: 不主动切视图; 新建态把哨兵换成真任务 id(首次选中)
    if (!AG.sel && r.id) syncTaskUrl(r.id);
    await loadTasks();
  } catch (e) {
    setGoalMsg('启动 Goal 失败：' + ((e && e.message) || e));
    if (window.JzUI) JzUI.toast('启动 Goal 失败', 'fail');
  } finally {
    GOAL_LOCK = false;
    if (btn) btn.disabled = false;
  }
}


/* ---- 对话流: URL/选中/滚动/增量渲染/更早事件加载（两端共用） ---- */
/* URL 与 QS 同步: QS 是启动快照, history.replaceState 后必须手动跟。 */
function syncTaskUrl(id) {
  const url = new URL(location.href);
  if (id === NEW_TASK_MARK) {
    QS.set('task', NEW_TASK_MARK);
    url.searchParams.set('task', NEW_TASK_MARK);
    AG.newTask = true;
  } else if (id) {
    QS.set('task', id);
    url.searchParams.set('task', id);
    AG.newTask = false;
  } else {
    QS.delete('task');
    url.searchParams.delete('task');
    AG.newTask = false;
  }
  history.replaceState(null, '', url);
}
/* 新建任务态: 清选中 + 用哨兵占住 URL, 刷新/隐藏恢复都不会被历史任务顶掉。 */
function startNewTask() {
  AG.sel = '';
  AG.sig = null;
  adoptContext('');
  renderSide();
  if (UI.renderHead) UI.renderHead();   // 取消任务按钮跟着选中任务走
  if (UI.syncComposer) UI.syncComposer(); // Goal 提示/输入区跟着选中任务走
  renderSendQueue();     // 新建态 owner 是空串: 属于某条任务的队列不再显示(否则切走后还挂着)
  renderTask(true, '');
  syncTaskUrl(NEW_TASK_MARK);
  const box = $('thread');
  if (box) box.scrollTop = box.scrollHeight;
  const prompt = $('fPrompt');
  if (prompt) prompt.focus();
  if (UI.closeNav) UI.closeNav();
}
/* 点左栏某条: 右栏切成那个任务队列(它自己的多轮对话) */
function selectTask(id, scroll) {
  AG.sel = id;
  AG.sig = null;
  adoptContext(id);      // 选中哪条, 下一条就接它的会话
  renderSide();
  if (UI.renderHead) UI.renderHead();   // 取消任务按钮跟着选中任务走
  if (UI.syncComposer) UI.syncComposer(); // Goal 提示/输入区跟着选中任务走
  renderSendQueue();     // 切换任务: 只显示属于当前任务的待提交队列
  renderTask(true, scroll ? 'bottom' : '');
  if (scroll && UI.activateTab) UI.activateTab('chat');
  syncTaskUrl(id);
  if (UI.closeNav) UI.closeNav();
  // 列表只回摘要, 选中任务时按需拉详情事件页(未加载过才拉)。
  if (id && AG.detailLoaded[id] !== true) loadChatDetail(id);
}
/* 会话历史滚动: 离底部远了就给圆形向下箭头, 点一下跳到最新。 */
function threadAtBottom(box) {
  return !box || box.scrollHeight - box.scrollTop - box.clientHeight < 60;
}
function updateJumpLatest() {
  const box = $('thread');
  const btn = $('btnJumpLatest');
  if (!box || !btn) return;
  btn.classList.toggle('hidden', threadAtBottom(box));
}
function jumpToLatest() {
  const box = $('thread');
  if (!box) return;
  box.scrollTop = box.scrollHeight;
  updateJumpLatest();
}

/* 右栏: 只渲染选中的那条任务(一条 = 一个队列), 没有选中就显示欢迎 */
function renderTask(force, scrollMode) {
  const box = $('thread');
  if (!box) return;
  const t = AG.tasks.filter(x => taskId(x) === AG.sel)[0];
  const sig = t
    // eventSeq 必须进签名: 列表每任务只回最近 30 条, 事件变多后 length 会卡在 30,
    // 但 seq 一直在涨 —— 不带它这里会一直 early-return, 页面看着像停止推送。
    ? `${taskId(t)}:${stateOf(t)}:${meta(t).eventSeq || 0}:${taskEvents(t).length}:${replyText(t).length}:${verifyText(t).length}:${((AG.liveText[taskId(t)] || {}).text || '').length}`
    : 'none';
  if (!force && sig === AG.sig) return;
  AG.sig = sig;

  if (!t) { box.innerHTML = welcomeHtml(); updateJumpLatest(); return; }
  const id = taskId(t);
  const prevTop = box.scrollTop;
  const atBottom = box.scrollHeight - box.scrollTop - box.clientHeight < 90;

  // 外壳按任务复用; 只有切换任务时才整块换, 同任务内只 patch 内部块
  let shell = box.querySelector('.cs-task');
  if (!shell || shell.dataset.task !== id) {
    TOOL_OUT = {};
    box.innerHTML = convShellHtml(t);
    shell = box.querySelector('.cs-task');
    ensureThreadDelegates(box);
  }
  const conv = shell.querySelector('.cs-conv');
  const patch = JZ.patchChildren(conv, convItems(t));
  // 尾部(error / meta)不含 hover 按钮, 缓存增量换
  const tail = convTailHtml(t);
  let metaEl = shell.querySelector('.cs-task__meta');
  if (metaEl) metaEl = setHtmlMarked(metaEl, tail.meta);
  let errEl = shell.querySelector('.jz-msg--error');
  if (tail.err) {
    if (errEl) setHtmlMarked(errEl, tail.err);
    else {
      const wrap = document.createElement('div');
      wrap.innerHTML = tail.err;
      const fresh = wrap.firstElementChild;
      fresh.__jzHtml = tail.err;
      shell.insertBefore(fresh, metaEl);
    }
  } else if (errEl) errEl.remove();
  if (patch.changed) observeAutoLoad(box);

  // 更早的事件还没加载: 顶部按剩余条数占位, 上拉滚到占位时自动加载下一页
  const left = olderLeft(t);
  let more = box.querySelector(':scope > .thread-more');
  if (left > 0) {
    if (!more) {
      more = document.createElement('div');
      more.className = 'thread-more';
      box.insertBefore(more, shell);
    }
    more.style.height = Math.min(left * PLACEHOLDER_PER_EVENT, 500000) + 'px';
    more.textContent = '⋯ 前面还有 ' + left + ' 条更早的记录，上拉自动加载';
  } else if (more) more.remove();
  observeOlder(box);

  if (scrollMode === 'top') box.scrollTop = 0;
  else if (scrollMode === 'bottom') box.scrollTop = box.scrollHeight;
  else box.scrollTop = atBottom ? box.scrollHeight : prevTop;
  updateJumpLatest();
}

/* 会话区的交互全部委托到 #thread 上一次绑定: 局部 patch 换块后无需逐个重绑。
   toggle 不冒泡, 走捕获阶段; 复制按钮在 <summary> 里, 要先拦掉默认折叠。 */
function ensureThreadDelegates(box) {
  if (box.__jzDelegated) return;
  box.__jzDelegated = true;
  box.addEventListener('toggle', (e) => {
    const d = e.target;
    if (d && d.tagName === 'DETAILS' && d.dataset.open) AG.openMap[d.dataset.open] = d.open;
  }, true);
  box.addEventListener('click', async (e) => {
    const copy = e.target.closest && e.target.closest('.cs-tool__copy');
    if (copy) {
      e.preventDefault(); e.stopPropagation();
      const txt = TOOL_OUT[copy.dataset.copy] || '';
      if (!txt) return;
      const ok = await copyText(txt);
      if (!ok) { if (window.JzUI) JzUI.toast('复制失败，浏览器不给写剪贴板', 'fail'); return; }
      const old = copy.textContent;
      copy.textContent = '已复制';
      copy.classList.add('is-done');
      setTimeout(() => { copy.textContent = old; copy.classList.remove('is-done'); }, 1200);
      return;
    }
    // 工具块「只有点箭头才展开」: 拦掉整行 summary 的默认 toggle
    const sm = e.target.closest && e.target.closest('details.cs-tool > summary');
    if (sm) {
      e.preventDefault();
      if (!e.target.closest('.cs-tool__chev')) return;
      const d = sm.parentNode;
      if (d && d.tagName === 'DETAILS') d.open = !d.open;
    }
    // 缩略图点开看大图: 手机上缩略图只有 130px, "agent 发回来的截图"看不清就没法用。
    // 用同一个 sheet 容器(底部升起, 主流手机已没有居中弹窗)。
    const img = e.target.closest && e.target.closest('.cs-inline-img, .cs-img__mx');
    if (img && img.src) openImageZoom(img.src, img.alt || '');
  });
}

/* 图片放大: 底部升起一张全幅图, 点遮罩/再点图关闭。
   两端共用(桌面点缩略图也能放大, 不必只给手机做)。 */
let ZOOM_EL = null;
function openImageZoom(src, alt) {
  if (!ZOOM_EL) {
    ZOOM_EL = document.createElement('div');
    ZOOM_EL.className = 'm-zoom';
    ZOOM_EL.innerHTML = '<div class="m-zoom__scrim"></div>'
      + '<img class="m-zoom__img" alt=""><div class="m-zoom__cap"></div>';
    document.body.appendChild(ZOOM_EL);
    ZOOM_EL.addEventListener('click', closeImageZoom);
  }
  const im = ZOOM_EL.querySelector('.m-zoom__img');
  const cap = ZOOM_EL.querySelector('.m-zoom__cap');
  im.src = src;
  im.alt = alt || '';
  cap.textContent = alt || '';
  cap.hidden = !alt;
  ZOOM_EL.classList.remove('hidden');
}
function closeImageZoom() {
  if (ZOOM_EL) ZOOM_EL.classList.add('hidden');
}

/* 上拉加载更早一页(OLDER_PAGE 条), prepend 进同一份 events 数组。
   顶部占位按剩余条数缩高度, 加载前后用 scrollHeight 差做锚定, 视口不跳。 */
async function loadOlderEvents(id) {
  const t = taskById(id);
  if (!t || OLDER_LOADING[id]) return;
  const before = olderLeft(t);
  if (!before) return;
  OLDER_LOADING[id] = true;
  const box = $('thread');
  const h0 = box ? box.scrollHeight : 0;
  const top0 = box ? box.scrollTop : 0;
  try {
    const d = await getJson(api('tasks/events?id=' + encodeURIComponent(id)
      + '&before=' + before + '&limit=' + OLDER_PAGE));
    const older = d.events || [];
    const u = meta(t);
    const arr = u.events || (u.events = []);
    const seen = new Set(arr.map(evKey));
    const add = older.filter(e => { const k = evKey(e); return k && !seen.has(k); });
    if (add.length) arr.unshift(...add);
    u.eventsOffset = Number(d.offset) || 0;
    AG.sig = '';                 // 强制重画
    renderTask(true, '');
    if (box && id === AG.sel) box.scrollTop = top0 + (box.scrollHeight - h0);
  } catch (e) {
    if (window.JzUI) JzUI.toast('加载更早记录失败', 'warn');
  } finally {
    delete OLDER_LOADING[id];
  }
}
/* 顶部占位滚进视口即自动翻下一页 */
let OLDER_OBS = null;
function observeOlder(box) {
  if (typeof IntersectionObserver === 'undefined') return;
  if (!OLDER_OBS) {
    OLDER_OBS = new IntersectionObserver((entries) => {
      for (const e of entries) {
        if (!e.isIntersecting || !AG.sel || OLDER_LOADING[AG.sel]) continue;
        const t = taskById(AG.sel);
        if (t && olderLeft(t) > 0) loadOlderEvents(AG.sel);
      }
    }, { root: box, rootMargin: '120px 0px', threshold: 0 });
  } else {
    OLDER_OBS.disconnect();
  }
  const ph = box.querySelector(':scope > .thread-more');
  if (ph) OLDER_OBS.observe(ph);
}
