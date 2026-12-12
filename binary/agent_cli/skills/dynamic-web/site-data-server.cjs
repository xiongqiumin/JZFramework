#!/usr/bin/env node
// ===========================================================================
// cli 本机的动态数据 server —— 给 bot 产出的静态单文件 HTML 提供 key/value 数据。
//
// 与 server 端 JZAgentSiteApp 的差异：
//   server 版用 64hex token 做多页面隔离（页面在 CSP 沙箱里、群成员都能打开）；
//   本机版只监听 127.0.0.1，没有跨用户威胁，直接用 dir 定位数据文件，不需要 token。
//
// 接口（base = http://127.0.0.1:<port>，简单直接）：
//   GET  /api/data?dir=<页面目录>&key=k       -> {"ok":true,"value":<json|null>}
//   POST /api/data  {dir, key, value}         -> {"ok":true}   value=null 即删除
//   OPTIONS /api/data                         -> 204 + CORS(*)
//   数据落 <workspace>/<dir>/data/kv.json；dir 必须是 workspace 内的相对路径。
//
// 用法：node site-data-server.cjs [port] [workspaceRoot]
//   默认 port=8089, workspaceRoot=AgentRoot/workspace
// ===========================================================================
'use strict';
const http = require('http');
const fs = require('fs');
const path = require('path');

const PORT = parseInt(process.argv[2] || '8089', 10);
const WORKSPACE = path.resolve(process.argv[3] || '/home/ubuntu/work/AgentRoot/workspace');

function resolveDir(dirRaw) {
  const rel = String(dirRaw || '').replace(/\\/g, '/').replace(/^\/+|\/+$/g, '');
  if (!rel || rel.indexOf('..') !== -1 || path.isAbsolute(rel)) return null;
  const full = path.resolve(WORKSPACE, rel);
  if (full !== WORKSPACE && full.indexOf(WORKSPACE + path.sep) !== 0) return null;
  return full;
}
function kvPath(dir) { return path.join(dir, 'data', 'kv.json'); }
function readKv(dir) {
  try { return JSON.parse(fs.readFileSync(kvPath(dir), 'utf8')); } catch (e) { return {}; }
}
function writeKv(dir, kv) {
  const p = kvPath(dir);
  fs.mkdirSync(path.dirname(p), { recursive: true });
  const tmp = p + '.tmp';
  fs.writeFileSync(tmp, JSON.stringify(kv));
  fs.renameSync(tmp, p);
}

function send(res, code, body) {
  res.writeHead(code, {
    'Content-Type': 'application/json; charset=utf-8',
    'Cache-Control': 'no-cache',
    'Access-Control-Allow-Origin': '*',
    'Access-Control-Allow-Methods': 'GET, POST, OPTIONS',
    'Access-Control-Allow-Headers': 'Content-Type',
    'Access-Control-Max-Age': '600',
    'X-Content-Type-Options': 'nosniff'
  });
  res.end(body);
}
function json(res, code, obj) { send(res, code, JSON.stringify(obj)); }

const server = http.createServer((req, res) => {
  const u = new URL(req.url, 'http://127.0.0.1');
  if (u.pathname !== '/api/data') { json(res, 404, { ok: false, error: '没有这个接口' }); return; }
  if (req.method === 'OPTIONS') { send(res, 204, ''); return; }

  if (req.method === 'GET' || req.method === 'HEAD') {
    const dir = resolveDir(u.searchParams.get('dir'));
    if (!dir) { json(res, 400, { ok: false, error: 'dir 非法' }); return; }
    const key = u.searchParams.get('key');
    if (!key) { json(res, 400, { ok: false, error: '缺少 key' }); return; }
    if (!fs.existsSync(dir)) { json(res, 400, { ok: false, error: '页面目录不存在' }); return; }
    const kv = readKv(dir);
    json(res, 200, { ok: true, value: Object.prototype.hasOwnProperty.call(kv, key) ? kv[key] : null });
    return;
  }

  if (req.method === 'POST') {
    let raw = '';
    req.on('data', c => {
      raw += c;
      if (raw.length > 4 * 1024 * 1024) { send(res, 413, JSON.stringify({ ok: false, error: 'body 过大' })); req.destroy(); }
    });
    req.on('end', () => {
      let body;
      try { body = JSON.parse(raw); } catch (e) { json(res, 400, { ok: false, error: 'body 需要 JSON' }); return; }
      const dir = resolveDir(body && body.dir);
      if (!dir) { json(res, 400, { ok: false, error: 'dir 非法' }); return; }
      if (!body || typeof body.key !== 'string' || !body.key) { json(res, 400, { ok: false, error: '缺少 key' }); return; }
      if (!fs.existsSync(dir)) { json(res, 400, { ok: false, error: '页面目录不存在' }); return; }
      const kv = readKv(dir);
      if (body.value === undefined || body.value === null) delete kv[body.key];
      else kv[body.key] = body.value;
      writeKv(dir, kv);
      json(res, 200, { ok: true });
    });
    return;
  }

  json(res, 405, { ok: false, error: '只接受 GET / POST / OPTIONS' });
});

server.listen(PORT, '127.0.0.1', () => {
  console.log('site-data-server listening http://127.0.0.1:' + PORT);
  console.log('workspace: ' + WORKSPACE);
});
