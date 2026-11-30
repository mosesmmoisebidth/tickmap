// Shard worker: one C++ ingest engine (WebAssembly) for the stocks with
// locate % shards == shard. Writes the stock pages straight to an OPFS file through a
// synchronous access handle (no copies through the main thread), then reports the index,
// the pyramids and the statistics.
import { Core } from '../wasm.js';
import { RingReader, SLOT_BYTES } from '../ring.js';

let core, x, eng, handle = null, opfs = false, writeAt = 0, memPages = [], inPtr = 0;
let shard = 0, lastPost = 0, lastLive = 0, t0 = 0, feedMs = 0;

async function openPageFile(dayId) {
  try {
    const root = await navigator.storage.getDirectory();
    const dir = await (await root.getDirectoryHandle('tickmap', { create: true })).getDirectoryHandle(dayId, { create: true });
    const fh = await dir.getFileHandle(`pages_${shard}.bin`, { create: true });
    const h = await fh.createSyncAccessHandle();
    h.truncate(0);
    return h;
  } catch (err) {
    return null;  // no OPFS (private window, old browser): keep pages in memory
  }
}

function drain() {
  const { ptr, len } = core.out('tm_engine_pages', eng);
  if (!len) return;
  const view = core.u8(ptr, len);
  if (handle) { handle.write(view, { at: writeAt }); writeAt += len; } else memPages.push(view.slice());
  x.tm_engine_pages_clear(eng);
}

function feed(bytes) {
  const f0 = performance.now();
  core.u8(inPtr, bytes.length).set(bytes);
  x.tm_engine_feed(eng, inPtr, bytes.length);
  drain();
  feedMs += performance.now() - f0;
  report();
}

function report(force = false) {
  const now = performance.now();
  if (!force && now - lastPost < 200) return;
  lastPost = now;
  const msg = { type: 'progress', shard, seen: x.tm_engine_stat(eng, 0), owned: x.tm_engine_stat(eng, 1), bytes: x.tm_engine_stat(eng, 2), written: writeAt, feedMs };
  const transfer = [];
  if (now - lastLive > 600 || force) {  // per-second message counts, for the live chart
    lastLive = now;
    const { ptr } = core.out('tm_engine_out', eng, 3);
    const bins = core.view(Uint32Array, ptr, 64800 * 5 * 4);
    const live = new Uint32Array(64800);
    for (let i = 0, j = 0; i < 64800; i++, j += 5) live[i] = bins[j] + bins[j + 1] + bins[j + 2] + bins[j + 3] + bins[j + 4];
    msg.live = live;
    transfer.push(live.buffer);
  }
  postMessage(msg, transfer);
}

function finish() {
  x.tm_engine_finish(eng);
  drain();
  if (handle) { handle.flush(); handle.close(); handle = null; }
  const out = (which, Type) => core.copy(Type, 'tm_engine_out', eng, which);
  const typeCounts = new Float64Array(256);
  for (let t = 0; t < 256; t++) typeCounts[t] = x.tm_engine_type_count(eng, t);
  const stats = {};
  ['seen', 'owned', 'bytes', 'firstTs', 'lastTs', 'pages', 'maxLocate', 'liveOrders', 'unknownRefs', 'duplicateAdds', 'clamped', 'rejected']
    .forEach((k, i) => { stats[k] = x.tm_engine_stat(eng, i); });
  const result = {
    type: 'done', shard, stats, typeCounts, feedMs, seconds: (performance.now() - t0) / 1000,
    pageIndex: out(0, Uint8Array), stockInfo: out(1, Uint8Array), stockStats: out(2, Uint8Array),
    bins1s: out(3, Uint32Array), bins100ms: out(4, Uint32Array), bins10ms: out(5, Uint32Array), minutes: out(6, Uint32Array),
    memPages: opfs ? null : memPages,
  };
  const transfer = [result.pageIndex, result.stockInfo, result.stockStats, result.bins1s, result.bins100ms, result.bins10ms, result.minutes, typeCounts]
    .map((a) => a.buffer);
  if (result.memPages) transfer.push(...result.memPages.map((p) => p.buffer));
  x.tm_engine_free(eng);
  postMessage(result, transfer);
}

onmessage = async ({ data }) => {
  if (data.type !== 'start') return;
  shard = data.shard;
  t0 = performance.now();
  try {
    core = await Core.load(data.wasmUrl);
    x = core.x;
    eng = x.tm_engine_new(data.shard, data.shards);
    inPtr = core.alloc(SLOT_BYTES);
    handle = await openPageFile(data.dayId);
    opfs = !!handle;
    postMessage({ type: 'ready', shard, opfs });
    if (data.ring) {
      const rr = new RingReader(data.ring, shard);
      for (;;) {
        const bytes = rr.next();
        if (!bytes) break;
        feed(bytes);
        rr.release();
      }
      if (rr.failed()) throw new Error('reader failed');
      finish();
    } else {
      data.port.onmessage = ({ data: m }) => {
        try {
          if (m.chunk) { feed(m.chunk); data.port.postMessage(0); }
          if (m.done) { if (m.error) throw new Error('reader failed'); finish(); }
        } catch (err) {
          postMessage({ type: 'error', shard, message: String(err.message || err) });
        }
      };
    }
  } catch (err) {
    postMessage({ type: 'error', shard, message: String(err && err.message || err) });
  }
};
