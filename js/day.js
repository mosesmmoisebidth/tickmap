// A processed trading day: merged pyramids, stocks, page index, and the queries the map
// needs (per-pixel message rates at any zoom, pages overlapping a time window).
export const DAY_START = 3 * 3600e9;           // engine bins start at 03:00
export const DAY_SPAN = 18 * 3600e9;           // through 21:00
export const CATS = 5;
export const HEAT_ROWS = 28;
const MINUTES = 1080, ACTIVE_BYTES = MINUTES / 8;

const STOCK_INFO = 24, STOCK_STATS = 128, PAGE_ENTRY = 40;
const chr = (dv, o) => String.fromCharCode(dv.getUint8(o) || 32).trim();

function mergeU32(core, arrays) {
  const n = arrays[0].length, bytes = n * 4;
  const dst = core.alloc(bytes), tmp = core.alloc(bytes);
  core.view(Uint32Array, dst, bytes).set(arrays[0]);
  for (let i = 1; i < arrays.length; i++) {
    core.view(Uint32Array, tmp, bytes).set(arrays[i]);
    core.kernels ? core.kernels.add(dst, tmp, n) : core.x.tm_add_u32(dst, tmp, n);  // SIMD
  }
  const out = core.view(Uint32Array, dst, bytes).slice();
  core.free(dst);
  core.free(tmp);
  return out;
}

// Coarser levels by summing neighbour pairs, with the hand-written SIMD kernel.
function pyramid(core, base, binNs, stride) {
  const levels = [{ binNs, n: base.length / stride, data: base }];
  let cur = base, ns = binNs;
  while (cur.length / stride >= 4) {
    const n = Math.floor(cur.length / stride / 2);
    const src = core.alloc(cur.length * 4), dst = core.alloc(n * stride * 4);
    core.view(Uint32Array, src, cur.length * 4).set(cur);
    if (stride === 1) (core.kernels ? core.kernels.halve(dst, src, n) : core.x.tm_halve_u32(dst, src, n));
    else core.x.tm_halve_strided_u32(dst, src, n, stride);
    cur = core.view(Uint32Array, dst, n * stride * 4).slice();
    core.free(src);
    core.free(dst);
    ns *= 2;
    levels.push({ binNs: ns, n, data: cur });
  }
  return levels;
}

