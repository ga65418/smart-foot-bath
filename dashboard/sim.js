#!/usr/bin/env node
/**
 * 设备模拟器：不用 ESP32 也能让看板动起来。
 *
 *   node sim.js                  # 连本机 4179，自动取配对码
 *   node sim.js --port 4180
 *   node sim.js --once           # 只发一帧（调试用）
 *
 * 发送的 JSON 与 sketch.ino 的 publishTelemetry() 完全同构，只是多一个 "sim": true。
 */
'use strict';

const args = process.argv.slice(2);
function opt(name, fallback) {
  const i = args.indexOf('--' + name);
  if (i >= 0 && args[i + 1]) return args[i + 1];
  return fallback;
}
const HOST = opt('host', '127.0.0.1');
const PORT = Number(opt('port', process.env.PORT || 4179));
const ONCE = args.includes('--once');
const INTERVAL = Number(opt('interval', 500));
const BASE = `http://${HOST}:${PORT}`;

const DIST = 0.010, TRACK = 0.18;

function buildRoute() {
  const segs = [];
  const push = (l, r, n) => { for (let i = 0; i < n; i++) segs.push([l, r]); };
  push(5, 5, 24);
  push(3, 7, 20);
  push(6, 6, 16);
  push(8, 4, 20);
  push(5, 5, 20);
  push(2, 6, 16);
  return segs;
}

const route = buildRoute();
const state = { p: 0, x: 0, y: 0, a: 0, temp: 27.2, target: 40, ms: 0, mode: 'READY' };

function advance() {
  if (state.mode === 'READY') {
    if (state.ms > 4000) state.mode = 'PLAY';
    return;
  }
  if (state.mode === 'PLAY') {
    const seg = route[state.p];
    const travel = (seg[0] + seg[1]) / 2 * DIST;
    const turn = (seg[1] - seg[0]) * DIST / TRACK;
    const ht = turn / 2;
    const chord = Math.abs(ht) < 1e-4 ? travel : travel * Math.sin(ht) / ht;
    state.x += chord * Math.cos(state.a + ht);
    state.y += chord * Math.sin(state.a + ht);
    state.a += turn;
    state.p += 1;
    if (state.p >= route.length) { state.p = route.length; state.mode = 'DONE'; }
  }
}

function payload() {
  const heating = state.temp < state.target - 0.4;
  state.temp += heating ? 0.08 : -0.015;
  state.temp = Math.max(24, Math.min(state.temp, state.target + 1.0));
  return {
    v: 1,
    ms: state.ms,
    w: Math.round(state.temp * 10),
    t: state.target,
    h: heating ? 1 : 0,
    m: state.mode,
    x: Number(state.x.toFixed(5)),
    y: Number(state.y.toFixed(5)),
    a: Number(state.a.toFixed(5)),
    p: state.p,
    f: 0,
    r: route,
    sim: true,
  };
}

async function pair() {
  const res = await fetch(`${BASE}/pair`);
  if (!res.ok) throw new Error('pair failed: ' + res.status);
  const code = (await res.text()).trim();
  if (!/^[0-9a-f]{48}$/.test(code)) throw new Error('unexpected pairing code: ' + code);
  return code;
}

async function send(code) {
  state.ms += INTERVAL;
  advance();
  const body = JSON.stringify(payload());
  const res = await fetch(`${BASE}/ingest`, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json', Authorization: 'Bearer ' + code },
    body,
  });
  return res.status;
}

(async () => {
  let code;
  try {
    code = opt('code', '') || await pair();
  } catch (err) {
    console.error('连不上 relay：' + err.message);
    console.error('先启动 node server.js');
    process.exit(1);
  }

  console.log(`模拟器已连上 ${BASE}`);
  console.log(`设备码 ${code.slice(0, 12)}…（与看板显示的一致）`);
  console.log('按 Ctrl+C 停止\n');

  let last = 0;
  const loop = async () => {
    try {
      const status = await send(code);
      if (status !== 204) console.log('上报返回', status);
    } catch (err) {
      console.log('上报失败:', err.message);
    }
  };

  await loop();
  if (ONCE) return;
  setInterval(loop, INTERVAL);
  setInterval(() => {
    if (state.mode === 'DONE' && state.ms - last > 3000) {
      last = state.ms;
      state.mode = 'READY';
      state.p = 0; state.x = 0; state.y = 0; state.a = 0;
      state.target = state.target >= 42 ? 38 : state.target + 2;
    }
  }, 500);
})();
