// TickMap: wiring. Landing -> ingest (workers) -> Day -> viewer (map, stocks, book, inspector).
import { Day, DAY_START } from './day.js';
import { fmtBytes, fmtCompact, fmtDuration, fmtInt, fmtPrice, fmtTime, NS } from './format.js';
import { GpuLane } from './gpu.js';
import { runIngest, shardCount } from './ingest.js';
import { lower, MapView, upper } from './map.js';
import * as store from './store.js';
import { BookPanel, esc, Inspector, StockList } from './ui.js';
import { Core } from './wasm.js';

const WASM = new URL('../build/tickmap.wasm', import.meta.url).href;
const KERNELS = new URL('../build/kernels.wasm', import.meta.url).href;
const $ = (s) => document.querySelector(s);
const app = $('#app');
const state = { core: null, day: null, stock: null, recIndex: -1, cursor: null, gpu: null, seekMs: 0, tileMs: 0, loadMs: 0, busy: false };

// ---------------------------------------------------------------- query worker RPC
class Rpc {
  constructor(worker) {
    this.w = worker;
    this.id = 0;
    this.pending = new Map();
    worker.onmessage = ({ data }) => {
      const p = this.pending.get(data.id);
      if (!p) return;
      this.pending.delete(data.id);
      data.ok ? p.resolve(data.result) : p.reject(new Error(data.error));
    };
  }
  call(type, payload = {}, transfer = []) {
    const id = ++this.id;
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject });
      this.w.postMessage({ id, type, ...payload }, transfer);
    });
  }
}
const rpc = new Rpc(new Worker(new URL('./workers/query.js', import.meta.url), { type: 'module' }));

// ---------------------------------------------------------------- UI pieces
const setView = (v) => { app.dataset.view = v; };
let toastTimer = null;
function toast(msg, error = false, ms = 4200) {
  const t = $('#toast');
  t.textContent = msg;
  t.className = `toast${error ? ' error' : ''}`;
  t.hidden = false;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => { t.hidden = true; }, ms);
}

const map = new MapView($('#map'), {
  onCursor: (t) => setCursorTime(t),
  onSelectStock: (loc, t) => selectStock(loc, t),
  onTileRequest: (a, b, w) => requestTile(a, b, w),
});
const stockList = new StockList($('#stocks'), (loc) => selectStock(loc));
const bookPanel = new BookPanel($('#book'));
const inspector = new Inspector($('#inspector'));

// ---------------------------------------------------------------- capabilities
const SIMD_PROBE = new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0, 1, 5, 1, 96, 0, 1, 123, 3, 2, 1, 0, 10, 10, 1, 8, 0, 65, 0, 253, 15, 253, 98, 11]);
function capabilities() {
  return [
    ['WebAssembly SIMD', WebAssembly.validate(SIMD_PROBE)],
    [`${shardCount()} parse workers`, typeof Worker === 'function'],
    ['Shared memory (cross-origin isolated)', !!self.crossOriginIsolated],
    ['Native gzip (DecompressionStream)', typeof DecompressionStream === 'function'],
    ['Private disk (OPFS)', store.opfsSupported()],
    ['WebGPU', !!navigator.gpu],
  ];
}
function renderCaps() {
  $('#caps').innerHTML = capabilities().map(([n, ok]) => `<span class="cap${ok ? '' : ' off'}"><i></i>${esc(n)}</span>`).join('');
}

async function renderRecent() {
  const days = await store.listDays();
  $('#recent').hidden = !days.length;
  $('#recent-list').innerHTML = days.map((d) => `
    <div class="recent-item" data-id="${esc(d.id)}">
      <span class="n">${esc(d.meta.name)}</span>
      <span class="m">${fmtCompact(d.meta.messages)} msgs · ${fmtInt(d.meta.stocks.length)} stocks</span>
      <button class="primary" data-act="open">Open</button><button class="ghost" data-act="del">Delete</button>
    </div>`).join('');
}
$('#recent-list').addEventListener('click', async (e) => {
  const btn = e.target.closest('button');
  const item = e.target.closest('.recent-item');
  if (!btn || !item) return;
  if (btn.dataset.act === 'del') { await store.deleteDay(item.dataset.id); renderRecent(); return; }
  try {
    const t0 = performance.now();
    const day = await Day.fromStore(item.dataset.id, state.core, store);
    await openDay(day);
    toast(`Reopened from disk in ${fmtDuration((performance.now() - t0) / 1000)}, no second pass over the file`);
  } catch (err) {
    toast(`Could not reopen: ${err.message}`, true);
  }
});

