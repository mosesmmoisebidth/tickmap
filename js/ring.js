// Single-producer, multi-consumer ring of byte slots in SharedArrayBuffer.
//
// The reader worker fills slots with decompressed bytes; every shard worker reads every
// slot (each processes only its own stocks). Control words, all Int32 in shared memory:
//   ctrl[0] slots published   ctrl[1] producer finished   ctrl[2] error
//   ctrl[3] "a slot was released" counter (the producer sleeps on it)
//   ctrl[8 + s] slots consumed by shard s
// A slot is reusable once every shard consumed it. Waiting uses Atomics.wait, which only
// blocks the worker thread it runs on.

export const SLOTS = 8;
export const SLOT_BYTES = 2 << 20;
const PUB = 0, DONE = 1, ERR = 2, FREED = 3, READ0 = 8;

export function makeRing(shards) {
  return {
    shards,
    ctrl: new SharedArrayBuffer(4 * (READ0 + shards)),
    lens: new SharedArrayBuffer(4 * SLOTS),
    data: new SharedArrayBuffer(SLOTS * SLOT_BYTES),
  };
}

export class RingWriter {
  constructor(ring) {
    this.ring = ring;
    this.ctrl = new Int32Array(ring.ctrl);
    this.lens = new Int32Array(ring.lens);
    this.data = new Uint8Array(ring.data);
    this.seq = 0;   // slot being filled
    this.fill = 0;  // bytes in it
    this.waiting = false;
    this.waitMs = 0;
  }
  minConsumed() {
    let m = Infinity;
    for (let s = 0; s < this.ring.shards; s++) m = Math.min(m, Atomics.load(this.ctrl, READ0 + s));
    return m;
  }
  acquire() {  // block until slot `seq` is free
    const t0 = performance.now();
    while (this.seq - this.minConsumed() >= SLOTS) {
      const v = Atomics.load(this.ctrl, FREED);
      if (this.seq - this.minConsumed() < SLOTS) break;
      Atomics.wait(this.ctrl, FREED, v, 100);
    }
    this.waitMs += performance.now() - t0;
  }
  push(bytes) {
    let off = 0;
    while (off < bytes.length) {
      if (this.fill === 0) this.acquire();
      const n = Math.min(bytes.length - off, SLOT_BYTES - this.fill);
      this.data.set(bytes.subarray(off, off + n), (this.seq % SLOTS) * SLOT_BYTES + this.fill);
      this.fill += n;
      off += n;
      if (this.fill === SLOT_BYTES) this.publish();
    }
  }
  publish() {
    if (!this.fill) return;
    Atomics.store(this.lens, this.seq % SLOTS, this.fill);
    this.seq += 1;
    this.fill = 0;
    Atomics.store(this.ctrl, PUB, this.seq);
    Atomics.notify(this.ctrl, PUB);
  }
  finish(error = false) {
    this.publish();
    if (error) Atomics.store(this.ctrl, ERR, 1);
    Atomics.store(this.ctrl, DONE, 1);
    Atomics.notify(this.ctrl, PUB);
  }
}

export class RingReader {
  constructor(ring, shard) {
    this.ctrl = new Int32Array(ring.ctrl);
    this.lens = new Int32Array(ring.lens);
    this.data = new Uint8Array(ring.data);
    this.shard = shard;
    this.seq = 0;
    this.waitMs = 0;
  }
  // Next slot's bytes (a view into shared memory, valid until release()), or null at the end.
  next() {
    const t0 = performance.now();
    for (;;) {
      const pub = Atomics.load(this.ctrl, PUB);
      if (this.seq < pub) break;
      if (Atomics.load(this.ctrl, DONE) && this.seq >= Atomics.load(this.ctrl, PUB)) { this.waitMs += performance.now() - t0; return null; }
      Atomics.wait(this.ctrl, PUB, pub, 100);
    }
    this.waitMs += performance.now() - t0;
    const slot = this.seq % SLOTS;
    return this.data.subarray(slot * SLOT_BYTES, slot * SLOT_BYTES + Atomics.load(this.lens, slot));
  }
  release() {
    this.seq += 1;
    Atomics.store(this.ctrl, READ0 + this.shard, this.seq);
    Atomics.add(this.ctrl, FREED, 1);
    Atomics.notify(this.ctrl, FREED);
  }
  failed() { return Atomics.load(this.ctrl, ERR) === 1; }
}

// Fallback without cross-origin isolation: chunks travel over MessagePorts, one per shard,
// with at most `window` unacknowledged chunks per shard so the reader cannot run away.
export class PortWriter {
  constructor(ports, window = 6) {
    this.ports = ports;
    this.window = window;
    this.inflight = ports.map(() => 0);
    this.waiters = ports.map(() => null);
    this.buf = new Uint8Array(SLOT_BYTES);
    this.fill = 0;
    ports.forEach((p, s) => {
      p.onmessage = () => {
        this.inflight[s] -= 1;
        const w = this.waiters[s];
        if (w) { this.waiters[s] = null; w(); }
      };
    });
  }
  async push(bytes) {
    let off = 0;
    while (off < bytes.length) {
      const n = Math.min(bytes.length - off, SLOT_BYTES - this.fill);
      this.buf.set(bytes.subarray(off, off + n), this.fill);
      this.fill += n;
      off += n;
      if (this.fill === SLOT_BYTES) await this.flush();
    }
  }
  async flush() {
    if (!this.fill) return;
    const chunk = this.buf.slice(0, this.fill);
    this.fill = 0;
    for (let s = 0; s < this.ports.length; s++) {
      while (this.inflight[s] >= this.window) await new Promise((r) => { this.waiters[s] = r; });
      this.inflight[s] += 1;
      const copy = s === this.ports.length - 1 ? chunk : chunk.slice();
      this.ports[s].postMessage({ chunk: copy }, [copy.buffer]);
    }
  }
  async finish(error = false) {
    await this.flush();
    for (const p of this.ports) p.postMessage({ done: true, error });
  }
}
