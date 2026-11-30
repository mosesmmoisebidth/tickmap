// Formatting helpers. ITCH timestamps are nanoseconds since midnight (New York time).

export const NS = { us: 1e3, ms: 1e6, s: 1e9, min: 6e10, h: 3.6e12 };
const pad = (n, w = 2) => String(Math.floor(n)).padStart(w, '0');

// "09:30:00.123 456 789", trimmed to `digits` sub-second digits (0, 3, 6 or 9).
export function fmtTime(ns, digits = 9) {
  if (!Number.isFinite(ns)) return '--:--:--';
  const s = Math.floor(ns / 1e9);
  let out = `${pad(s / 3600)}:${pad((s / 60) % 60)}:${pad(s % 60)}`;
  if (digits > 0) {
    const frac = String(Math.round(ns - s * 1e9)).padStart(9, '0').slice(0, digits);
    out += '.' + frac.replace(/(\d{3})(?=\d)/g, '$1 ');
  }
  return out;
}

// Sub-second digits worth showing for a view spanning `spanNs`.
export function digitsFor(spanNs) {
  if (spanNs > 120 * NS.s) return 0;
  if (spanNs > 2 * NS.s) return 3;
  if (spanNs > 2 * NS.ms) return 6;
  return 9;
}

export function fmtSpan(ns) {
  if (ns >= NS.h) return `${(ns / NS.h).toFixed(ns >= 10 * NS.h ? 0 : 1)} h`;
  if (ns >= NS.min) return `${(ns / NS.min).toFixed(ns >= 10 * NS.min ? 0 : 1)} min`;
  if (ns >= NS.s) return `${(ns / NS.s).toFixed(ns >= 10 * NS.s ? 0 : 1)} s`;
  if (ns >= NS.ms) return `${(ns / NS.ms).toFixed(ns >= 10 * NS.ms ? 0 : 1)} ms`;
  if (ns >= NS.us) return `${(ns / NS.us).toFixed(ns >= 10 * NS.us ? 0 : 1)} µs`;
  return `${Math.round(ns)} ns`;
}

// Price(4): integer with 4 implied decimals.
export function fmtPrice(p) {
  if (!p) return '—';
  const v = p / 1e4;
  const [int, frac] = (v >= 1 && Math.round(p) % 100 === 0 ? v.toFixed(2) : v.toFixed(4)).split('.');
  return `${int.replace(/\B(?=(\d{3})+(?!\d))/g, ',')}.${frac}`;
}

export function fmtInt(n) {
  return Math.round(n).toLocaleString('en-US');
}

export function fmtCompact(n) {
  if (n >= 1e9) return `${(n / 1e9).toFixed(n >= 1e10 ? 1 : 2)}B`;
  if (n >= 1e6) return `${(n / 1e6).toFixed(n >= 1e7 ? 1 : 2)}M`;
  if (n >= 1e4) return `${(n / 1e3).toFixed(0)}K`;
  if (n >= 1e3) return `${(n / 1e3).toFixed(1)}K`;
  return String(Math.round(n));
}

export function fmtBytes(b) {
  if (b >= 1e9) return `${(b / 1e9).toFixed(2)} GB`;
  if (b >= 1e6) return `${(b / 1e6).toFixed(1)} MB`;
  if (b >= 1e3) return `${(b / 1e3).toFixed(0)} KB`;
  return `${b} B`;
}

export function fmtDuration(sec) {
  if (sec < 1) return `${Math.round(sec * 1000)} ms`;
  if (sec < 60) return `${sec.toFixed(1)} s`;
  return `${Math.floor(sec / 60)} min ${Math.round(sec % 60)} s`;
}

export const KIND_NAMES = ['Add', 'Execute', 'Execute at price', 'Cancel', 'Delete', 'Replace', 'Trade (hidden)', 'Cross', 'Broken trade', 'Other'];
export const RAW_NAMES = {
  S: 'System Event', R: 'Stock Directory', H: 'Trading Action', Y: 'Reg SHO', L: 'Participant Position', V: 'MWCB Levels',
  W: 'MWCB Status', K: 'IPO Quoting', J: 'LULD Collar', h: 'Operational Halt', I: 'Imbalance (NOII)', N: 'Retail Interest',
  O: 'Direct Listing', E: 'Execute (unknown order)', C: 'Execute at price (unknown order)', X: 'Cancel (unknown order)',
  D: 'Delete (unknown order)', U: 'Replace (unknown order)',
};
export const CAT_NAMES = ['Adds', 'Cancels & deletes', 'Replaces', 'Trades', 'Other'];