// ---------------------------------------------------------------- ingest
async function startIngest(src) {
  if (state.busy) return;
  state.busy = true;
  await rpc.call('close').catch(() => {});
  state.day = null;
  state.stock = null;
  setView('loading');
  $('#load-name').textContent = src.file ? `Reading ${src.file.name}` : 'Generating a synthetic day';
  $('#load-bar').style.width = '0%';
  const chart = $('#load-chart');
  try {
    const ing = await runIngest({ ...src, wasmUrl: WASM, onProgress: (p) => renderProgress(p, chart) });
    $('#load-foot').textContent = 'Merging shard pyramids (SIMD) and building the zoom levels…';
    await new Promise((r) => setTimeout(r, 20));
    const day = Day.fromIngest(ing, state.core);
    await openDay(day);
    const t = day.meta.timing;
    toast(`${fmtCompact(day.meta.messages)} messages in ${fmtDuration(t.seconds)} · ${fmtCompact(t.mps)} msg/s · ${Math.round(t.mbps)} MB/s`, false, 6000);
    day.save(store).then((ok) => { if (ok) renderRecent(); }).catch(() => {});
  } catch (err) {
    console.error(err);
    setView('landing');
    toast(err.message, true, 8000);
  } finally {
    state.busy = false;
  }
}

function renderProgress(p, chart) {
  const frac = p.total ? Math.min(1, p.compressed / p.total) : 0;
  $('#load-bar').style.width = `${(frac * 100).toFixed(1)}%`;
  $('#load-pct').textContent = `${(frac * 100).toFixed(1)}%`;
  const eta = frac > 0.01 && frac < 1 ? (p.seconds * (1 - frac)) / frac : 0;
  const stats = [
    ['Read', `${fmtBytes(p.compressed)}`], ['Decompressed', fmtBytes(p.processedBytes)], ['Messages', fmtCompact(p.messages)],
    ['Elapsed', fmtDuration(p.seconds)], ['Throughput', `${fmtCompact(p.messages / Math.max(0.001, p.seconds))}/s`],
    ['Inflate rate', `${Math.round(p.processedBytes / Math.max(0.001, p.seconds) / 1e6)} MB/s`], ['Pages on disk', fmtBytes(p.written)],
    ['Time left', eta ? fmtDuration(eta) : p.readerDone ? 'finishing' : '…'],
  ];
  $('#load-grid').innerHTML = stats.map(([k, v]) => `<div class="stat"><span>${k}</span><b>${v}</b></div>`).join('');
  $('#load-foot').textContent = `${p.shards} WebAssembly engines in parallel · ${p.sab ? 'SharedArrayBuffer ring (Atomics)' : 'message ports (page is not cross-origin isolated)'} · ${p.opfs ? 'pages written to OPFS' : 'pages kept in memory (no OPFS)'}`;
  if (p.live) drawLive(chart, p.live);
}

