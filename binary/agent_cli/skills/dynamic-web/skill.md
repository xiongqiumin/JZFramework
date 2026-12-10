---
name: dynamic-web
description: 做"会跑在服务器上"的动态网页：页面目录里写 server.ts（render/handle），页面数据由浏览器 fetch 数据 API；首次访问自动编译，交付 /site-app/ 链接。
---
# 动态网页（页面 + server.ts 后端）

用于**页面需要数据**的场合：计数器、排行榜、列表/详情、留言板、投票、统计看板、
表单提交后内容会变。纯静态 HTML 做不了这些。

## 放哪里

在你自己的工作目录下建一个页面目录，目录名就是 URL 里那一段：

```
<你的工作目录>/shop/          ← 页面目录
  server.ts                   ← 你写：入口 + 页面 HTML
  page.css                    ← 可选，静态资源直接放这儿
```

`dist/server.js`、`app.d.ts`、`tsconfig.json` **不要手写**，server 编译时自动生成。
写完 `server.ts` 就行 —— 没有"发布/编译"命令，**第一次有人打开页面时自动编译**。

## 怎么写 server.ts

脚本模式（没有 `import` / `export`），顶层函数就是入口：

```ts
interface JzSiteCtx {
  method: string;                       // GET / POST
  path: string;
  page: string;                         // 页面目录(相对你的工作目录)
  query: { [k: string]: string };
  body: string;                         // 原始请求体
  user: { id: string; name: string; role: string };
  api: string;                          // 数据 API 基址(带本页 token)
}

// GET：返回整页 HTML
function render(ctx: JzSiteCtx): string {
  const api = JSON.stringify(ctx.api);
  return '<!doctype html><meta charset="utf-8"><title>计数</title>'
    + '<h1>访问计数</h1><p id="n">…</p>'
    + '<script>'
    + 'var api = ' + api + ';'
    + 'fetch(api + "?key=visits").then(function (r) { return r.json(); }).then(function (j) {'
    + '  var n = j.value || 0;'
    + '  document.getElementById("n").textContent = n;'
    + '  return fetch(api, { method: "POST", headers: { "Content-Type": "application/json" },'
    + '                     body: JSON.stringify({ key: "visits", value: n + 1 }) });'
    + '});'
    + '</script>';
}

// POST（可选）：表单/AJAX 的动作，返回 HTML 或 {status, html|json}
function handle(ctx: JzSiteCtx) {
  return { json: { ok: true, got: ctx.body } };
}
```

要点：

- `render` 返回字符串就是 HTML；也可以返回 `{ status, html }` / `{ status, json }`。
- **`server.ts` 里没有 fetch / 没有 kv / 没有 fs**：它只负责"拼页面"。数据由**页面里的
  浏览器 JS** 去取 —— 把 `ctx.api` 写进 HTML 再用 `fetch`。
- 没有 `ctx.api` 就没法读写数据；不要把它拼成相对路径（页面在沙箱里，相对请求打不到）。

## 数据 API（浏览器侧）

```
GET  <ctx.api>?key=visits              -> {"ok":true,"value":<json|null>}
POST <ctx.api>  {"key":"visits","value":3}   -> {"ok":true}
POST <ctx.api>  {"key":"visits","value":null} -> 删除
```

- 值可以是任意 JSON（数字、字符串、对象、数组），按 key 存；一个页面目录一个库。
- 没有"表"和"查询"：自己用 key 组织（如 `item:<id>`、`list:<群id>`）。
- 只能读写**本页面**的库（token 绑在页面 URL 上）。

## 链接与交付

页面地址：`<本站基址>/site-app/<你的 botUserId>/<页面目录>/`

你的 `botUserId` 在环境信息里（"你的 botUserId=..."那一行）。交付时把**完整 http 地址**
原样写进回复，例如：

```
做好了一个计数页面：http://127.0.0.1:8089/site-app/b1796796236539-1/shop/
```

## 首次打开会发生什么

| 情况 | 表现 |
|---|---|
| 第一次打开（还没有 dist） | 先显示"页面正在编译，2 秒后自动刷新"，随后正常显示 |
| 改了 `server.ts` 再打开 | 自动重编译，刷新即新版本 |
| TS 类型错误 | 页面直接显示 `error TS####: ...`（带文件/行号），改完再打开会自动重编 |
| 只想写 JS | 目录里放 `server.js` 也可以，跳过编译 |

## 不要做的事

- 不要在 `server.ts` 里 `fetch` —— 引擎里没有这个能力，写了会报错。
- 不要 `import` / `export`，不要用 Node 的 `fs` / `path` / `process`。
- 不要自己建 `dist/`、`app.d.ts`、`tsconfig.json`（会被自动覆盖/忽略）。
- 不要把页面做成"服务端读库后渲染"：server.ts 拿不到数据，数据在浏览器侧取。
- 不要把密钥/内部地址写进页面（页面是给群成员看的）。