export class Day {
  static fromIngest(ing, core) {
    const d = new Day();
    const R = ing.results;
    const typeCounts = new Array(256).fill(0);
    const book = { unknownRefs: 0, duplicateAdds: 0, clamped: 0, rejected: 0, liveOrders: 0 };
    let messages = 0, first = Infinity, last = 0, maxLoc = 0, bytes = 0;
    for (const r of R) {
      messages += r.stats.owned;
      bytes = Math.max(bytes, r.stats.bytes);
      if (r.stats.firstTs) first = Math.min(first, r.stats.firstTs);
      last = Math.max(last, r.stats.lastTs);
      maxLoc = Math.max(maxLoc, r.stats.maxLocate);
      for (const k of Object.keys(book)) book[k] += r.stats[k] || 0;
      for (let t = 0; t < 256; t++) typeCounts[t] += r.typeCounts[t];
    }
    d.bins10ms = mergeU32(core, R.map((r) => r.bins10ms));
    d.bins100ms = mergeU32(core, R.map((r) => r.bins100ms));
    d.bins1s = mergeU32(core, R.map((r) => r.bins1s));

    // stocks
    const stocks = [];
    for (const r of R) {
      const info = new DataView(r.stockInfo.buffer, r.stockInfo.byteOffset, r.stockInfo.byteLength);
      const st = new DataView(r.stockStats.buffer, r.stockStats.byteOffset, r.stockStats.byteLength);
      const nStats = r.stockStats.byteLength / STOCK_STATS;
      for (let loc = 1; loc < nStats; loc++) {
        if (loc % ing.shards !== r.shard) continue;
        const o = loc * STOCK_STATS;
        const msgs = Number(st.getBigUint64(o, true));
        if (!msgs) continue;
        const io = loc * STOCK_INFO;
        const hasInfo = io + STOCK_INFO <= r.stockInfo.byteLength;
        let symbol = '';
        if (hasInfo) for (let k = 0; k < 8; k++) symbol += String.fromCharCode(info.getUint8(io + k) || 32);
        const volume = Number(st.getBigUint64(o + 56, true)), notional = st.getFloat64(o + 64, true);
        stocks.push({
          locate: loc, symbol: symbol.trim() || `#${loc}`,
          messages: msgs, adds: Number(st.getBigUint64(o + 8, true)), cancels: Number(st.getBigUint64(o + 16, true)),
          deletes: Number(st.getBigUint64(o + 24, true)), executions: Number(st.getBigUint64(o + 32, true)),
          replaces: Number(st.getBigUint64(o + 40, true)), trades: Number(st.getBigUint64(o + 48, true)), volume, notional,
          vwap: volume ? notional / volume : 0,
          open: st.getUint32(o + 72, true), last: st.getUint32(o + 76, true), high: st.getUint32(o + 80, true), low: st.getUint32(o + 84, true),
          firstTs: Number(st.getBigUint64(o + 88, true)), lastTs: Number(st.getBigUint64(o + 96, true)),
          records: st.getUint32(o + 104, true), pages: st.getUint32(o + 108, true), peakLive: st.getUint32(o + 112, true),
          closeBid: st.getUint32(o + 120, true), closeAsk: st.getUint32(o + 124, true),
          market: hasInfo ? chr(info, io + 10) : '', status: hasInfo ? chr(info, io + 11) : '',
          roundLot: hasInfo ? info.getUint32(io + 12, true) : 0, etp: hasInfo ? chr(info, io + 17) === 'Y' : false,
          halts: hasInfo ? info.getUint32(io + 20, true) : 0,
        });
      }
    }
    stocks.sort((a, b) => b.messages - a.messages);

    // page index: entries of every shard, grouped by stock in stream order
    let total = 0;
    for (const r of R) total += r.pageIndex.byteLength / PAGE_ENTRY;
    const loc = new Uint16Array(total), shard = new Uint8Array(total), pageNo = new Uint32Array(total);
    const firstRec = new Uint32Array(total), firstTs = new Float64Array(total), lastTs = new Float64Array(total);
    let i = 0;
    for (const r of R) {
      const dv = new DataView(r.pageIndex.buffer, r.pageIndex.byteOffset, r.pageIndex.byteLength);
      for (let o = 0; o < r.pageIndex.byteLength; o += PAGE_ENTRY, i++) {
        loc[i] = dv.getUint16(o, true); shard[i] = r.shard; pageNo[i] = dv.getUint32(o + 4, true);
        firstRec[i] = dv.getUint32(o + 8, true);
        firstTs[i] = Number(dv.getBigUint64(o + 16, true)); lastTs[i] = Number(dv.getBigUint64(o + 24, true));
      }
    }
    const order = new Uint32Array(total).map((_, k) => k);
    order.sort((a, b) => loc[a] - loc[b] || firstRec[a] - firstRec[b]);
    const pick = (src, T) => { const out = new T(total); for (let k = 0; k < total; k++) out[k] = src[order[k]]; return out; };
    d.pages = { loc: pick(loc, Uint16Array), shard: pick(shard, Uint8Array), pageNo: pick(pageNo, Uint32Array), firstTs: pick(firstTs, Float64Array), lastTs: pick(lastTs, Float64Array) };

    // per-stock minute rows: heatmap rows for the busiest stocks, activity bits for all
    d.heat = new Uint32Array(HEAT_ROWS * MINUTES);
    d.heatLoc = stocks.slice(0, HEAT_ROWS).map((s) => s.locate);
    d.active = new Uint8Array((maxLoc + 1) * ACTIVE_BYTES);
    for (const r of R) {
      const rows = r.minutes.length / MINUTES;
      for (let row = 0; row < rows; row++) {
        const l = row * ing.shards + r.shard;
        if (l > maxLoc) continue;
        const base = row * MINUTES;
        for (let m = 0; m < MINUTES; m++) if (r.minutes[base + m]) d.active[l * ACTIVE_BYTES + (m >> 3)] |= 1 << (m & 7);
        const h = d.heatLoc.indexOf(l);
        if (h >= 0) d.heat.set(r.minutes.subarray(base, base + MINUTES), h * MINUTES);
      }
    }

    const wall = ing.seconds;
    d.meta = {
      version: 1, id: ing.dayId, name: ing.name, created: Date.now(), file: ing.file, synthetic: ing.synthetic,
      messages, bytes, firstTs: first, lastTs: last, maxLocate: maxLoc, typeCounts, book,
      shards: ing.shards, sab: ing.sab, opfs: R.every((r) => !r.memPages),
      timing: { seconds: wall, compressed: ing.reader.compressed, mbps: bytes / wall / 1e6, mps: messages / wall },
      stocks, heatLoc: d.heatLoc, capture: ing.reader.capture || null,
    };
    d.memPages = d.meta.opfs ? null : R.map((r) => r.memPages);
    d.finish(core);
    return d;
  }

