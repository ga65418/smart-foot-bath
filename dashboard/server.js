#!/usr/bin/env node
/**
 * 智能洗脚桶 · 手机看板 relay
 *
 * 与 sketch.ino 的现有协议完全兼容：
 *   GET  /pair     -> 纯文本 48 位十六进制会话码（copy-pairing.ps1 可以直接用）
 *   POST /ingest   -> Authorization: Bearer <48 位码>，成功回 204
 *   GET  /events   -> SSE 实时推送
 *   GET  /api/state-> 当前快照（轮询兜底）
 *
 * 只依赖 Node 内置模块，直接 `node server.js` 即可。
 */
'use strict';

const http = require('http');
const crypto = require('crypto');
const fs = require('fs');
const os = require('os');
const path = require('path');

const PORT = Number(process.env.PORT || 4179);
const HOST = process.env.HOST || '0.0.0.0';
const PUBLIC_DIR = path.join(__dirname, 'public');
const MAX_BODY = 96 * 1024;
const POST_LIMIT_PER_SEC = 200;

const state = {
  code: '',
  pairedAt: 0,
  firstSeenAt: 0,
  snapshot: null,
  snapshotAt: 0,
  posts: 0,
  startedAt: Date.now(),
};

const streams = new Set();
let postWindowStart = 0;
let postWindowCount = 0;

/* ------------------------------------------------------------------ utils */

function log(...args) {
  const t = new Date().toTimeString().slice(0, 8);
  console.log(`[${t}]`, ...args);
}

function newCode() {
  return crypto.randomBytes(24).toString('hex'); // 48 hex chars
}

function ensureCode() {
  if (!state.code) {
    state.code = newCode();
    log('新会话码:', state.code);
  }
  return state.code;
}

function sendJson(res, code, obj) {
  const body = JSON.stringify(obj);
  res.writeHead(code, {
    'Content-Type': 'application/json; charset=utf-8',
    'Content-Length': Buffer.byteLength(body),
    'Cache-Control': 'no-store',
  });
  res.end(body);
}

function sendText(res, code, text) {
  res.writeHead(code, {
    'Content-Type': 'text/plain; charset=utf-8',
    'Content-Length': Buffer.byteLength(text),
    'Cache-Control': 'no-store',
  });
  res.end(text);
}

function readBody(req, limit, cb) {
  let size = 0;
  const chunks = [];
  let done = false;
  req.on('data', (chunk) => {
    if (done) return;
    size += chunk.length;
    if (size > limit) {
      done = true;
      cb(new Error('too large'));
      req.destroy();
      return;
    }
    chunks.push(chunk);
  });
  req.on('end', () => {
    if (done) return;
    done = true;
    cb(null, Buffer.concat(chunks).toString('utf8'));
  });
  req.on('error', (err) => {
    if (done) return;
    done = true;
    cb(err);
  });
}

function lanAddresses() {
  const out = [];
  for (const [name, list] of Object.entries(os.networkInterfaces())) {
    for (const item of list || []) {
      if (item.family === 'IPv4' && !item.internal) out.push({ name, address: item.address });
    }
  }
  return out;
}

function stateFor(since) {
  return {
    code: state.code,
    paired: Boolean(state.pairedAt),
    sessionStarted: state.startedAt,
    snapshot: since && state.snapshotAt <= since ? null : state.snapshot,
    at: state.snapshotAt,
    ageMs: state.snapshotAt ? Date.now() - state.snapshotAt : null,
    posts: state.posts,
  };
}

/* --------------------------------------------------------------- ingest */

function handleIngest(req, res) {
  if (req.method !== 'POST') return sendText(res, 405, 'method not allowed');

  const auth = String(req.headers.authorization || '').trim();
  const match = /^Bearer\s+([0-9a-f]{48})$/.exec(auth);
  if (!match) return sendText(res, 401, 'missing or malformed bearer token');
  if (!state.code) ensureCode();
  if (match[1] !== state.code) {
    log('拒绝：会话码不匹配');
    return sendText(res, 403, 'unknown session code');
  }

  const now = Date.now();
  if (now - postWindowStart >= 1000) {
    postWindowStart = now;
    postWindowCount = 0;
  }
  if (++postWindowCount > POST_LIMIT_PER_SEC) return sendText(res, 429, 'slow down');

  readBody(req, MAX_BODY, (err, body) => {
    if (err) return sendText(res, 413, 'payload too large');

    let payload;
    try {
      payload = JSON.parse(body);
    } catch {
      return sendText(res, 400, 'invalid json');
    }
    if (!payload || typeof payload !== 'object' || payload.v !== 1) {
      return sendText(res, 400, 'unexpected payload');
    }

    const first = !state.snapshot;
    state.snapshot = payload;
    state.snapshotAt = Date.now();
    state.pairedAt = state.pairedAt || state.snapshotAt;
    state.posts += 1;
    if (first) {
      log(`设备已连上，模式 ${payload.m ?? '?'}，水温 ${payload.w ?? '?'}`);
    }

    broadcast({ type: 'snapshot', snapshot: payload, at: state.snapshotAt });
    res.writeHead(204);
    res.end();
  });
}

