// Query worker: owns the replay engine and synchronous read handles on the shards' page
// files. Serves "load this stock", "book after record i", "decode record i" and
// "bin this time window" (deep zoom) requests from the main thread.
import { Core } from '../wasm.js';

const PAGE = 4096;
let core, x, replay = 0, handles = [], mem = [], current = -1;

async function open({ dayId, shards, memPages }) {
  handles.forEach((h) => h && h.close());
  handles = [];
  mem = [];
  if (memPages) {
    mem = memPages.map((chunks) => {
      const total = chunks.reduce((a, c) => a + c.byteLength, 0);
      const out = new Uint8Array(total);
      let o = 0;
      for (const c of chunks) { out.set(new Uint8Array(c.buffer || c, c.byteOffset || 0, c.byteLength), o); o += c.byteLength; }
      return out;
    });
    return;
  }
  const root = await navigator.storage.getDirectory();
  const dir = await (await root.getDirectoryHandle('tickmap')).getDirectoryHandle(dayId);
  for (let s = 0; s < shards; s++) {
    const fh = await dir.getFileHandle(`pages_${s}.bin`);
    handles.push(await fh.createSyncAccessHandle());
  }
}

// Reads pages given as interleaved (shard, pageNo) pairs into a wasm buffer, in order.
function readPages(pairs) {
  const n = pairs.length / 2;
  const ptr = core.scratchRaw('pages', n * PAGE);
  let i = 0;
  while (i < n) {
    const s = pairs[2 * i], p0 = pairs[2 * i + 1];
    let j = i + 1;  // coalesce runs of consecutive pages in the same file
    while (j < n && pairs[2 * j] === s && pairs[2 * j + 1] === p0 + (j - i)) j++;
    const dst = core.u8(ptr + i * PAGE, (j - i) * PAGE);
    if (handles.length) handles[s].read(dst, { at: p0 * PAGE });
    else dst.set(mem[s].subarray(p0 * PAGE, (p0 + j - i) * PAGE));
    i = j;
  }
  return { ptr, n };
}

function loadStock({ pages }) {
  const t0 = performance.now();
  const { ptr, n } = readPages(pages);
  const t1 = performance.now();
  if (!replay) replay = x.tm_replay_new();
  const records = x.tm_replay_load(replay, ptr, n);
  const t2 = performance.now();
  const get = (w, T) => core.copy(T, 'tm_replay_out', replay, w);
  const ts64 = get(0, BigUint64Array);
  const ts = new Float64Array(ts64.length);
  for (let i = 0; i < ts.length; i++) ts[i] = Number(ts64[i]);
  const r = {
    records, ts, kind: get(1, Uint8Array), price: get(2, Uint32Array), shares: get(3, Uint32Array),
    bboRec: get(4, Uint32Array), bidPx: get(5, Uint32Array), askPx: get(6, Uint32Array), bidSz: get(7, Uint32Array), askSz: get(8, Uint32Array),
    timing: { readMs: t1 - t0, decodeMs: t2 - t1, pages: n },
  };
  return [r, [r.ts.buffer, r.kind.buffer, r.price.buffer, r.shares.buffer, r.bboRec.buffer, r.bidPx.buffer, r.askPx.buffer, r.bidSz.buffer, r.askSz.buffer]];
}

function seek({ index, maxLevels = 40, maxOrders = 300 }) {
  const t0 = performance.now();
  x.tm_replay_seek(replay, index, maxLevels, maxOrders);
  const ms = performance.now() - t0;
  const nb = x.tm_replay_book_meta(replay, 0), na = x.tm_replay_book_meta(replay, 1), live = x.tm_replay_book_meta(replay, 2);
  const lv = core.out('tm_replay_out', replay, 9);
  const ld = core.dv(lv.ptr, lv.len);
  const od = (() => { const o = core.out('tm_replay_out', replay, 10); return core.dv(o.ptr, o.len); })();
  const L = core.sizes.level, O = core.sizes.order;
  const levels = [];
  for (let i = 0; i < nb + na; i++) {
    const b = i * L;
    const first = ld.getUint32(b + 16, true), count = ld.getUint32(b + 20, true);
    const orders = [];
    for (let k = 0; k < count; k++) {
      const o = (first + k) * O;
      orders.push({ ref: Number(od.getBigUint64(o, true)), addTs: Number(od.getBigUint64(o + 8, true)), shares: od.getUint32(o + 16, true), mpid: od.getUint32(o + 20, true), addRec: od.getUint32(o + 24, true) });
    }
    levels.push({ price: ld.getUint32(b, true), count: ld.getUint32(b + 4, true), shares: Number(ld.getBigUint64(b + 8, true)), orders });
  }
  return [{ index, bids: levels.slice(0, nb), asks: levels.slice(nb), live, ms }, []];
}

