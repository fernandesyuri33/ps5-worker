// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Yuri Fernandes
// First job for the app: what works, how much memory, how fast.
const os = require('os'), fs = require('fs'), t0 = performance.now();
const line = (k, v) => console.log(k.padEnd(22), v);
const mib = (n) => Math.round(n / 1048576) + ' MiB';
const time = (f) => { const t = performance.now(); f(); return (performance.now() - t).toFixed(1) + ' ms'; };
line('node', process.version + ', start ' + performance.now().toFixed(0) + ' ms');
line('cpus', os.availableParallelism() + ' of ' + os.cpus().length + ', uid ' + process.getuid() + '/' + process.geteuid());
line('sum loop 3e8', time(() => { let x = 0; for (let i = 0; i < 3e8; i++) x = (x + i * 7) | 0; return x; }));
const N = 1 << 26; let next;
line('random reads', (() => { next = new Uint32Array(N); let s = 1; for (let i = 0; i < N; i++) { s = (Math.imul(s, 1664525) + 1013904223) >>> 0; next[i] = s % N; } let p = 0; const n = 4e6, t = performance.now(); for (let i = 0; i < n; i++) p = next[p ^ (i & 1023)]; return ((performance.now() - t) * 1e6 / n).toFixed(0) + ' ns each, 256 MiB ' + (p & 1); })());
line('json', time(() => { const o = []; for (let i = 0; i < 3e5; i++) o.push({ i, s: 'x' + i }); for (let k = 0; k < 3; k++) JSON.parse(JSON.stringify(o)); }));
line('sha256 64 MiB', time(() => require('crypto').createHash('sha256').update(Buffer.alloc(64 << 20)).digest('hex')));
line('rss', mib(process.memoryUsage().rss));
const d = (process.env.FIRST_DIR || '/data/ps5-node/tmp') + '/app-first'; fs.mkdirSync(d + '/a/b', { recursive: true }); fs.writeFileSync(d + '/a/b/c', 'hi'); line('files', fs.readFileSync(d + '/a/b/c', 'utf8')); fs.rmSync(d, { recursive: true }); line('rmSync', !fs.existsSync(d));
const { Worker } = require('worker_threads');
const src = "let x=0;for(let i=0;i<1e9;i++)x=(x+i*7)|0;require('worker_threads').parentPort.postMessage(x)";
const run = (n) => { const t = performance.now(); return Promise.all(Array.from({ length: n }, () => new Promise((ok, no) => new Worker(src, { eval: true }).on('message', ok).on('error', no)))).then(() => line('workers x' + n, (performance.now() - t).toFixed(0) + ' ms')); };
(async () => { await run(1); await run(4); await run(8);
  await new Promise((ok) => { const s = require('http').createServer((q, r) => r.end('ok')).listen(0, '127.0.0.1', () => fetch('http://127.0.0.1:' + s.address().port).then((r) => r.text()).then((x) => { line('http', x); s.close(); s.closeAllConnections(); ok(); })); });
  line('total', ((performance.now() - t0) / 1000).toFixed(1) + ' s'); })();
