// The map: lanes over one shared time axis that zooms from the whole day to nanoseconds.
//   axis      adaptive ticks (hours .. nanoseconds)
//   activity  messages/second per pixel, stacked by category (pyramid tiles, exact window
//             tiles from the query worker once pixels are narrower than 10 ms)
//   heatmap   the busiest stocks, one row each
//   stock     the selected stock: best bid/ask steps, trades, order events (WebGPU when
//             available: every point of the day is on the GPU; Canvas otherwise)
// Lanes are drawn on `base` only when the view changes; the crosshair, cursor and tooltip
// live on `overlay`, so hovering never re-renders the data.
import { CATS, HEAT_ROWS } from './day.js';
import { digitsFor, fmtCompact, fmtPrice, fmtSpan, fmtTime, NS } from './format.js';

export const COLORS = {
  bg: '#0b0e14', grid: 'rgba(148,163,184,0.07)', gridStrong: 'rgba(148,163,184,0.16)', text: '#94a3b8', textDim: '#5b6578',
  textBright: '#e2e8f0', cursor: '#fbbf24', cats: ['#38bdf8', '#64748b', '#a78bfa', '#f59e0b', '#334155'],
  bid: '#2dd4bf', ask: '#fb7185', trade: '#fbbf24', add: 'rgba(56,189,248,0.35)', cancel: 'rgba(148,163,184,0.25)',
};
const GUTTER_L = 76, GUTTER_R = 70, AXIS_H = 28, ACT_H = 112, HEAT_TITLE = 20, ROW_H = 9;
const MIN_SPAN = 50, TRADE_KINDS = new Set([1, 2, 6, 7]);

export class MapView {
  constructor(root, { onCursor, onSelectStock, onTileRequest, onHover }) {
    this.root = root;
    this.base = root.querySelector('canvas.base');
    this.gpuCanvas = root.querySelector('canvas.gpu');
    this.overlay = root.querySelector('canvas.overlay');
    this.cb = { onCursor, onSelectStock, onTileRequest, onHover };
    this.day = null;
    this.stock = null;    // {locate, symbol, data}
    this.cursor = null;   // ns
    this.view = [0, 1];
    this.tile = null;     // exact window tile {t0, t1, nbins, cats, rows}
    this.gpu = null;
    this.hover = null;
    this.dirty = true;
    this.frameMs = 0;
    this.resize();
    new ResizeObserver(() => { this.resize(); this.invalidate(); }).observe(root);
    this.bindInput();
    const loop = () => { this.frame(); requestAnimationFrame(loop); };
    requestAnimationFrame(loop);
  }

  setGpu(gpu) { this.gpu = gpu; this.invalidate(); }

  setDay(day) {
    this.day = day;
    this.view = [...day.range];
    this.tile = null;
    this.stock = null;
    this.invalidate();
  }

  setStock(stock) {
    this.stock = stock;
    if (stock && this.gpu) this.gpu.setStock(stock.data);
    this.invalidate();
  }

  setCursor(ns, { center = false } = {}) {
    this.cursor = ns;
    if (center && ns != null) {
      const [a, b] = this.view, span = b - a;
      if (ns < a + span * 0.1 || ns > b - span * 0.1) this.setView(ns - span / 2, ns + span / 2);
    }
    this.overlayDirty = true;
  }

  setView(t0, t1) {
    const [r0, r1] = this.day.range;
    let span = Math.max(MIN_SPAN, Math.min(r1 - r0, t1 - t0));
    let a = t0 + (t1 - t0 - span) / 2;
    a = Math.max(r0, Math.min(r1 - span, a));
    this.view = [a, a + span];
    this.invalidate();
  }
  zoomTo(t, span) { this.setView(t - span / 2, t + span / 2); }
  invalidate() { this.dirty = true; this.overlayDirty = true; }

