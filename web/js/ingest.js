// Ingest orchestration (main thread): one reader worker + N shard workers.
//
//   file ──stream──> reader worker ──DecompressionStream──> shared ring ──> shard 0..N-1
//                                                                         (C++/wasm engine,
//                                                                          pages -> OPFS)
// With cross-origin isolation the ring is SharedArrayBuffer + Atomics; without it the same
// pipeline runs over MessagePorts with credit-based flow control.
import { makeRing } from './ring.js';
import { dayIdFor } from './store.js';

export function shardCount() {
  const cores = navigator.hardwareConcurrency || 4;
  return Math.max(1, Math.min(4, cores - 2));
}

export function runIngest({ file, synthetic, wasmUrl, onProgress }) {
  const shards = shardCount();
  const sab = !!(self.crossOriginIsolated && typeof SharedArrayBuffer === 'function');
  const name = file ? file.name : synthetic.capture ? `Synthetic capture (${synthetic.stocks} stocks, MoldUDP64)` : `Synthetic day (${synthetic.stocks} stocks)`;
  const dayId = file
    ? dayIdFor(file.name, file.size, file.lastModified)
    : `synthetic-${synthetic.capture ? 'cap-' : ''}${synthetic.stocks}-${synthetic.messages}-${synthetic.seed}`;
  const ring = sab ? makeRing(shards) : null;
  const channels = sab ? null : Array.from({ length: shards }, () => new MessageChannel());
  const shardState = Array.from({ length: shards }, () => ({ owned: 0, seen: 0, bytes: 0, written: 0, live: null, done: null, opfs: null }));
  const reader = { compressed: 0, total: file ? file.size : 0, produced: 0, seconds: 0, done: false };
  const workers = [];
  const t0 = performance.now();
  let lastEmit = 0, settled = false;

  return new Promise((resolve, reject) => {
    const fail = (msg) => {
      if (settled) return;
      settled = true;
      workers.forEach((w) => w.terminate());
      reject(new Error(msg));
    };
    const emit = (force) => {
      const now = performance.now();
      if (!force && now - lastEmit < 100) return;
      lastEmit = now;
      let owned = 0, bytes = 0, written = 0;
      for (const s of shardState) { owned += s.owned; bytes = Math.max(bytes, s.bytes); written += s.written; }
      let live = null;
      for (const s of shardState) {
        if (!s.live) continue;
        if (!live) live = new Uint32Array(s.live.length);
        for (let i = 0; i < live.length; i++) live[i] += s.live[i];
      }
      onProgress?.({
        name, shards, sab, seconds: (now - t0) / 1000,
        compressed: reader.compressed, total: reader.total, produced: reader.produced,
        processedBytes: bytes, messages: owned, written, live, readerDone: reader.done,
        opfs: shardState.every((s) => s.opfs !== false),
      });
    };

    let finished = 0;
    for (let s = 0; s < shards; s++) {
      const w = new Worker(new URL('./workers/shard.js', import.meta.url), { type: 'module' });
      workers.push(w);
      w.onmessage = ({ data }) => {
        if (data.type === 'ready') shardState[s].opfs = data.opfs;
        else if (data.type === 'progress') { Object.assign(shardState[s], data); emit(); }
        else if (data.type === 'done') {
          shardState[s].done = data;
          shardState[s].owned = data.stats.owned;
          if (++finished === shards) {
            emit(true);
            settled = true;
            workers.forEach((wk) => wk.terminate());
            resolve({ dayId, name, shards, sab, results: shardState.map((x) => x.done), reader: { ...reader }, seconds: (performance.now() - t0) / 1000, file: file ? { name: file.name, size: file.size, lastModified: file.lastModified } : null, synthetic: synthetic || null });
          }
        } else if (data.type === 'error') fail(`shard ${s}: ${data.message}`);
      };
      w.onerror = (e) => fail(`shard ${s} crashed: ${e.message || 'worker error'}`);
      const msg = { type: 'start', shard: s, shards, dayId, wasmUrl, ring };
      if (channels) { msg.port = channels[s].port2; w.postMessage(msg, [channels[s].port2]); } else w.postMessage(msg);
    }

    const rw = new Worker(new URL('./workers/reader.js', import.meta.url), { type: 'module' });
    workers.push(rw);
    rw.onmessage = ({ data }) => {
      if (data.type === 'progress' || data.type === 'done') {
        Object.assign(reader, data);
        if (data.type === 'done') reader.done = true;
        emit(data.type === 'done');
      } else if (data.type === 'error') fail(`reading the file failed: ${data.message}`);
    };
    rw.onerror = (e) => fail(`reader crashed: ${e.message || 'worker error'}`);
    const rmsg = { type: 'start', ring, file, synthetic, wasmUrl };
    if (channels) { rmsg.ports = channels.map((c) => c.port1); rw.postMessage(rmsg, rmsg.ports); } else rw.postMessage(rmsg);
  });
}
