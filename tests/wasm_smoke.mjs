// Node smoke test of the WebAssembly build: generate a day, ingest it with 2 shards, replay
// the busiest stock, seek, and check the hand-written kernel against the C++ SIMD one.
//   node tests/wasm_smoke.mjs
import { readFileSync } from 'node:fs';
import { Core } from '../web/js/wasm.js';

const root = new URL('../web/build/', import.meta.url);
const core = await Core.load(readFileSync(new URL('tickmap.wasm', root)), readFileSync(new URL('kernels.wasm', root)));
const x = core.x;
let failures = 0;
const check = (ok, msg) => { if (!ok) { failures++; console.error('FAIL', msg); } };

console.log(`core: simd=${core.simd}, page entry ${core.sizes.pageEntry} B, stats ${core.sizes.stockStats} B`);

// 1. generate + ingest with 2 shards
const SHARDS = 2;
const engines = Array.from({ length: SHARDS }, (_, s) => x.tm_engine_new(s, SHARDS));
const files = Array.from({ length: SHARDS }, () => []);
const gen = x.tm_gen_new(24, 600000, 7);
let bytes = 0;
const t0 = performance.now();
for (;;) {
  const { ptr, len } = core.out('tm_gen_next', gen, 1 << 20);
  if (!len) break;
  bytes += len;
  // the generator's buffer lives in the same memory: feed it to every shard in place
  for (let s = 0; s < SHARDS; s++) {
    x.tm_engine_feed(engines[s], ptr, len);
    const pg = core.out('tm_engine_pages', engines[s]);
    if (pg.len) files[s].push(core.u8(pg.ptr, pg.len).slice());
    x.tm_engine_pages_clear(engines[s]);
  }
}
for (let s = 0; s < SHARDS; s++) {
  x.tm_engine_finish(engines[s]);
  const pg = core.out('tm_engine_pages', engines[s]);
  if (pg.len) files[s].push(core.u8(pg.ptr, pg.len).slice());
  x.tm_engine_pages_clear(engines[s]);
}
const ms = performance.now() - t0;
const msgs = x.tm_gen_messages(gen);
console.log(`generated+ingested ${msgs.toLocaleString()} messages (${(bytes / 1e6).toFixed(1)} MB) in ${ms.toFixed(0)} ms: ${(msgs / ms / 1e3).toFixed(2)} M msg/s`);

// 2. page index + stats per shard
const PE = core.sizes.pageEntry;
const pagesOf = new Map();  // locate -> [{shard, page_no}]
let owned = 0;
for (let s = 0; s < SHARDS; s++) {
  owned += x.tm_engine_stat(engines[s], 1);
  const { ptr, len } = core.out('tm_engine_out', engines[s], 0);
  const dv = core.dv(ptr, len);
  for (let o = 0; o < len; o += PE) {
    const loc = dv.getUint16(o, true), pageNo = dv.getUint32(o + 4, true);
    if (!pagesOf.has(loc)) pagesOf.set(loc, []);
    pagesOf.get(loc).push({ s, pageNo });
  }
}
check(owned === msgs, `shards own ${owned} of ${msgs} messages`);
const concat = (s) => { const total = files[s].reduce((a, b) => a + b.length, 0); const out = new Uint8Array(total); let o = 0; for (const f of files[s]) { out.set(f, o); o += f.length; } return out; };
const file = [concat(0), concat(1)];

// 3. replay the busiest stock
let best = null;
for (const [loc, list] of pagesOf) if (loc && (!best || list.length > best[1].length)) best = [loc, list];
const [loc, list] = best;
const pages = new Uint8Array(list.length * 4096);
list.forEach((e, i) => pages.set(file[e.s].subarray(e.pageNo * 4096, (e.pageNo + 1) * 4096), i * 4096));
const rp = x.tm_replay_new();
const t1 = performance.now();
const n = x.tm_replay_load(rp, core.scratch('pages', pages), list.length);
const loadMs = performance.now() - t1;
const ts = core.copy(BigUint64Array, 'tm_replay_out', rp, 0);
const bboRec = core.copy(Uint32Array, 'tm_replay_out', rp, 4);
const bid = core.copy(Uint32Array, 'tm_replay_out', rp, 5);
const ask = core.copy(Uint32Array, 'tm_replay_out', rp, 6);
check(ts.length === n, 'record timestamps');
let sorted = true; for (let i = 1; i < n; i++) if (ts[i] < ts[i - 1]) { sorted = false; break; }
check(sorted, 'timestamps non-decreasing');
console.log(`replay locate ${loc}: ${n.toLocaleString()} records from ${list.length} pages in ${loadMs.toFixed(1)} ms, ${bboRec.length.toLocaleString()} bbo changes`);