  resize() {
    const dpr = window.devicePixelRatio || 1;
    const r = this.root.getBoundingClientRect();
    this.w = Math.max(320, Math.floor(r.width));
    this.h = Math.max(300, Math.floor(r.height));
    this.dpr = dpr;
    for (const c of [this.base, this.gpuCanvas, this.overlay]) {
      if (!c) continue;
      c.width = Math.floor(this.w * dpr);
      c.height = Math.floor(this.h * dpr);
      c.style.width = `${this.w}px`;
      c.style.height = `${this.h}px`;
    }
    this.layout();
  }

  layout() {
    const plotW = this.w - GUTTER_L - GUTTER_R;
    const heatTop = AXIS_H + ACT_H + 10;
    const heatH = HEAT_TITLE + HEAT_ROWS * ROW_H;
    const stockTop = heatTop + heatH + 10;
    this.L = {
      x0: GUTTER_L, x1: GUTTER_L + plotW, plotW,
      axis: [0, AXIS_H], act: [AXIS_H + 4, AXIS_H + ACT_H], heat: [heatTop + HEAT_TITLE, heatTop + heatH], heatTitle: heatTop,
      stock: [stockTop + 18, this.h - 8], stockTitle: stockTop,
    };
  }

  // ---------------------------------------------------------------- coordinates
  xOf(t) { const [a, b] = this.view; return this.L.x0 + ((t - a) / (b - a)) * this.L.plotW; }
  tOf(x) { const [a, b] = this.view; return a + ((x - this.L.x0) / this.L.plotW) * (b - a); }

  // ---------------------------------------------------------------- input
  bindInput() {
    const el = this.overlay;
    let drag = null;
    el.addEventListener('wheel', (e) => {
      if (!this.day) return;
      e.preventDefault();
      const rect = el.getBoundingClientRect();
      const x = e.clientX - rect.left;
      const t = this.tOf(Math.max(this.L.x0, Math.min(this.L.x1, x)));
      if (e.shiftKey || Math.abs(e.deltaX) > Math.abs(e.deltaY)) {  // horizontal pan
        const d = (e.deltaX || e.deltaY) / this.L.plotW * (this.view[1] - this.view[0]);
        this.setView(this.view[0] + d, this.view[1] + d);
        return;
      }
      const k = Math.exp(Math.max(-1, Math.min(1, e.deltaY * (e.deltaMode ? 0.05 : 0.0018))));
      const [a, b] = this.view;
      const span = Math.max(MIN_SPAN, (b - a) * k);
      const f = (t - a) / (b - a);
      this.setView(t - f * span, t - f * span + span);
    }, { passive: false });
    el.addEventListener('pointerdown', (e) => {
      if (!this.day) return;
      el.setPointerCapture(e.pointerId);
      drag = { x: e.clientX, view: [...this.view], moved: false };
    });
    el.addEventListener('pointermove', (e) => {
      const rect = el.getBoundingClientRect();
      this.hover = { x: e.clientX - rect.left, y: e.clientY - rect.top };
      this.overlayDirty = true;
      if (drag) {
        const dx = e.clientX - drag.x;
        if (Math.abs(dx) > 3) drag.moved = true;
        if (drag.moved) {
          const d = (-dx / this.L.plotW) * (drag.view[1] - drag.view[0]);
          this.setView(drag.view[0] + d, drag.view[1] + d);
        }
      }
    });
    el.addEventListener('pointerleave', () => { this.hover = null; this.overlayDirty = true; });
    el.addEventListener('pointerup', (e) => {
      if (drag && !drag.moved && this.day) this.click(e.clientX - el.getBoundingClientRect().left, e.clientY - el.getBoundingClientRect().top);
      drag = null;
    });
    el.addEventListener('dblclick', (e) => {
      if (!this.day) return;
      const t = this.tOf(e.clientX - el.getBoundingClientRect().left);
      this.zoomTo(t, (this.view[1] - this.view[0]) / 4);
    });
  }

