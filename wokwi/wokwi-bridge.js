/**
 * Wokwi ↔ 看板 桥接
 * 从 Wokwi 页面（CDP 9400）读串口里的 TLM 行，转发到本机 relay。
 *
 *   node bridge.js [会话码] [relay地址]
 *
 * 断线（页面刷新/窗口重开）会自动重连，不会再静默退出。
 */
const http = require('http');

const CDP_PORT = 9400;
const RELAY = process.argv[3] || 'http://127.0.0.1:4179';
const CODE = (process.argv[2] || '727fcf9e130abd465679af2f9aae9c39515b178ff2c94878').trim();

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const getJson = (p) => new Promise((resolve, reject) => {
  http.get({ host: '127.0.0.1', port: CDP_PORT, path: p }, (res) => {
    let b = '';
    res.on('data', (c) => (b += c));
    res.on('end', () => { try { resolve(JSON.parse(b)); } catch (e) { reject(e); } });
  }).on('error', reject);
});

function post(payload) {
  return new Promise((resolve) => {
    const body = JSON.stringify(payload);
    const req = http.request(`${RELAY}/ingest`, {
      method: 'POST',
      headers: {
        'Content-Type': 'application/json',
        Authorization: 'Bearer ' + CODE,
        'Content-Length': Buffer.byteLength(body),
      },
    }, (res) => { res.resume(); resolve(res.statusCode); });
    req.on('error', () => resolve(0));
    req.setTimeout(5000, () => { req.destroy(); resolve(0); });
    req.write(body);
    req.end();
  });
}

/* 连到 Wokwi 页面，返回 { send, ws } */
function connect() {
  return new Promise(async (resolve, reject) => {
    let list;
    try { list = await getJson('/json/list'); } catch (e) { return reject(new Error('CDP 不可达')); }
    const target = list.filter((t) => t.type === 'page' && /wokwi/.test(t.url))[0] || list.find((t) => t.type === 'page');
    if (!target) return reject(new Error('没有页面'));

    const ws = new WebSocket(target.webSocketDebuggerUrl);
    let seq = 0;
    const pending = new Map();
    const failAll = (err) => {
      for (const { reject: rj } of pending.values()) rj(err);
      pending.clear();
    };
    ws.addEventListener('message', (ev) => {
      const m = JSON.parse(ev.data);
      if (m.id && pending.has(m.id)) {
        const p = pending.get(m.id); pending.delete(m.id);
        m.error ? p.reject(new Error(m.error.message)) : p.resolve(m.result);
      }
    });
    ws.addEventListener('close', () => failAll(new Error('WS 已关闭')));
    ws.addEventListener('error', () => failAll(new Error('WS 错误')));
    await new Promise((res, rej) => { ws.addEventListener('open', res); ws.addEventListener('error', rej); });

    const send = (method, params = {}) => new Promise((res, rej) => {
      if (ws.readyState !== 1) return rej(new Error('WS 未连接'));
      const id = ++seq;
      pending.set(id, { resolve: res, reject: rej });
      ws.send(JSON.stringify({ id, method, params }));
      setTimeout(() => { if (pending.has(id)) { pending.delete(id); rej(new Error('超时')); } }, 8000);
    });
    await send('Runtime.enable');
    resolve({ send, ws });
  });
}

(async () => {
  let conn = null;
  let lastMs = -1;
  let sent = 0;
  let fails = 0;

  // 保活：保证事件循环里始终有句柄，进程不会因为等待而"正常退出"
  setInterval(() => { }, 30000);

  console.log(`桥接已启动：读 Wokwi 串口 → ${RELAY}/ingest`);

  while (true) {
    if (!conn) {
      try {
        conn = await connect();
        console.log(`[${new Date().toTimeString().slice(0, 8)}] 已连接 Wokwi 页面`);
      } catch (e) {
        console.log(`[${new Date().toTimeString().slice(0, 8)}] 等 Wokwi 页面… (${e.message})`);
        await sleep(3000);
        continue;
      }
    }

    try {
      const r = await conn.send('Runtime.evaluate', {
        expression: `(() => { const p = document.querySelector('pre.notranslate'); return p ? p.innerText : ''; })()`,
        returnByValue: true,
      });
      const text = r.result.value || '';
      const lines = text.split('\n').filter((l) => l.indexOf('TLM ') === 0);
      if (lines.length) {
        let payload = null;
        try { payload = JSON.parse(lines[lines.length - 1].slice(4).trim()); } catch (e) { payload = null; }
        if (payload && payload.v === 1 && payload.ms !== lastMs) {
          const status = await post(payload);
          if (status === 204) {
            lastMs = payload.ms;
            sent += 1;
            if (sent % 10 === 1) {
              const t = new Date().toTimeString().slice(0, 8);
              console.log(`[${t}] #${sent} mode=${payload.m} w=${payload.w} segs=${(payload.r || []).length} status=${status}`);
            }
          } else {
            fails += 1;
            if (fails % 5 === 1) console.log('relay 返回', status, '（会话码可能变了）');
          }
        }
      }
    } catch (e) {
      console.log(`[${new Date().toTimeString().slice(0, 8)}] 连接断了，重连：${e.message}`);
      try { conn.ws.close(); } catch (err) { }
      conn = null;
      await sleep(1500);
      continue;
    }
    await sleep(400);
  }
})();
