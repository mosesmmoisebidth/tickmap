// Reader worker: turns the dropped file (or the synthetic generator) into a stream of
// decompressed bytes for the shard workers. The file is never loaded whole: it is read in
// slices by file.stream() and inflated by the browser's native DecompressionStream.
import { Core } from '../wasm.js';
import { PortWriter, RingWriter } from '../ring.js';

let writer = null;
let compressed = 0, total = 0, produced = 0, t0 = 0, lastPost = 0;

function progress(force = false) {
  const now = performance.now();
  if (!force && now - lastPost < 150) return;
  lastPost = now;
  postMessage({ type: 'progress', compressed, total, produced, seconds: (now - t0) / 1000, waitMs: writer.waitMs || 0 });
}

async function push(bytes) {
  produced += bytes.length;
  if (writer instanceof RingWriter) writer.push(bytes); else await writer.push(bytes);
  progress();
}

const CAPTURE_MAGIC = [0xa1b2c3d4, 0xd4c3b2a1, 0xa1b23c4d, 0x4d3cb2a1, 0x0a0d0d0a];
const isCapture = (b) => b.length >= 4 && CAPTURE_MAGIC.includes(new DataView(b.buffer, b.byteOffset, 4).getUint32(0, true));

// Network capture: MoldUDP64 packets -> recovered ITCH stream, plus the gap/burst report.
class CaptureReader {
  constructor(core) { this.core = core; this.cap = core.x.tm_pcap_new(); }
  async feed(bytes) {
    const ptr = this.core.scratch('cap-in', bytes);
    const out = this.core.out('tm_pcap_feed', this.cap, ptr, bytes.length);
    if (out.len) { const itch = this.core.u8(out.ptr, out.len).slice(); this.core.x.tm_pcap_clear(this.cap); await push(itch); }
  }
  async finish() {
    const { core, cap } = this;
    const out = core.out('tm_pcap_finish', cap);
    if (out.len) { const itch = core.u8(out.ptr, out.len).slice(); core.x.tm_pcap_clear(cap); await push(itch); }
    const names = ['bytes', 'packets', 'udp', 'mold', 'messages', 'heartbeats', 'endOfSession', 'gaps', 'missing', 'duplicates',
      'duplicateMessages', 'nonIp', 'fragments', 'truncated', 'firstNs', 'lastNs', 'streams', 'linktype', 'pcapng', 'nanos'];
    const stats = {};
    names.forEach((n, i) => { stats[n] = core.x.tm_pcap_stat(cap, i); });
    const g = core.out('tm_pcap_gaps', cap), gd = core.dv(g.ptr, g.len), gaps = [];
    for (let o = 0; o < g.len && gaps.length < 5000; o += 40) {
      gaps.push({ captureNs: Number(gd.getBigUint64(o, true)), itchTs: Number(gd.getBigUint64(o + 8, true)), firstMissing: Number(gd.getBigUint64(o + 16, true)), missing: Number(gd.getBigUint64(o + 24, true)), stream: gd.getUint32(o + 32, true) });
    }
    const bb = core.out('tm_pcap_bursts', cap), bd = core.dv(bb.ptr, bb.len), bursts = [];
    for (let o = 0; o < bb.len; o += 24) {
      bursts.push({ startNs: Number(bd.getBigUint64(o, true)), itchTs: Number(bd.getBigUint64(o + 8, true)), windowNs: bd.getUint32(o + 16, true), messages: bd.getUint32(o + 20, true) });
    }
    return { stats, gaps, bursts };
  }
}

async function readFile(file, wasmUrl) {
  total = file.size;
  const head = new Uint8Array(await file.slice(0, 2).arrayBuffer());
  const gzip = head[0] === 0x1f && head[1] === 0x8b;
  const counter = new TransformStream({
    transform(chunk, ctl) { compressed += chunk.byteLength; ctl.enqueue(chunk); },
  });
  let stream = file.stream().pipeThrough(counter);
  if (gzip) stream = stream.pipeThrough(new DecompressionStream('gzip'));
  const reader = stream.getReader();
  let first = true, capture = null;
  for (;;) {
    const { value, done } = await reader.read();
    if (done) break;
    if (first) {  // a pcap/pcapng file (gzipped or not) switches to capture mode
      first = false;
      if (isCapture(value)) capture = new CaptureReader(await Core.load(wasmUrl));
    }
    if (capture) await capture.feed(value); else await push(value);
  }
  return { gzip, capture: capture ? await capture.finish() : null };
}

async function synthesizeCapture(opts, wasmUrl) {
  const core = await Core.load(wasmUrl);
  const { ptr, len } = core.out('tm_capture_demo', opts.stocks, opts.messages, opts.seed);
  const pcap = core.u8(ptr, len).slice();
  total = pcap.length;
  const capture = new CaptureReader(core);
  for (let o = 0; o < pcap.length; o += 2 << 20) {
    const part = pcap.subarray(o, Math.min(pcap.length, o + (2 << 20)));
    compressed += part.length;
    await capture.feed(part);
  }
  return { gzip: false, capture: await capture.finish() };
}

async function synthesize(opts, wasmUrl) {
  const core = await Core.load(wasmUrl);
  const gen = core.x.tm_gen_new(opts.stocks, opts.messages, opts.seed);
  total = opts.messages * 31;  // rough size estimate for the progress bar
  for (;;) {
    const { ptr, len } = core.out('tm_gen_next', gen, 2 << 20);
    if (!len) break;
    compressed += len;
    await push(core.u8(ptr, len).slice());
  }
  total = compressed;
  return { gzip: false, messages: core.x.tm_gen_messages(gen) };
}

onmessage = async ({ data }) => {
  if (data.type !== 'start') return;
  writer = data.ring ? new RingWriter(data.ring) : new PortWriter(data.ports);
  t0 = performance.now();
  try {
    const info = data.file ? await readFile(data.file, data.wasmUrl)
      : data.synthetic.capture ? await synthesizeCapture(data.synthetic, data.wasmUrl) : await synthesize(data.synthetic, data.wasmUrl);
    if (writer instanceof RingWriter) writer.finish(); else await writer.finish();
    progress(true);
    postMessage({ type: 'done', ...info, compressed, produced, seconds: (performance.now() - t0) / 1000 });
  } catch (err) {
    if (writer instanceof RingWriter) writer.finish(true); else await writer.finish(true);
    postMessage({ type: 'error', message: String(err && err.message || err) });
  }
};