  static async fromStore(id, core, store) {
    const names = ['bins10ms', 'bins100ms', 'bins1s', 'heat', 'active', 'p_loc', 'p_shard', 'p_no', 'p_first', 'p_last'];
    const { meta, files } = await store.loadDay(id, names.map((n) => `${n}.bin`));
    const d = new Day();
    const f = (n, T) => new T(files[`${n}.bin`]);
    d.meta = meta;
    d.bins10ms = f('bins10ms', Uint32Array); d.bins100ms = f('bins100ms', Uint32Array); d.bins1s = f('bins1s', Uint32Array);
    d.heat = f('heat', Uint32Array); d.active = f('active', Uint8Array); d.heatLoc = meta.heatLoc;
    d.pages = { loc: f('p_loc', Uint16Array), shard: f('p_shard', Uint8Array), pageNo: f('p_no', Uint32Array), firstTs: f('p_first', Float64Array), lastTs: f('p_last', Float64Array) };
    d.memPages = null;
    d.finish(core);
    return d;
  }

  async save(store) {
    if (!this.meta.opfs) return false;
    const p = this.pages;
    return store.saveDay(this.meta.id, this.meta, {
      'bins10ms.bin': this.bins10ms, 'bins100ms.bin': this.bins100ms, 'bins1s.bin': this.bins1s,
      'heat.bin': this.heat, 'active.bin': this.active,
      'p_loc.bin': p.loc, 'p_shard.bin': p.shard, 'p_no.bin': p.pageNo, 'p_first.bin': p.firstTs, 'p_last.bin': p.lastTs,
    });
  }

  finish(core) {
    this.stocks = this.meta.stocks;
    this.byLocate = new Map(this.stocks.map((s) => [s.locate, s]));
    this.totLevels = pyramid(core, this.bins10ms, 1e7, 1);
    this.catLevels = pyramid(core, this.bins100ms, 1e8, CATS);
    // page ranges per stock
    const n = this.pages.loc.length, maxLoc = this.meta.maxLocate;
    this.pageStart = new Uint32Array(maxLoc + 2);
    for (let i = 0; i < n; i++) this.pageStart[this.pages.loc[i] + 1]++;
    for (let l = 1; l <= maxLoc + 1; l++) this.pageStart[l] += this.pageStart[l - 1];
    // overall range worth showing
    const t0 = Math.max(DAY_START, Math.floor(this.meta.firstTs / 6e10) * 6e10);
    const t1 = Math.min(DAY_START + DAY_SPAN, Math.ceil(this.meta.lastTs / 6e10) * 6e10);
    this.range = [t0, Math.max(t1, t0 + 6e10)];
    let peak = 0;
    for (let i = 0; i < this.bins1s.length; i += CATS) {
      const v = this.bins1s[i] + this.bins1s[i + 1] + this.bins1s[i + 2] + this.bins1s[i + 3] + this.bins1s[i + 4];
      if (v > peak) { peak = v; this.peakSecond = DAY_START + (i / CATS) * 1e9; }
    }
    this.peakRate = peak;
  }