function drawLive(canvas, live) {
  const dpr = window.devicePixelRatio || 1;
  const w = canvas.clientWidth, h = canvas.clientHeight;
  if (canvas.width !== w * dpr) { canvas.width = w * dpr; canvas.height = h * dpr; }
  const g = canvas.getContext('2d');
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.clearRect(0, 0, w, h);
  const s0 = 3600, s1 = 17 * 3600 + 300;  // 04:00 .. 20:05 relative to 03:00
  const cols = Math.floor(w);
  const v = new Float32Array(cols);
  let max = 1;
  for (let c = 0; c < cols; c++) {
    const a = Math.floor(s0 + (c / cols) * (s1 - s0)), b = Math.floor(s0 + ((c + 1) / cols) * (s1 - s0));
    let s = 0;
    for (let i = a; i < Math.max(a + 1, b); i++) s += live[i] || 0;
    v[c] = s / Math.max(1, b - a);
    if (v[c] > max) max = v[c];
  }
  const grad = g.createLinearGradient(0, 0, 0, h);
  grad.addColorStop(0, 'rgba(251,191,36,0.85)');
  grad.addColorStop(1, 'rgba(251,191,36,0.05)');
  g.fillStyle = grad;
  g.beginPath();
  g.moveTo(0, h);
  for (let c = 0; c < cols; c++) g.lineTo(c, h - 6 - (v[c] / max) * (h - 18));
  g.lineTo(cols, h);
  g.fill();
  g.fillStyle = '#5b6578';
  g.font = '10px ui-monospace, monospace';
  for (const [label, sec] of [['04:00', 3600], ['09:30', 6.5 * 3600], ['12:00', 9 * 3600], ['16:00', 13 * 3600], ['20:00', 17 * 3600]]) {
    const x = ((sec - s0) / (s1 - s0)) * w;
    g.fillRect(x, h - 4, 1, 4);
    g.fillText(label, Math.min(w - 32, Math.max(2, x - 14)), 12);
  }
}

// ---------------------------------------------------------------- open a day
async function openDay(day) {
  state.day = day;
  state.stock = null;
  state.recIndex = -1;
  await rpc.call('open', { dayId: day.meta.id, shards: day.meta.shards, memPages: day.memPages });
  stockList.setStocks(day.stocks);
  map.setDay(day);
  const m = day.meta;
  $('#dayinfo').innerHTML = `<span class="name">${esc(m.name)}</span>
    <span><b>${fmtInt(m.messages)}</b> messages</span><span><b>${fmtInt(m.stocks.length)}</b> stocks</span>
    <span><b>${fmtBytes(m.bytes)}</b></span><span>opened in <b>${fmtDuration(m.timing.seconds)}</b></span>`;
  setView('viewer');
  $('#btn-capture').hidden = !m.capture;
  if (m.capture) {
    renderCapture(m.capture);
    if (m.capture.stats.gaps) toast(`Capture: ${fmtInt(m.capture.stats.gaps)} sequence gaps, ${fmtInt(m.capture.stats.missing)} messages lost. Open the capture report.`, false, 7000);
  }
  bookPanel.empty('Pick a stock to see its order book');
  inspector.empty('Messages of the selected stock appear here');
  map.resize();
  map.invalidate();
  const first = day.stocks[0];
  if (first) await selectStock(first.locate, 9.5 * NS.h + 2 * NS.s);
  updateStatus();
}

// ---------------------------------------------------------------- stock + cursor
async function selectStock(locate, atTime) {
  const day = state.day;
  const s = day && day.byLocate.get(locate);
  if (!s) return;
  state.loadingLoc = locate;
  stockList.setSelected(locate);
  $('#book-sub').textContent = `${s.symbol} · loading ${fmtInt(day.pageStart[locate + 1] - day.pageStart[locate])} pages…`;
  const pages = day.stockPages(locate);
  const t0 = performance.now();
  let r;
  try {
    r = await rpc.call('loadStock', { pages }, [pages.buffer]);
  } catch (err) {
    toast(`Could not load ${s.symbol}: ${err.message}`, true);
    return;
  }
  if (state.loadingLoc !== locate) return;  // another stock was picked meanwhile
  state.loadMs = performance.now() - t0;
  r.bboTs = new Float64Array(r.bboRec.length);
  for (let i = 0; i < r.bboRec.length; i++) r.bboTs[i] = r.ts[r.bboRec[i]];
  let lo = Infinity, hi = 0;
  for (let i = 0; i < r.bidPx.length; i++) { const b = r.bidPx[i], a = r.askPx[i]; if (b) { lo = Math.min(lo, b); hi = Math.max(hi, b); } if (a) { lo = Math.min(lo, a); hi = Math.max(hi, a); } }
  r.minPx = lo; r.maxPx = hi;
  state.stock = { locate, symbol: s.symbol, info: s, data: r };
  map.setStock(state.stock);
  toastIfSlow(s, r);
  let t = atTime ?? state.cursor;
  if (t == null || t < r.ts[0] || t > r.ts[r.ts.length - 1]) t = r.ts[Math.min(r.ts.length - 1, lower(r.ts, 9.5 * NS.h))] ?? r.ts[0];
  setCursorTime(t);
  updateStatus();
}