  click(x, y) {
    if (x < this.L.x0 || x > this.L.x1) return;
    const t = this.tOf(x);
    const [h0, h1] = this.L.heat;
    if (y >= h0 && y < h1) {
      const row = Math.floor((y - h0) / ROW_H);
      const loc = this.day.heatLoc[row];
      if (loc != null) this.cb.onSelectStock?.(loc, t);
      return;
    }
    this.cb.onCursor?.(t);
  }

  // ---------------------------------------------------------------- rendering
  frame() {
    if (!this.day) return;
    if (this.dirty) {
      const t0 = performance.now();
      this.dirty = false;
      this.drawBase();
      if (this.gpu && this.stock) this.gpu.render(this.gpuParams());
      this.frameMs = performance.now() - t0;
    }
    if (this.overlayDirty) { this.overlayDirty = false; this.drawOverlay(); }
  }

  gpuParams() {
    const [s0, s1] = this.L.stock;
    return { view: this.view, range: this.priceRange, rect: { x0: this.L.x0, x1: this.L.x1, y0: s0, y1: s1 }, size: [this.w, this.h], dpr: this.dpr };
  }

  drawBase() {
    const g = this.base.getContext('2d');
    g.setTransform(this.dpr, 0, 0, this.dpr, 0, 0);
    g.fillStyle = COLORS.bg;
    g.fillRect(0, 0, this.w, this.h);
    const [a, b] = this.view;
    const span = b - a;
    const W = Math.max(1, Math.floor(this.L.plotW));
    this.drawGrid(g);
    this.drawActivity(g, W);
    this.drawHeat(g, W);
    this.drawStock(g, W);
    // lane titles
    g.font = '600 11px Inter, system-ui, sans-serif';
    g.fillStyle = COLORS.text;
    g.textAlign = 'left';
    g.fillText(this.lastCols && this.lastCols.counts ? 'MESSAGES' : 'MESSAGES / S', 12, this.L.act[0] + 12);
    g.fillText(`BUSIEST ${this.day.heatLoc.length}`, 12, this.L.heatTitle + 13);
    g.fillStyle = COLORS.textDim;
    g.font = '11px Inter, system-ui, sans-serif';
    const c = this.lastCols;
    g.fillText(c ? (c.exact ? 'exact' : c.deep ? 'loading exact tile…' : `${fmtSpan(c.binNs)} tiles`) : '', 12, this.L.act[0] + 27);
    g.textAlign = 'left';
    g.fillText(c && c.exact ? 'exact' : '1-min tiles', this.L.x1 + 6, this.L.heat[0] + 8);
  }

  ticks() {
    const [a, b] = this.view, span = b - a;
    const steps = [1, 2, 5, 10, 20, 50, 100, 200, 500, 1e3, 2e3, 5e3, 1e4, 2e4, 5e4, 1e5, 2e5, 5e5, 1e6, 2e6, 5e6, 1e7, 2e7, 5e7, 1e8, 2e8, 5e8,
      1e9, 2e9, 5e9, 1e10, 1.5e10, 3e10, 6e10, 1.2e11, 3e11, 6e11, 9e11, 1.8e12, 3.6e12, 7.2e12];
    const target = span / (this.L.plotW / 110);
    const step = steps.find((s) => s >= target) || 7.2e12;
    const out = [];
    for (let t = Math.ceil(a / step) * step; t <= b; t += step) out.push(t);
    return { out, step };
  }