  // Interleaved (shard, pageNo) pairs of a stock's pages, in stream order.
  stockPages(locate) {
    const a = this.pageStart[locate], b = this.pageStart[locate + 1];
    const out = new Uint32Array((b - a) * 2);
    for (let i = a, j = 0; i < b; i++, j += 2) { out[j] = this.pages.shard[i]; out[j + 1] = this.pages.pageNo[i]; }
    return out;
  }

  // Pages of every stock (or of `locates`) that hold records inside [t0, t1).
  windowPages(t0, t1, locates = null) {
    const P = this.pages, pairs = [];
    const m0 = Math.max(0, Math.floor((t0 - DAY_START) / 6e10)), m1 = Math.min(MINUTES - 1, Math.floor((t1 - DAY_START) / 6e10));
    const list = locates || this.stocks.map((s) => s.locate);
    for (const l of list) {
      let any = false;  // minute activity bits: skip stocks idle in this window
      for (let m = m0; m <= m1 && !any; m++) any = (this.active[l * ACTIVE_BYTES + (m >> 3)] >> (m & 7)) & 1;
      if (!any) continue;
      let lo = this.pageStart[l], hi = this.pageStart[l + 1];
      while (lo < hi) { const mid = (lo + hi) >> 1; if (P.lastTs[mid] < t0) lo = mid + 1; else hi = mid; }
      for (let i = lo; i < this.pageStart[l + 1] && P.firstTs[i] < t1; i++) pairs.push(P.shard[i], P.pageNo[i]);
    }
    return new Uint32Array(pairs);
  }

  // Message rate (messages/second) per pixel column, total and per category, from the
  // finest precomputed level that is still at least one bin per pixel. `deep` is true when
  // the pixels are narrower than 10 ms: the caller should fetch an exact window tile.
  columns(t0, t1, width) {
    const nsPerPx = (t1 - t0) / width;
    const total = new Float32Array(width), cats = new Float32Array(width * CATS);
    const lvl = pickLevel(this.totLevels, nsPerPx);
    const clvl = pickLevel(this.catLevels, Math.max(nsPerPx, 1e8));
    for (let c = 0; c < width; c++) {
      const ta = t0 + c * nsPerPx, tb = ta + nsPerPx;
      total[c] = rateOver(lvl, ta, tb, 1, 0);
      let sum = 0;
      const f = new Float64Array(CATS);
      for (let k = 0; k < CATS; k++) { f[k] = rateOver(clvl, ta, tb, CATS, k); sum += f[k]; }
      for (let k = 0; k < CATS; k++) cats[c * CATS + k] = sum ? (total[c] * f[k]) / sum : 0;
    }
    return { total, cats, deep: nsPerPx < 1e7, binNs: lvl.binNs };
  }

  // Per-row intensity for the heatmap from the per-minute counts (messages/second).
  heatColumns(t0, t1, width) {
    const out = new Float32Array(HEAT_ROWS * width);
    const nsPerPx = (t1 - t0) / width;
    for (let r = 0; r < this.heatLoc.length; r++) {
      for (let c = 0; c < width; c++) {
        const ta = t0 + c * nsPerPx, tb = ta + nsPerPx;
        const m0 = Math.floor((ta - DAY_START) / 6e10), m1 = Math.floor((tb - 1 - DAY_START) / 6e10);
        let s = 0, n = 0;
        for (let m = Math.max(0, m0); m <= Math.min(MINUTES - 1, m1); m++) { s += this.heat[r * MINUTES + m]; n++; }
        out[r * width + c] = n ? s / (n * 60) : 0;
      }
    }
    return out;
  }
}

function pickLevel(levels, nsPerPx) {
  let best = levels[0];
  for (const l of levels) if (l.binNs <= nsPerPx) best = l;
  return best;
}

// Average rate (per second) of category k over [ta, tb) at a level.
function rateOver(level, ta, tb, stride, k) {
  const b0 = Math.floor((ta - DAY_START) / level.binNs), b1 = Math.ceil((tb - DAY_START) / level.binNs);
  const lo = Math.max(0, b0), hi = Math.min(level.n, b1);
  if (hi <= lo) return 0;
  let s = 0;
  for (let b = lo; b < hi; b++) s += level.data[b * stride + k];
  return (s / ((hi - lo) * level.binNs)) * 1e9;
}