function toastIfSlow(s, r) {
  const ms = state.loadMs;
  toast(`${s.symbol}: ${fmtInt(r.records)} messages rebuilt from ${fmtInt(r.timing.pages)} pages in ${ms < 1000 ? `${ms.toFixed(0)} ms` : fmtDuration(ms / 1000)}`, false, 2600);
}

function setCursorTime(t, center = false) {
  state.cursor = t;
  map.setCursor(t, { center });
  const st = state.stock;
  if (!st) return;
  const idx = upper(st.data.ts, t) - 1;  // last message at or before the cursor
  state.recIndex = idx;
  requestSeek(idx);
}

function step(n) {
  const st = state.stock;
  if (!st || !st.data.records) return;
  const idx = Math.max(0, Math.min(st.data.records - 1, (state.recIndex < 0 ? -1 : state.recIndex) + n));
  state.recIndex = idx;
  state.cursor = st.data.ts[idx];
  map.setCursor(state.cursor, { center: true });
  requestSeek(idx);
}

// Coalesced: while one rebuild is in flight only the latest request waits behind it.
let seekBusy = false, seekNext = null;
function requestSeek(index) {
  seekNext = index;
  if (!seekBusy) pumpSeek();
}
async function pumpSeek() {
  seekBusy = true;
  while (seekNext !== null) {
    const idx = seekNext;
    seekNext = null;
    const st = state.stock;
    try {
      const [book, rec] = await Promise.all([rpc.call('seek', { index: idx }), idx >= 0 ? rpc.call('record', { index: idx }) : Promise.resolve(null)]);
      if (st !== state.stock) continue;
      state.seekMs = book.ms;
      bookPanel.render(st, book, state.cursor, st.data.records);
      $('#book-sub').textContent = `${st.symbol} · ${fmtTime(state.cursor, 9)}`;
      if (rec) inspector.render(rec, idx, st.data.records, st);
      else inspector.empty('Cursor is before the first message of this stock');
      updateStatus();
    } catch (err) {
      console.error(err);
    }
  }
  seekBusy = false;
}

// ---------------------------------------------------------------- exact tiles
let tileTimer = null, tileKey = '';
function requestTile(a, b, w) {
  const key = `${a}|${b}|${w}`;
  if (key === tileKey) return;
  tileKey = key;
  clearTimeout(tileTimer);
  tileTimer = setTimeout(async () => {
    const day = state.day;
    const pages = day.windowPages(a, b);
    if (pages.length / 2 > 30000) return;  // too wide for exact bins (and ~120 MB of pages): the pyramid covers it
    const rowOf = new Uint16Array(65536).fill(0xffff);
    day.heatLoc.forEach((l, r) => { rowOf[l] = r; });
    try {
      const res = await rpc.call('windowBins', { pages, t0: a, t1: b, nbins: w, rowOf, nrows: day.heatLoc.length }, [pages.buffer, rowOf.buffer]);
      if (key !== tileKey) return;
      state.tileMs = res.ms;
      state.tilePages = res.pages;
      map.tile = res;
      map.invalidate();
      updateStatus();
    } catch (err) {
      console.error(err);
    }
  }, 60);
}