  drawGrid(g) {
    const { out, step } = this.ticks();
    const digits = step >= 1e9 ? 0 : step >= 1e6 ? 3 : step >= 1e3 ? 6 : 9;
    g.font = '11px "JetBrains Mono", ui-monospace, SFMono-Regular, Menlo, Consolas, monospace';
    g.textAlign = 'center';
    const deep = step < 1e9;
    const [a, b] = this.view;
    let cornerW = 0;
    if (deep) {  // tick labels drop hh:mm:, the corner carries the full time
      g.textAlign = 'left';
      g.fillStyle = COLORS.textBright;
      const corner = fmtTime(a, 0);
      g.fillText(corner, 8, 18);
      cornerW = 8 + g.measureText(corner).width + 10;
    }
    const spanLabel = `span ${fmtSpan(b - a)}`;
    const spanW = g.measureText(spanLabel).width + 18;
    g.textAlign = 'center';
    for (const t of out) {
      const x = Math.round(this.xOf(t)) + 0.5;
      const strong = t % (step * 5) === 0;
      g.strokeStyle = strong ? COLORS.gridStrong : COLORS.grid;
      g.beginPath(); g.moveTo(x, AXIS_H); g.lineTo(x, this.h); g.stroke();
      let label = fmtTime(t, digits);
      if (deep) label = label.slice(6);
      const half = g.measureText(label).width / 2;
      if (x - half < cornerW || x + half > this.w - spanW) continue;
      g.fillStyle = COLORS.text;
      g.fillText(label, x, 18);
    }
    g.textAlign = 'right';
    g.fillStyle = COLORS.textDim;
    g.fillText(spanLabel, this.w - 8, 18);
    g.strokeStyle = COLORS.gridStrong;
    g.beginPath(); g.moveTo(0, AXIS_H + 0.5); g.lineTo(this.w, AXIS_H + 0.5); g.stroke();
  }

  drawActivity(g, W) {
    const [a, b] = this.view;
    const cols = this.day.columns(a, b, W);
    // Exact window tile from the query worker when zoomed in to 2 minutes or less, or
    // whenever pixels are narrower than the finest pyramid level (10 ms).
    const t = this.tile;
    const have = !!(t && t.t0 === a && t.t1 === b && t.nbins === W);
    cols.exact = have;
    if (!have && (b - a <= 120e9 || cols.deep)) this.cb.onTileRequest?.(a, b, W);
    // Below 1 ms per pixel a rate is misleading (one message in 1 µs reads "1M/s"): count instead.
    cols.counts = have && (b - a) / W < 1e6;
    if (have) {
      const div = cols.counts ? 1 : (b - a) / W / 1e9;
      for (let c = 0; c < W; c++) {
        let sum = 0;
        for (let k = 0; k < CATS; k++) { cols.cats[c * CATS + k] = t.cats[c * CATS + k] / div; sum += t.cats[c * CATS + k]; }
        cols.total[c] = sum / div;
      }
    }
    this.lastCols = cols;
    let max = 1;
    for (let c = 0; c < W; c++) if (cols.total[c] > max) max = cols.total[c];
    // nice round axis top
    const mag = 10 ** Math.floor(Math.log10(max));
    max = Math.ceil(max / mag) * mag;
    this.actMax = max;
    const [y0, y1] = this.L.act, H = y1 - y0;
    for (let c = 0; c < W; c++) {
      let y = y1;
      for (let k = 0; k < CATS; k++) {
        const v = cols.cats[c * CATS + k];
        if (!v) continue;
        const h = (v / max) * H;
        g.fillStyle = COLORS.cats[k];
        g.fillRect(this.L.x0 + c, y - h, 1, h);
        y -= h;
      }
    }
    g.fillStyle = COLORS.textDim;
    g.font = '10px "JetBrains Mono", ui-monospace, monospace';
    g.textAlign = 'right';
    g.fillText(cols.counts ? `${fmtCompact(max)} / ${fmtSpan((b - a) / W)}` : fmtCompact(max), this.w - 8, y0 + 10);
    g.fillText('0', this.w - 8, y1);
    g.strokeStyle = COLORS.grid;
    g.beginPath(); g.moveTo(this.L.x0, y1 + 0.5); g.lineTo(this.L.x1, y1 + 0.5); g.stroke();
  }

