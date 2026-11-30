// Stress test of web/js/ring.js (the SharedArrayBuffer ring between the reader and the shard
// workers) with real threads: one producer, N consumers, odd chunk sizes, slow consumers.
// Every consumer must see exactly the bytes the producer wrote, in order.
//   node tests/ring_test.mjs
import { isMainThread, parentPort, Worker, workerData } from 'node:worker_threads';
import { makeRing, RingReader, RingWriter } from '../web/js/ring.js';

const TOTAL = 96 << 20;  // 96 MB through an 8 x 2 MB ring
const fnv = (h, bytes) => { for (let i = 0; i < bytes.length; i++) { h ^= bytes[i]; h = Math.imul(h, 16777619) >>> 0; } return h; };

if (isMainThread) {
  const shards = 3;
  const ring = makeRing(shards);
  const t0 = performance.now();
  const results = Promise.all(Array.from({ length: shards }, (_, s) => new Promise((resolve, reject) => {
    const w = new Worker(new URL(import.meta.url), { workerData: { role: 'consumer', ring, shard: s } });
    w.on('message', resolve);
    w.on('error', reject);
  })));
  const producer = new Worker(new URL(import.meta.url), { workerData: { role: 'producer', ring } });
  const produced = await new Promise((resolve, reject) => { producer.on('message', resolve); producer.on('error', reject); });
  const got = await results;
  const ok = got.every((g) => g.hash === produced.hash && g.bytes === produced.bytes);
  console.log(`producer: ${produced.bytes} bytes, hash ${produced.hash.toString(16)}`);
  got.forEach((g, s) => console.log(`consumer ${s}: ${g.bytes} bytes, hash ${g.hash.toString(16)}, ${g.slots} slots`));
  console.log(ok ? `ring test passed (${((performance.now() - t0) / 1000).toFixed(2)} s)` : 'RING TEST FAILED');
  process.exit(ok ? 0 : 1);
} else if (workerData.role === 'producer') {
  const w = new RingWriter(workerData.ring);
  let seed = 12345, hash = 2166136261, sent = 0;
  while (sent < TOTAL) {
    const n = Math.min(TOTAL - sent, 1 + (seed % 700000));  // odd sizes, crossing slot boundaries
    const chunk = new Uint8Array(n);
    for (let i = 0; i < n; i++) { seed = (Math.imul(seed, 1103515245) + 12345) >>> 0; chunk[i] = seed >>> 24; }
    hash = fnv(hash, chunk);
    w.push(chunk);
    sent += n;
  }
  w.finish();
  parentPort.postMessage({ bytes: sent, hash });
} else {
  const r = new RingReader(workerData.ring, workerData.shard);
  let hash = 2166136261, bytes = 0, slots = 0;
  for (;;) {
    const b = r.next();
    if (!b) break;
    hash = fnv(hash, b);
    bytes += b.length;
    slots++;
    if (workerData.shard === 1 && slots % 5 === 0) Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 20);  // a slow shard
    r.release();
  }
  parentPort.postMessage({ hash, bytes, slots });
}
