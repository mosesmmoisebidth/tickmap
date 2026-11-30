// WebGPU renderer for the selected stock's lane: every best bid/offer step and every order
// event of the day lives in GPU buffers, uploaded once per stock. Zooming and panning only
// rewrite a 64-byte uniform.
//
// Nanosecond timestamps (up to 7.2e13) do not fit a 32-bit float, so each is split into
// hi = f32(t) and lo = f32(t - hi) ("double-single"). The vertex shader subtracts the view
// origin from hi and lo separately, keeping nanosecond precision at any zoom.

const WGSL = /* wgsl */ `
struct U {
  t0hi: f32, t0lo: f32, invSpan: f32, thick: f32,
  pLo: f32, invRange: f32, pxW: f32, pxH: f32,
  rect: vec4f,        // lane in NDC: x0, y0 (bottom), x1, y1 (top)
  pointPx: f32, eventAlpha: f32, _a: f32, _b: f32,
};
@group(0) @binding(0) var<uniform> u: U;

struct VOut { @builtin(position) pos: vec4f, @location(0) color: vec4f, @location(1) local: vec2f };

fn tx(hi: f32, lo: f32) -> f32 { return ((hi - u.t0hi) + (lo - u.t0lo)) * u.invSpan; }
fn py(p: f32) -> f32 { return (p - u.pLo) * u.invRange; }
fn ndc(p: vec2f) -> vec4f { return vec4f(mix(u.rect.x, u.rect.z, p.x), mix(u.rect.y, u.rect.w, p.y), 0.0, 1.0); }
fn corner(v: u32) -> vec2f {  // two triangles: (0,0) (1,0) (0,1) (0,1) (1,0) (1,1)
  var c = array<vec2f, 6>(vec2f(0, 0), vec2f(1, 0), vec2f(0, 1), vec2f(0, 1), vec2f(1, 0), vec2f(1, 1));
  return c[v % 6u];
}

const BID = vec4f(0.176, 0.831, 0.749, 1.0);
const ASK = vec4f(0.984, 0.443, 0.522, 1.0);

// One instance per BBO change: 4 quads = bid and ask horizontals, then the vertical risers
// into the next change. a = (t hi, t lo, next t hi, next t lo), b = (bid, ask, next bid, next ask)
@vertex fn vs_steps(@builtin(vertex_index) vi: u32, @location(0) a: vec4f, @location(1) b: vec4f) -> VOut {
  let q = vi / 6u;
  let c = corner(vi);
  let x0 = tx(a.x, a.y);
  let x1 = tx(a.z, a.w);
  var lo = vec2f(0.0); var hi = vec2f(0.0); var col = BID;
  var p = 0.0; var pn = 0.0;
  if (q == 0u || q == 2u) { p = b.x; pn = b.z; } else { p = b.y; pn = b.w; col = ASK; }
  let y = py(p);
  if (q < 2u) {           // horizontal at this price from x0 to x1
    lo = vec2f(x0, y - u.thick * u.pxH * 0.5);
    hi = vec2f(x1, y + u.thick * u.pxH * 0.5);
  } else {                // riser at x1 from p to the next price
    let yn = py(pn);
    lo = vec2f(x1 - u.thick * u.pxW * 0.5, min(y, yn));
    hi = vec2f(x1 + u.thick * u.pxW * 0.5, max(y, yn));
    if (pn == 0.0) { lo = hi; }
  }
  if (p == 0.0) { hi = lo; }  // empty side: collapse
  var o: VOut;
  o.pos = ndc(mix(lo, hi, c));
  o.color = col;
  o.local = c;
  return o;
}

// One instance per message with a price: (t hi, t lo, price, kind byte).
@vertex fn vs_points(@builtin(vertex_index) vi: u32, @location(0) a: vec4f) -> VOut {
  let c = corner(vi);
  let k = u32(a.w) & 31u;
  let sell = (u32(a.w) >> 5u) & 1u;
  var col = vec4f(0.22, 0.74, 0.97, u.eventAlpha);           // add
  var size = u.pointPx;
  if (k == 0u && sell == 1u) { col = vec4f(0.98, 0.44, 0.52, u.eventAlpha); }
  if (k == 3u || k == 4u) { col = vec4f(0.58, 0.64, 0.72, u.eventAlpha * 0.7); }  // cancel, delete
  if (k == 5u) { col = vec4f(0.65, 0.55, 0.98, u.eventAlpha); }                   // replace
  if (k == 1u || k == 2u || k == 6u || k == 7u) { col = vec4f(0.98, 0.75, 0.14, 0.95); size = u.pointPx * 2.2; }  // trades
  let center = vec2f(tx(a.x, a.y), py(a.z));
  let off = (c - vec2f(0.5)) * vec2f(size * u.pxW, size * u.pxH);
  var o: VOut;
  o.pos = ndc(center + off);
  o.color = col;
  o.local = c;
  return o;
}

@fragment fn fs_flat(i: VOut) -> @location(0) vec4f { return vec4f(i.color.rgb * i.color.a, i.color.a); }
@fragment fn fs_round(i: VOut) -> @location(0) vec4f {
  let d = length(i.local - vec2f(0.5));
  let a = i.color.a * clamp((0.5 - d) * 6.0, 0.0, 1.0);
  return vec4f(i.color.rgb * a, a);
}
`;