function record({ index }) {
  const { ptr, len } = core.out('tm_replay_record', replay, index);
  const d = core.dv(ptr, len);
  const big = (o) => Number(d.getBigUint64(o, true));
  const rawLen = d.getUint8(69);
  const r = {
    ts: big(0), ref: big(8), newRef: big(16), match: big(24), crossShares: big(32),
    shares: d.getUint32(40, true), price: d.getUint32(44, true), mpid: d.getUint32(48, true),
    orderSharesBefore: d.getUint32(52, true), orderPrice: d.getUint32(56, true), index: d.getUint32(60, true),
    kind: d.getUint8(64), flags: d.getUint8(65), side: String.fromCharCode(d.getUint8(66) || 32), crossType: String.fromCharCode(d.getUint8(67) || 32),
    rawType: String.fromCharCode(d.getUint8(68) || 32), raw: core.u8(ptr + 70, rawLen).slice(),
  };
  return [r, []];
}

function windowBins({ pages, t0, t1, nbins, rowOf, nrows }) {
  const q0 = performance.now();
  const { ptr, n } = readPages(pages);
  const cats = core.scratchRaw('cats', nbins * 5 * 4);
  core.u8(cats, nbins * 5 * 4).fill(0);
  let rowPtr = 0, rowsPtr = 0;
  if (rowOf) {
    rowPtr = core.scratch('rowOf', new Uint8Array(rowOf.buffer, rowOf.byteOffset, rowOf.byteLength));
    rowsPtr = core.scratchRaw('rows', nrows * nbins * 4);
    core.u8(rowsPtr, nrows * nbins * 4).fill(0);
  }
  const hits = x.tm_window_bins(ptr, n, t0, t1, nbins, cats, rowPtr, rowsPtr);
  const out = { t0, t1, nbins, hits, pages: n, ms: performance.now() - q0, cats: core.view(Uint32Array, cats, nbins * 5 * 4).slice() };
  const transfer = [out.cats.buffer];
  if (rowOf) { out.rows = core.view(Uint32Array, rowsPtr, nrows * nbins * 4).slice(); transfer.push(out.rows.buffer); }
  return [out, transfer];
}

const handlers = { loadStock, seek, record, windowBins };

onmessage = async ({ data }) => {
  const { id, type } = data;
  try {
    if (type === 'init') {
      core = await Core.load(data.wasmUrl);
      x = core.x;
      // scratch buffer without an initial copy
      core.scratchRaw = (name, bytes) => {
        core._scratch ??= {};
        let s = core._scratch[name];
        if (!s || s.cap < bytes) { if (s) core.free(s.ptr); s = core._scratch[name] = { ptr: core.alloc(Math.max(bytes, 1 << 16)), cap: Math.max(bytes, 1 << 16) }; }
        return s.ptr;
      };
      postMessage({ id, ok: true });
      return;
    }
    if (type === 'open') { await open(data); current = -1; postMessage({ id, ok: true }); return; }
    if (type === 'close') {  // release the exclusive OPFS handles so a new ingest can write the files
      handles.forEach((h) => h && h.close());
      handles = [];
      mem = [];
      postMessage({ id, ok: true });
      return;
    }
    const [result, transfer] = handlers[type](data);
    postMessage({ id, ok: true, result }, transfer);
  } catch (err) {
    postMessage({ id, ok: false, error: String(err && err.message || err) });
  }
};