  drawHeat(g, W) {
    const [a, b] = this.view;
    const rows = this.day.heatLoc.length;
    const exact = this.tile && this.tile.rows && this.tile.t0 === a && this.tile.t1 === b && this.tile.nbins === W;
    const data = exact ? this.tile.rows : this.day.heatColumns(a, b, W);
    const scaleS = exact ? (b - a) / W / 1e9 : 1;
    const img = new ImageData(W, rows);
    for (let r = 0; r < rows; r++) {
      let mx = 0;
      for (let c = 0; c < W; c++) mx = Math.max(mx, data[r * W + c]);
      const lm = Math.log1p(mx / scaleS);
      for (let c = 0; c < W; c++) {
        const v = lm ? Math.log1p(data[r * W + c] / scaleS) / lm : 0;
        const [R, G, B] = heatColor(v);
        const o = (r * W + c) * 4;
        img.data[o] = R; img.data[o + 1] = G; img.data[o + 2] = B; img.data[o + 3] = 255;
      }
    }
    this.heatCanvas ??= document.createElement('canvas');
    this.heatCanvas.width = W;
    this.heatCanvas.height = rows;
    this.heatCanvas.getContext('2d').putImageData(img, 0, 0);
    g.imageSmoothingEnabled = false;
    g.drawImage(this.heatCanvas, this.L.x0, this.L.heat[0], W, rows * ROW_H);
    g.font = '10px "JetBrains Mono", ui-monospace, monospace';
    g.textAlign = 'right';
    for (let r = 0; r < rows; r++) {
      const loc = this.day.heatLoc[r];
      const s = this.day.byLocate.get(loc);
      const sel = this.stock && this.stock.locate === loc;
      g.fillStyle = sel ? COLORS.cursor : COLORS.text;
      g.fillText(s ? s.symbol : loc, this.L.x0 - 8, this.L.heat[0] + r * ROW_H + 8);
    }
  }