const split = (t, out, o) => { const hi = Math.fround(t); out[o] = hi; out[o + 1] = Math.fround(t - hi); };

export class GpuLane {
  static async create(canvas, onFail) {
    if (!navigator.gpu) return null;
    try {
      const adapter = await navigator.gpu.requestAdapter({ powerPreference: 'high-performance' });
      if (!adapter) return null;
      const device = await adapter.requestDevice({ requiredLimits: { maxBufferSize: Math.min(adapter.limits.maxBufferSize, 1 << 30) } });
      const lane = new GpuLane(canvas, device, onFail, adapter);
      await lane.check();
      return lane.failed ? null : lane;
    } catch (err) {
      console.warn('TickMap: WebGPU unavailable, using Canvas', err);
      return null;
    }
  }

  constructor(canvas, device, onFail, adapter) {
    this.canvas = canvas;
    this.device = device;
    this.onFail = onFail;
    this.info = adapter.info ? `${adapter.info.vendor || ''} ${adapter.info.architecture || ''}`.trim() : '';
    this.failed = false;
    device.addEventListener('uncapturederror', (e) => this.fail(e.error && e.error.message));
    device.lost.then((i) => this.fail(`device lost: ${i.message}`));
    this.ctx = canvas.getContext('webgpu');
    this.format = navigator.gpu.getPreferredCanvasFormat();
    this.ctx.configure({ device, format: this.format, alphaMode: 'premultiplied' });
    const module = device.createShaderModule({ code: WGSL });
    this.module = module;
    this.ubo = device.createBuffer({ size: 64, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST });
    const layout = device.createBindGroupLayout({ entries: [{ binding: 0, visibility: GPUShaderStage.VERTEX, buffer: {} }] });
    this.bind = device.createBindGroup({ layout, entries: [{ binding: 0, resource: { buffer: this.ubo } }] });
    const pl = device.createPipelineLayout({ bindGroupLayouts: [layout] });
    const blend = { color: { srcFactor: 'one', dstFactor: 'one-minus-src-alpha' }, alpha: { srcFactor: 'one', dstFactor: 'one-minus-src-alpha' } };
    const target = [{ format: this.format, blend }];
    this.steps = device.createRenderPipeline({
      layout: pl,
      vertex: { module, entryPoint: 'vs_steps', buffers: [{ arrayStride: 32, stepMode: 'instance', attributes: [{ shaderLocation: 0, offset: 0, format: 'float32x4' }, { shaderLocation: 1, offset: 16, format: 'float32x4' }] }] },
      fragment: { module, entryPoint: 'fs_flat', targets: target },
      primitive: { topology: 'triangle-list' },
    });
    this.points = device.createRenderPipeline({
      layout: pl,
      vertex: { module, entryPoint: 'vs_points', buffers: [{ arrayStride: 16, stepMode: 'instance', attributes: [{ shaderLocation: 0, offset: 0, format: 'float32x4' }] }] },
      fragment: { module, entryPoint: 'fs_round', targets: target },
      primitive: { topology: 'triangle-list' },
    });
    this.nSteps = 0;
    this.nPoints = 0;
  }

  async check() {
    const info = await this.module.getCompilationInfo();
    const errors = info.messages.filter((m) => m.type === 'error');
    if (errors.length) this.fail(errors.map((m) => m.message).join('; '));
  }

  fail(msg) {
    if (this.failed) return;
    this.failed = true;
    console.warn('TickMap: WebGPU error, falling back to Canvas:', msg);
    this.onFail?.(msg);
  }