// 4. seeks: book top equals the bbo arrays
let seekMs = 0;
for (let k = 0; k < 200; k++) {
  const idx = Math.floor(Math.random() * n);
  const s0 = performance.now();
  x.tm_replay_seek(rp, idx, 32, 50);
  seekMs += performance.now() - s0;
  const nb = x.tm_replay_book_meta(rp, 0), na = x.tm_replay_book_meta(rp, 1);
  const lv = core.out('tm_replay_out', rp, 9);
  const dv = core.dv(lv.ptr, lv.len);
  const L = core.sizes.level;
  const gotBid = nb ? dv.getUint32(0, true) : 0, gotAsk = na ? dv.getUint32(nb * L, true) : 0;
  let j = 0, lo = 0, hi = bboRec.length; while (lo < hi) { const m = (lo + hi) >> 1; if (bboRec[m] <= idx) lo = m + 1; else hi = m; } j = lo;
  const wantBid = j ? bid[j - 1] : 0, wantAsk = j ? ask[j - 1] : 0;
  check(gotBid === wantBid && gotAsk === wantAsk, `seek ${idx}: ${gotBid}/${gotAsk} vs ${wantBid}/${wantAsk}`);
}
console.log(`200 random seeks: ${(seekMs / 200).toFixed(3)} ms average`);

// 5. hand-written kernel == C++ SIMD
const N = 100003, src = core.alloc(N * 8), a = core.alloc(N * 4), b = core.alloc(N * 4);
const sv = core.view(Uint32Array, src, N * 8); for (let i = 0; i < 2 * N; i++) sv[i] = (i * 2654435761) >>> 12;
x.tm_halve_u32(a, src, N);
core.kernels.halve(b, src, N);
const av = core.view(Uint32Array, a, N * 4), bv = core.view(Uint32Array, b, N * 4);
let same = true; for (let i = 0; i < N; i++) if (av[i] !== bv[i] || av[i] !== ((sv[2 * i] + sv[2 * i + 1]) >>> 0)) { same = false; break; }
check(same, 'kernels.halve matches tm_halve_u32 and scalar');
core.kernels.add(a, b, N);
let added = true; for (let i = 0; i < N; i++) if (av[i] !== ((bv[i] * 2) >>> 0)) { added = false; break; }
check(added, 'kernels.add');
// 6. capture mode: synthetic MoldUDP64 capture with drops and duplicates
{
  const demo = core.out('tm_capture_demo', 12, 300000, 3);
  const pcap = core.u8(demo.ptr, demo.len).slice();
  check(x.tm_pcap_is_capture(core.scratch('cap', pcap.subarray(0, 4)), 4) === 1, 'capture magic');
  const cap = x.tm_pcap_new();
  let itchBytes = 0;
  for (let o = 0; o < pcap.length; o += 1 << 20) {
    const part = pcap.subarray(o, Math.min(pcap.length, o + (1 << 20)));
    const r = core.out('tm_pcap_feed', cap, core.scratch('capin', part), part.length);
    itchBytes += r.len;
    x.tm_pcap_clear(cap);
  }
  itchBytes += core.out('tm_pcap_finish', cap).len;
  const gaps = x.tm_pcap_stat(cap, 7), missing = x.tm_pcap_stat(cap, 8), msgs = x.tm_pcap_stat(cap, 4), dups = x.tm_pcap_stat(cap, 9);
  check(gaps > 0 && missing > 0 && dups > 0 && msgs > 0 && itchBytes > 0, 'capture analysis');
  console.log(`capture: ${(pcap.length / 1e6).toFixed(1)} MB pcap, ${msgs.toLocaleString()} messages, ${gaps} gaps (${missing} lost), ${dups} duplicate packets`);
}
console.log(failures ? `FAILED (${failures})` : 'wasm smoke test passed');
process.exit(failures ? 1 : 0);