  drawStock(g, W) {
    const [y0, y1] = this.L.stock;
    g.font = '600 11px Inter, system-ui, sans-serif';
    g.textAlign = 'left';
    g.fillStyle = COLORS.text;
    if (!this.stock) {
      g.fillText('SELECTED STOCK', 12, this.L.stockTitle + 13);
      g.fillStyle = COLORS.textDim;
      g.font = '13px Inter, system-ui, sans-serif';
      g.textAlign = 'center';
      g.fillText('Pick a stock from the list or click a heatmap row to see its book through the day', this.L.x0 + this.L.plotW / 2, (y0 + y1) / 2);
      return;
    }
    const d = this.stock.data, [a, b] = this.view;
    g.fillText(this.stock.symbol, 12, this.L.stockTitle + 13);
    // visible BBO range -> price axis
    const i0 = Math.max(0, upper(d.bboTs, a) - 1), i1 = Math.min(d.bboTs.length, upper(d.bboTs, b) + 1);
    let lo = Infinity, hi = 0;
    for (let i = i0; i < i1; i++) {
      const bp = d.bidPx[i], ap = d.askPx[i];
      if (bp) { lo = Math.min(lo, bp); hi = Math.max(hi, bp); }
      if (ap) { lo = Math.min(lo, ap); hi = Math.max(hi, ap); }
      if (i - i0 > 400000) break;  // enough for the axis when zoomed far out
    }
    if (!Number.isFinite(lo)) { lo = d.minPx || 1; hi = d.maxPx || 2; }
    const pad = Math.max((hi - lo) * 0.12, 100);
    lo -= pad; hi += pad;
    this.priceRange = [lo, hi];
    const yOf = (p) => y1 - ((p - lo) / (hi - lo)) * (y1 - y0);
    // price ticks
    g.font = '10px "JetBrains Mono", ui-monospace, monospace';
    g.textAlign = 'left';
    const pstep = Math.max(lo >= 1e4 ? 100 : 1, niceStep((hi - lo) / 6));
    for (let p = Math.ceil(lo / pstep) * pstep; p <= hi; p += pstep) {
      const y = Math.round(yOf(p)) + 0.5;
      g.strokeStyle = COLORS.grid;
      g.beginPath(); g.moveTo(this.L.x0, y); g.lineTo(this.L.x1, y); g.stroke();
      g.fillStyle = COLORS.textDim;
      g.fillText(fmtPrice(p), this.L.x1 + 6, y + 3);
    }
    if (this.gpu) return;  // WebGPU draws the steps and every point
    g.save();
    g.beginPath(); g.rect(this.L.x0, y0, this.L.plotW, y1 - y0); g.clip();
    // trades underneath the quote lines; skipped once they would be a solid mass
    const r0 = lower(d.ts, a), r1 = lower(d.ts, b);
    if (r1 - r0 < W * 40) {
      g.fillStyle = 'rgba(251,191,36,0.85)';
      let drawn = 0;
      for (let i = r0; i < r1 && drawn < 40000; i++) {
        const k = d.kind[i] & 31;
        if (!TRADE_KINDS.has(k) || !d.price[i]) continue;
        const x = this.xOf(d.ts[i]), y = yOf(d.price[i]);
        g.fillRect(x - 1.5, y - 1.5, 3, 3);
        drawn++;
      }
    }
    const n = i1 - i0;
    if (n <= W * 3) {  // exact steps
      for (const [px, color] of [[d.bidPx, COLORS.bid], [d.askPx, COLORS.ask]]) {
        g.strokeStyle = color; g.lineWidth = 1.5; g.beginPath();
        let started = false;
        for (let i = i0; i < i1; i++) {
          const x = this.xOf(d.bboTs[i]), xn = i + 1 < d.bboTs.length ? this.xOf(d.bboTs[i + 1]) : this.L.x1;
          if (!px[i]) { started = false; continue; }
          const y = yOf(px[i]);
          if (!started) { g.moveTo(Math.max(this.L.x0, x), y); started = true; } else g.lineTo(x, y);
          g.lineTo(Math.min(this.L.x1, xn), y);
        }
        g.stroke();
      }
    } else {  // per-pixel min/max bands
      const bidLo = new Float64Array(W).fill(Infinity), bidHi = new Float64Array(W), askLo = new Float64Array(W).fill(Infinity), askHi = new Float64Array(W);
      for (let i = i0; i < i1; i++) {
        const c = Math.floor(this.xOf(d.bboTs[i]) - this.L.x0);
        if (c < 0 || c >= W) continue;
        if (d.bidPx[i]) { bidLo[c] = Math.min(bidLo[c], d.bidPx[i]); bidHi[c] = Math.max(bidHi[c], d.bidPx[i]); }
        if (d.askPx[i]) { askLo[c] = Math.min(askLo[c], d.askPx[i]); askHi[c] = Math.max(askHi[c], d.askPx[i]); }
      }
      g.globalAlpha = 0.8;  // where bid and ask ranges overlap at this zoom, both stay visible
      for (const [L, H, color] of [[askLo, askHi, COLORS.ask], [bidLo, bidHi, COLORS.bid]]) {
        g.fillStyle = color;
        for (let c = 0; c < W; c++) if (H[c]) { const ya = yOf(H[c]), yb = yOf(L[c]); g.fillRect(this.L.x0 + c, ya, 1, Math.max(1.2, yb - ya)); }
      }
      g.globalAlpha = 1;
    }
    g.restore();
  }