/* ------------------------------------------------------------------- sse */

function broadcast(message) {
  const frame = `data: ${JSON.stringify(message)}\n\n`;
  for (const client of streams) {
    try {
      client.res.write(frame);
    } catch {
      streams.delete(client);
    }
  }
}

function handleEvents(req, res) {
  res.writeHead(200, {
    'Content-Type': 'text/event-stream; charset=utf-8',
    'Cache-Control': 'no-cache, no-transform',
    Connection: 'keep-alive',
    'X-Accel-Buffering': 'no',
  });
  res.write('retry: 1500\n\n');

  const client = { res };
  streams.add(client);

  res.write(`data: ${JSON.stringify({
    type: 'hello',
    code: state.code,
    paired: Boolean(state.pairedAt),
    snapshot: state.snapshot,
    at: state.snapshotAt,
    ageMs: state.snapshotAt ? Date.now() - state.snapshotAt : null,
    posts: state.posts,
  })}\n\n`);

  const tick = setInterval(() => {
    try {
      res.write(': ping\n\n');
    } catch {
      clearInterval(tick);
      streams.delete(client);
    }
  }, 15000);

  const close = () => {
    clearInterval(tick);
    streams.delete(client);
  };
  req.on('close', close);
  req.on('error', close);
  res.on('error', close);
}

/* ---------------------------------------------------------------- static */

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.svg': 'image/svg+xml',
  '.png': 'image/png',
  '.ico': 'image/x-icon',
  '.webmanifest': 'application/manifest+json',
};

function serveStatic(pathname, res) {
  const rel = pathname === '/' ? 'index.html' : pathname.replace(/^\/+/, '');
  const file = path.resolve(PUBLIC_DIR, rel);
  if (!file.startsWith(PUBLIC_DIR + path.sep) && file !== path.join(PUBLIC_DIR, 'index.html')) {
    return sendText(res, 403, 'forbidden');
  }
  fs.readFile(file, (err, data) => {
    if (err) return sendText(res, 404, 'not found');
    res.writeHead(200, {
      'Content-Type': MIME[path.extname(file).toLowerCase()] || 'application/octet-stream',
      'Content-Length': data.length,
      'Cache-Control': 'no-cache',
    });
    res.end(data);
  });
}

/* ---------------------------------------------------------------- server */

const server = http.createServer((req, res) => {
  const url = new URL(req.url, `http://${req.headers.host || 'localhost'}`);
  const pathname = url.pathname;

  if (req.method === 'OPTIONS') {
    res.writeHead(204, { Allow: 'GET,POST,OPTIONS' });
    return res.end();
  }

  if (pathname === '/pair') {
    if (url.searchParams.get('new') === '1') {
      state.code = newCode();
      state.pairedAt = 0;
      state.snapshot = null;
      state.snapshotAt = 0;
      log('会话已重置，新码:', state.code);
    }
    ensureCode();
    return sendText(res, 200, state.code);
  }

  if (pathname === '/ingest') return handleIngest(req, res);
  if (pathname === '/events') return handleEvents(req, res);
  if (pathname === '/api/state') return sendJson(res, 200, stateFor(Number(url.searchParams.get('since')) || 0));
  if (pathname === '/admin/reset') {
    state.code = newCode();
    state.pairedAt = 0;
    state.snapshot = null;
    state.snapshotAt = 0;
    broadcast({ type: 'reset', code: state.code });
    return sendJson(res, 200, { ok: true, code: state.code });
  }
  if (pathname === '/healthz') return sendText(res, 200, 'ok');

  return serveStatic(pathname, res);
});

server.listen(PORT, HOST, () => {
  ensureCode();
  const link = `LINK ${state.code}`;
  console.log('');
  console.log('  智能洗脚桶 · 手机看板已启动');
  console.log('  ─────────────────────────────────────────');
  console.log(`  本机打开   http://127.0.0.1:${PORT}`);
  for (const item of lanAddresses()) {
    console.log(`  手机打开   http://${item.address}:${PORT}   (${item.name})`);
  }
  console.log(`  配对码     ${link}`);
  console.log('  ─────────────────────────────────────────');
  console.log('  把上面的 LINK 命令粘到 Wokwi 串口监视器，按回车。');
  console.log('  设备上报地址: POST /ingest  (Authorization: Bearer <码>)');
  console.log('');
});

server.on('error', (err) => {
  if (err.code === 'EADDRINUSE') {
    console.error(`端口 ${PORT} 已被占用。换端口：set PORT=4180 && node server.js`);
  } else {
    console.error(err);
  }
  process.exit(1);
});