// ---------------------------------------------------------------- status bar
function updateStatus() {
  const d = state.day;
  if (!d) return;
  const m = d.meta;
  $('#status-left').innerHTML = `${esc(m.name)} · ${fmtTime(m.firstTs, 0)}–${fmtTime(m.lastTs, 0)} · peak ${fmtCompact(d.peakRate)} msg/s at ${fmtTime(d.peakSecond, 0)}`;
  const parts = [
    state.gpu ? '<span class="ok">WebGPU</span>' : 'Canvas',
    `${m.shards} engines${m.sab ? ' · shared memory' : ''}`,
    state.stock ? `load ${state.loadMs.toFixed(0)} ms` : '',
    state.stock ? `book ${state.seekMs.toFixed(2)} ms` : '',
    state.tileMs ? `tile ${state.tileMs.toFixed(0)} ms (${fmtInt(state.tilePages)} pages)` : '',
    `frame ${map.frameMs.toFixed(1)} ms`,
  ].filter(Boolean);
  $('#status-right').innerHTML = parts.join(' · ');
}

// ---------------------------------------------------------------- input wiring
const fileInput = $('#file-input');
const chooseFile = () => fileInput.click();
$('#btn-open').addEventListener('click', chooseFile);
$('#btn-choose').addEventListener('click', chooseFile);
fileInput.addEventListener('change', () => { if (fileInput.files[0]) startIngest({ file: fileInput.files[0] }); fileInput.value = ''; });
$('#btn-demo').addEventListener('click', () => startIngest({ synthetic: { stocks: 48, messages: 6_000_000, seed: 20191230 } }));
$('#btn-demo-cap').addEventListener('click', () => startIngest({ synthetic: { stocks: 32, messages: 2_500_000, seed: 7, capture: true } }));

// ---------------------------------------------------------------- capture report
function renderCapture(c) {
  const s = c.stats;
  const cell = (k, v) => `<div class="stat"><span>${k}</span><b>${v}</b></div>`;
  $('#cap-stats').innerHTML = [
    cell('Packets', fmtCompact(s.packets)), cell('MoldUDP64', fmtCompact(s.mold)), cell('Messages', fmtCompact(s.messages)),
    cell('Gaps', fmtInt(s.gaps)), cell('Lost msgs', fmtInt(s.missing)), cell('Duplicates', fmtInt(s.duplicates)),
  ].join('');
  const gapRows = c.gaps.slice(0, 2000).map((g) => `<div class="cap-row" data-ts="${g.itchTs}"><span>${fmtTime(g.itchTs, 6)}</span><span>seq ${fmtInt(g.firstMissing)}</span><span class="miss">−${fmtInt(g.missing)} msgs</span><span>s${g.stream}</span></div>`).join('');
  $('#cap-gaps').innerHTML = `<div class="cap-row head"><span>Time</span><span>First missing</span><span>Lost</span><span>Stream</span></div>${gapRows || '<div class="empty">No gaps: every sequence number arrived</div>'}`;
  const burstRows = c.bursts.map((b) => `<div class="cap-row" data-ts="${b.itchTs}"><span>${fmtTime(b.itchTs, 6)}</span><span>${b.windowNs >= 1e6 ? '1 ms' : '100 µs'}</span><span>${fmtInt(b.messages)} msgs</span><span>${fmtCompact(b.messages / (b.windowNs / 1e9))}/s</span></div>`).join('');
  $('#cap-bursts').innerHTML = `<div class="cap-row head"><span>Time</span><span>Window</span><span>Messages</span><span>Rate</span></div>${burstRows}`;
}
$('#btn-capture').addEventListener('click', () => { $('#capture').hidden = false; });
$('#capture-close').addEventListener('click', () => { $('#capture').hidden = true; });
$('#capture').addEventListener('click', (e) => {
  const row = e.target.closest('.cap-row[data-ts]');
  if (!row || !state.day) return;
  const t = Number(row.dataset.ts);
  if (!t) return;
  $('#capture').hidden = true;
  map.zoomTo(t, 20 * NS.ms);
  setCursorTime(t);
});