  drawOverlay() {
    const g = this.overlay.getContext('2d');
    g.setTransform(this.dpr, 0, 0, this.dpr, 0, 0);
    g.clearRect(0, 0, this.w, this.h);
    if (!this.day) return;
    if (this.cursor != null) {
      const x = Math.round(this.xOf(this.cursor)) + 0.5;
      if (x >= this.L.x0 && x <= this.L.x1) {
        g.strokeStyle = COLORS.cursor; g.lineWidth = 1;
        g.beginPath(); g.moveTo(x, AXIS_H); g.lineTo(x, this.h); g.stroke();
        g.fillStyle = COLORS.cursor;
        g.beginPath(); g.moveTo(x - 5, AXIS_H); g.lineTo(x + 5, AXIS_H); g.lineTo(x, AXIS_H + 6); g.fill();
      }
    }
    const hv = this.hover;
    if (!hv || hv.x < this.L.x0 || hv.x > this.L.x1) { this.cb.onHover?.(null); return; }
    g.strokeStyle = 'rgba(226,232,240,0.25)';
    g.setLineDash([3, 3]);
    g.beginPath(); g.moveTo(hv.x + 0.5, AXIS_H); g.lineTo(hv.x + 0.5, this.h); g.stroke();
    g.setLineDash([]);
    const t = this.tOf(hv.x);
    const lines = [fmtTime(t, digitsFor(this.view[1] - this.view[0]) + 3 > 9 ? 9 : digitsFor(this.view[1] - this.view[0]) + 3)];
    const c = Math.floor(hv.x - this.L.x0);
    if (this.lastCols && c >= 0 && c < this.lastCols.total.length) lines.push(`${fmtCompact(this.lastCols.total[c])} msg/s`);
    const [h0, h1] = this.L.heat;
    if (hv.y >= h0 && hv.y < h1) {
      const loc = this.day.heatLoc[Math.floor((hv.y - h0) / ROW_H)];
      const s = this.day.byLocate.get(loc);
      if (s) lines.push(`${s.symbol} · click to open`);
    }
    if (this.stock && this.priceRange && hv.y >= this.L.stock[0] && hv.y <= this.L.stock[1]) {
      const [lo, hi] = this.priceRange, [y0, y1] = this.L.stock;
      lines.push(fmtPrice(lo + ((y1 - hv.y) / (y1 - y0)) * (hi - lo)));
    }
    g.font = '11px "JetBrains Mono", ui-monospace, monospace';
    const w = Math.max(...lines.map((l) => g.measureText(l).width)) + 16;
    let bx = hv.x + 14, by = Math.max(AXIS_H + 6, hv.y - 10);
    if (bx + w > this.w - 4) bx = hv.x - w - 14;
    g.fillStyle = 'rgba(15,19,28,0.92)';
    g.strokeStyle = 'rgba(148,163,184,0.25)';
    roundRect(g, bx, by, w, lines.length * 16 + 10, 6);
    g.fill(); g.stroke();
    g.fillStyle = COLORS.textBright;
    g.textAlign = 'left';
    lines.forEach((l, i) => { g.fillStyle = i ? COLORS.text : COLORS.textBright; g.fillText(l, bx + 8, by + 17 + i * 16); });
    this.cb.onHover?.(t);
  }
}

function heatColor(v) {  // dark blue -> cyan -> amber -> white
  const stops = [[11, 14, 20], [23, 37, 84], [14, 116, 144], [45, 212, 191], [251, 191, 36], [255, 247, 237]];
  if (v <= 0) return stops[0];
  const x = Math.min(0.9999, v) * (stops.length - 1), i = Math.floor(x), f = x - i;
  const p = stops[i], q = stops[i + 1];
  return [p[0] + (q[0] - p[0]) * f, p[1] + (q[1] - p[1]) * f, p[2] + (q[2] - p[2]) * f];
}
function niceStep(raw) {
  const mag = 10 ** Math.floor(Math.log10(raw)), n = raw / mag;
  return (n < 1.5 ? 1 : n < 3.5 ? 2 : n < 7.5 ? 5 : 10) * mag;
}
export function lower(arr, v) { let lo = 0, hi = arr.length; while (lo < hi) { const m = (lo + hi) >> 1; if (arr[m] < v) lo = m + 1; else hi = m; } return lo; }
export function upper(arr, v) { let lo = 0, hi = arr.length; while (lo < hi) { const m = (lo + hi) >> 1; if (arr[m] <= v) lo = m + 1; else hi = m; } return lo; }
function roundRect(g, x, y, w, h, r) {
  g.beginPath(); g.moveTo(x + r, y); g.arcTo(x + w, y, x + w, y + h, r); g.arcTo(x + w, y + h, x, y + h, r); g.arcTo(x, y + h, x, y, r); g.arcTo(x, y, x + w, y, r); g.closePath();
}