  // data: arrays from the replay (record ts/kind/price, bbo change records/prices).
  setStock(d) {
    if (this.failed) return;
    this.stepBuf?.destroy();
    this.pointBuf?.destroy();
    const nb = d.bboTs.length;
    const end = d.ts.length ? d.ts[d.ts.length - 1] + 1 : 0;
    const steps = new Float32Array(Math.max(1, nb) * 8);
    for (let i = 0; i < nb; i++) {
      const o = i * 8;
      split(d.bboTs[i], steps, o);
      split(i + 1 < nb ? d.bboTs[i + 1] : end, steps, o + 2);
      steps[o + 4] = d.bidPx[i]; steps[o + 5] = d.askPx[i];
      steps[o + 6] = i + 1 < nb ? d.bidPx[i + 1] : d.bidPx[i]; steps[o + 7] = i + 1 < nb ? d.askPx[i + 1] : d.askPx[i];
    }
    let np = 0;
    for (let i = 0; i < d.ts.length; i++) if (d.price[i]) np++;
    const pts = new Float32Array(Math.max(1, np) * 4);
    for (let i = 0, j = 0; i < d.ts.length; i++) {
      if (!d.price[i]) continue;
      split(d.ts[i], pts, j);
      pts[j + 2] = d.price[i];
      pts[j + 3] = d.kind[i];
      j += 4;
    }
    this.stepBuf = this.upload(steps);
    this.pointBuf = this.upload(pts);
    this.nSteps = nb;
    this.nPoints = np;
    this.bboTs = d.bboTs;
    this.pointTs = new Float64Array(np);
    for (let i = 0, j = 0; i < d.ts.length; i++) if (d.price[i]) this.pointTs[j++] = d.ts[i];
  }

  upload(arr) {
    const buf = this.device.createBuffer({ size: Math.max(16, arr.byteLength), usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST });
    this.device.queue.writeBuffer(buf, 0, arr);
    return buf;
  }

  render({ view, range, rect, size, dpr }) {
    if (this.failed) return;
    const [W, H] = size;
    const [t0, t1] = view;
    const [plo, phi] = range || [0, 1];
    const u = new Float32Array(16);
    const hi = Math.fround(t0);
    u[0] = hi; u[1] = Math.fround(t0 - hi); u[2] = 1 / (t1 - t0); u[3] = 1.6;
    u[4] = plo; u[5] = 1 / (phi - plo); u[6] = 1 / (rect.x1 - rect.x0); u[7] = 1 / (rect.y1 - rect.y0);
    u[8] = (rect.x0 / W) * 2 - 1; u[9] = 1 - (rect.y1 / H) * 2; u[10] = (rect.x1 / W) * 2 - 1; u[11] = 1 - (rect.y0 / H) * 2;
    // visible instance window (binary search on time) keeps the vertex work proportional to the view
    const span = (a, v) => { let lo = 0, hi2 = a.length; while (lo < hi2) { const m = (lo + hi2) >> 1; if (a[m] < v) lo = m + 1; else hi2 = m; } return lo; };
    const s0 = Math.max(0, span(this.bboTs || [], t0) - 1), s1 = Math.min(this.nSteps, span(this.bboTs || [], t1) + 1);
    const p0 = span(this.pointTs || [], t0), p1 = span(this.pointTs || [], t1);
    const density = (p1 - p0) / Math.max(1, rect.x1 - rect.x0);
    u[12] = density > 50 ? 2.2 : density > 5 ? 3.2 : 5;         // point size in px
    u[13] = density > 200 ? 0.12 : density > 20 ? 0.25 : 0.6;    // event alpha
    this.device.queue.writeBuffer(this.ubo, 0, u);
    const enc = this.device.createCommandEncoder();
    const pass = enc.beginRenderPass({ colorAttachments: [{ view: this.ctx.getCurrentTexture().createView(), loadOp: 'clear', storeOp: 'store', clearValue: { r: 0, g: 0, b: 0, a: 0 } }] });
    if (this.nSteps) {
      const cw = this.canvas.width, ch = this.canvas.height;
      const sx = Math.max(0, Math.min(cw, Math.floor(rect.x0 * dpr))), sy = Math.max(0, Math.min(ch, Math.floor(rect.y0 * dpr)));
      const sw = Math.max(0, Math.min(cw - sx, Math.ceil((rect.x1 - rect.x0) * dpr))), sh = Math.max(0, Math.min(ch - sy, Math.ceil((rect.y1 - rect.y0) * dpr)));
      pass.setScissorRect(sx, sy, sw, sh);
      pass.setBindGroup(0, this.bind);
      if (p1 > p0) { pass.setPipeline(this.points); pass.setVertexBuffer(0, this.pointBuf); pass.draw(6, p1 - p0, 0, p0); }
      if (s1 > s0) { pass.setPipeline(this.steps); pass.setVertexBuffer(0, this.stepBuf); pass.draw(24, s1 - s0, 0, s0); }
    }
    pass.end();
    this.device.queue.submit([enc.finish()]);
    this.lastDrawn = (s1 - s0) + (p1 - p0);
  }

  clear() {
    if (this.failed) return;
    const enc = this.device.createCommandEncoder();
    enc.beginRenderPass({ colorAttachments: [{ view: this.ctx.getCurrentTexture().createView(), loadOp: 'clear', storeOp: 'store', clearValue: { r: 0, g: 0, b: 0, a: 0 } }] }).end();
    this.device.queue.submit([enc.finish()]);
  }
}
