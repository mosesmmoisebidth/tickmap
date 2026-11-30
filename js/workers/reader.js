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

async function readFile(file) {
  total = file.size;
  const head = new Uint8Array(await file.slice(0, 2).arrayBuffer());
  const gzip = head[0] === 0x1f && head[1] === 0x8b;
  const counter = new TransformStream({
    transform(chunk, ctl) { compressed += chunk.byteLength; ctl.enqueue(chunk); },
  });
  let stream = file.stream().pipeThrough(counter);
  if (gzip) stream = stream.pipeThrough(new DecompressionStream('gzip'));
  const reader = stream.getReader();
  for (;;) {
    const { value, done } = await reader.read();
    if (done) break;
    await push(value);
  }
  return { gzip };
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
    const info = data.file ? await readFile(data.file) : await synthesize(data.synthetic, data.wasmUrl);
    if (writer instanceof RingWriter) writer.finish(); else await writer.finish();
    progress(true);
    postMessage({ type: 'done', ...info, compressed, produced, seconds: (performance.now() - t0) / 1000 });
  } catch (err) {
    if (writer instanceof RingWriter) writer.finish(true); else await writer.finish(true);
    postMessage({ type: 'error', message: String(err && err.message || err) });
  }
};