const drop = $('#drop');
['dragenter', 'dragover'].forEach((ev) => window.addEventListener(ev, (e) => { e.preventDefault(); drop.classList.add('over'); }));
['dragleave', 'drop'].forEach((ev) => window.addEventListener(ev, (e) => { e.preventDefault(); if (ev === 'drop' || e.target === document.documentElement) drop.classList.remove('over'); }));
window.addEventListener('drop', (e) => {
  const f = e.dataTransfer && e.dataTransfer.files[0];
  drop.classList.remove('over');
  if (f) startIngest({ file: f });
});

$('#presets').addEventListener('click', (e) => {
  const p = e.target.closest('button')?.dataset.preset;
  const d = state.day;
  if (!p || !d) return;
  if (p === 'day') map.setView(...d.range);
  if (p === 'open') map.setView(9.5 * NS.h - 20 * NS.s, 9.5 * NS.h + 40 * NS.s);
  if (p === 'close') map.setView(16 * NS.h - 40 * NS.s, 16 * NS.h + 20 * NS.s);
  if (p === 'peak') map.zoomTo(d.peakSecond + NS.s / 2, 1.2 * NS.s);
  if (p === 'cursor' && state.cursor != null) map.zoomTo(state.cursor, NS.ms);
});

$('#inspector').querySelector('.nav').addEventListener('click', (e) => {
  const n = Number(e.target.closest('button')?.dataset.step);
  if (n) step(n);
});

$('#jump').addEventListener('submit', (e) => {
  e.preventDefault();
  const m = $('#jump-input').value.trim().match(/^(\d{1,2}):(\d{2})(?::(\d{2})(?:\.(\d{1,9}))?)?$/);
  if (!m) { toast('Use HH:MM:SS.nnnnnnnnn, e.g. 09:30:00.000123456', true); return; }
  const ns = ((Number(m[1]) * 60 + Number(m[2])) * 60 + Number(m[3] || 0)) * 1e9 + Number((m[4] || '').padEnd(9, '0'));
  setCursorTime(ns, true);
  const span = map.view[1] - map.view[0];
  map.zoomTo(ns, Math.min(span, 10 * NS.ms));
});

$('#btn-help').addEventListener('click', () => { $('#help').hidden = false; });
$('#help-close').addEventListener('click', () => { $('#help').hidden = true; });

window.addEventListener('keydown', (e) => {
  if (e.target.matches('input, select, textarea')) {
    if (e.key === 'Escape') e.target.blur();
    return;
  }
  if (app.dataset.view !== 'viewer') return;
  const span = map.view[1] - map.view[0], mid = (map.view[0] + map.view[1]) / 2;
  switch (e.key) {
    case 'ArrowRight': step(e.shiftKey ? 100 : 1); break;
    case 'ArrowLeft': step(e.shiftKey ? -100 : -1); break;
    case '+': case '=': map.zoomTo(state.cursor ?? mid, span / 2); break;
    case '-': case '_': map.zoomTo(state.cursor ?? mid, span * 2); break;
    case 'Home': map.setView(...state.day.range); break;
    case 'Enter': if (state.cursor != null) map.zoomTo(state.cursor, NS.ms); break;
    case '/': e.preventDefault(); $('#stocks input').focus(); break;
    case '?': $('#help').hidden = !$('#help').hidden; break;
    case 'Escape': $('#help').hidden = true; $('#capture').hidden = true; break;
    default: return;
  }
  e.preventDefault();
});
setInterval(() => { if (app.dataset.view === 'viewer') updateStatus(); }, 1000);

// ---------------------------------------------------------------- boot
(async function boot() {
  renderCaps();
  try {
    state.core = await Core.load(WASM, KERNELS);
    await rpc.call('init', { wasmUrl: WASM });
  } catch (err) {
    toast(`Could not load the WebAssembly core: ${err.message}. Run scripts/build-wasm.sh first.`, true, 15000);
    return;
  }
  state.gpu = await GpuLane.create($('#map canvas.gpu'), () => {
    state.gpu = null;
    map.setGpu(null);
    $('#map canvas.gpu').style.display = 'none';
    updateStatus();
  });
  if (state.gpu) map.setGpu(state.gpu); else $('#map canvas.gpu').style.display = 'none';
  renderRecent();
})();
