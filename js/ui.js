// DOM panels: stock list (virtualized), order book ladder, message inspector.
import { fmtCompact, fmtInt, fmtPrice, fmtSpan, fmtTime, KIND_NAMES, RAW_NAMES } from './format.js';

export const esc = (s) => String(s).replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
const mpidStr = (m) => (m ? String.fromCharCode(m & 255, (m >> 8) & 255, (m >> 16) & 255, (m >>> 24) & 255).trim() : '');

// ---------------------------------------------------------------- stock list
export class StockList {
  constructor(root, onSelect) {
    this.root = root;
    this.onSelect = onSelect;
    this.search = root.querySelector('input[type=search]');
    this.sortSel = root.querySelector('select');
    this.scroller = root.querySelector('.list');
    this.inner = document.createElement('div');
    this.inner.className = 'list-inner';
    this.scroller.appendChild(this.inner);
    this.countEl = root.querySelector('.count');
    this.rowH = 34;
    this.items = [];
    this.view = [];
    this.selected = null;
    this.search.addEventListener('input', () => this.filter());
    this.sortSel.addEventListener('change', () => this.filter());
    this.scroller.addEventListener('scroll', () => this.render());
    this.scroller.addEventListener('click', (e) => {
      const row = e.target.closest('[data-loc]');
      if (row) this.onSelect(Number(row.dataset.loc));
    });
    new ResizeObserver(() => this.render()).observe(this.scroller);
  }
  setStocks(stocks) {
    this.items = stocks;
    this.maxMsgs = stocks.reduce((m, s) => Math.max(m, s.messages), 1);
    this.filter();
  }
  setSelected(loc) { this.selected = loc; this.render(); }
  filter() {
    const q = this.search.value.trim().toUpperCase();
    const key = this.sortSel.value;
    let v = q ? this.items.filter((s) => s.symbol.includes(q)) : this.items.slice();
    if (q) v.sort((a, b) => (b.symbol.startsWith(q) - a.symbol.startsWith(q)) || b.messages - a.messages);
    else if (key === 'symbol') v.sort((a, b) => a.symbol.localeCompare(b.symbol));
    else v.sort((a, b) => b[key] - a[key]);
    this.view = v;
    this.countEl.textContent = `${fmtInt(v.length)} of ${fmtInt(this.items.length)}`;
    this.inner.style.height = `${v.length * this.rowH}px`;
    this.render();
  }
  render() {
    const top = this.scroller.scrollTop, h = this.scroller.clientHeight;
    const i0 = Math.max(0, Math.floor(top / this.rowH) - 4), i1 = Math.min(this.view.length, Math.ceil((top + h) / this.rowH) + 4);
    let html = '';
    for (let i = i0; i < i1; i++) {
      const s = this.view[i];
      const chg = s.open && s.last ? ((s.last - s.open) / s.open) * 100 : null;
      const cls = chg == null ? '' : chg >= 0 ? 'up' : 'down';
      html += `<div class="row${s.locate === this.selected ? ' sel' : ''}" data-loc="${s.locate}" style="top:${i * this.rowH}px">
        <span class="sym">${esc(s.symbol)}${s.etp ? '<i>ETF</i>' : ''}</span>
        <span class="msgs"><b style="width:${Math.max(2, (s.messages / this.maxMsgs) * 100)}%"></b>${fmtCompact(s.messages)}</span>
        <span class="px">${fmtPrice(s.last)}</span>
        <span class="chg ${cls}">${chg == null ? '' : `${chg >= 0 ? '+' : ''}${chg.toFixed(2)}%`}</span>
      </div>`;
    }
    this.inner.innerHTML = html;
  }
}

// ---------------------------------------------------------------- order book
export class BookPanel {
  constructor(root) {
    this.root = root;
    this.expanded = new Set();
    root.addEventListener('click', (e) => {
      const lv = e.target.closest('[data-level]');
      if (!lv) return;
      const k = lv.dataset.level;
      this.expanded.has(k) ? this.expanded.delete(k) : this.expanded.add(k);
      if (this.last) this.render(...this.last);
    });
  }
  empty(msg) {
    this.last = null;
    this.root.innerHTML = `<div class="empty">${esc(msg)}</div>`;
  }
  render(stock, book, cursorNs, total) {
    this.last = [stock, book, cursorNs, total];
    const bid = book.bids[0], ask = book.asks[0];
    const spread = bid && ask ? ask.price - bid.price : 0;
    const mid = bid && ask ? (ask.price + bid.price) / 2 : 0;
    const maxSz = Math.max(1, ...book.bids.slice(0, 15).map((l) => l.shares), ...book.asks.slice(0, 15).map((l) => l.shares));
    const level = (l, side, i) => {
      const key = `${side}${l.price}`;
      const open = this.expanded.has(key);
      let rows = `<div class="lvl ${side}${open ? ' open' : ''}" data-level="${key}">
        <span class="bar" style="width:${(l.shares / maxSz) * 100}%"></span>
        <span class="p">${fmtPrice(l.price)}</span><span class="s">${fmtInt(l.shares)}</span><span class="n">${l.count}</span></div>`;
      if (open) {
        rows += '<div class="orders">';
        for (const o of l.orders.slice(0, 60)) {
          const age = cursorNs - o.addTs;
          rows += `<div class="ord"><span class="ref">#${o.ref}</span><span>${fmtInt(o.shares)}</span><span class="age">${age >= 0 ? fmtSpan(age) : ''}</span><span class="mp">${esc(mpidStr(o.mpid))}</span></div>`;
        }
        if (l.count > 60) rows += `<div class="ord more">+ ${fmtInt(l.count - 60)} more in the queue</div>`;
        rows += '</div>';
      }
      return rows;
    };
    const asks = book.asks.slice(0, 15).map((l, i) => level(l, 'ask', i)).reverse().join('');
    const bids = book.bids.slice(0, 15).map((l, i) => level(l, 'bid', i)).join('');
    this.root.innerHTML = `
      <div class="book-head">
        <div class="quote"><span class="b">${bid ? fmtPrice(bid.price) : '—'}</span><span class="x">×</span><span class="a">${ask ? fmtPrice(ask.price) : '—'}</span></div>
        <div class="meta">
          <span>spread <b>${spread ? fmtPrice(spread) : '—'}</b></span>
          <span>mid <b>${mid ? fmtPrice(mid) : '—'}</b></span>
          <span>resting <b>${fmtInt(book.live)}</b></span>
          <span>rebuilt in <b>${book.ms.toFixed(2)} ms</b></span>
        </div>
      </div>
      <div class="ladder-head"><span>Price</span><span>Shares</span><span>Orders</span></div>
      <div class="ladder">
        ${asks || '<div class="side-empty">no asks</div>'}
        <div class="spread-row">${spread ? `spread ${fmtPrice(spread)}` : ''}</div>
        ${bids || '<div class="side-empty">no bids</div>'}
      </div>
      ${book.bids.length > 15 || book.asks.length > 15 ? '<div class="hint">showing 15 levels per side · click a level for its order queue</div>' : '<div class="hint">click a level to see its order queue</div>'}`;
  }
}

// ---------------------------------------------------------------- message inspector
export class Inspector {
  constructor(root) { this.root = root; }
  empty(msg) { this.root.querySelector('.body').innerHTML = `<div class="empty">${esc(msg)}</div>`; }
  render(rec, index, total, stock) {
    const k = rec.kind;
    let name = KIND_NAMES[k] || 'Other';
    if (k === 9) name = RAW_NAMES[rec.rawType] || `Type ${rec.rawType}`;
    const side = rec.side === 'B' ? '<span class="badge buy">BUY</span>' : rec.side === 'S' ? '<span class="badge sell">SELL</span>' : '';
    const f = [];
    const add = (label, value) => f.push(`<div class="f"><span>${label}</span><b>${value}</b></div>`);
    add('Time', fmtTime(rec.ts, 9));
    switch (k) {
      case 0: add('Order ref', `#${rec.ref}`); add('Shares', fmtInt(rec.shares)); add('Price', fmtPrice(rec.price)); if (rec.mpid) add('MPID', esc(mpidStr(rec.mpid))); break;
      case 1: case 2:
        add('Order ref', `#${rec.ref}`); add('Executed', fmtInt(rec.shares)); add('At price', fmtPrice(k === 2 ? rec.price : rec.orderPrice));
        add('Order before', `${fmtInt(rec.orderSharesBefore)} sh`); add('Match #', rec.match); if (k === 2) add('Printable', rec.flags & 0x20 ? 'yes' : 'no'); break;
      case 3: add('Order ref', `#${rec.ref}`); add('Cancelled', fmtInt(rec.shares)); add('Order before', `${fmtInt(rec.orderSharesBefore)} sh @ ${fmtPrice(rec.orderPrice)}`); break;
      case 4: add('Order ref', `#${rec.ref}`); add('Removed', `${fmtInt(rec.orderSharesBefore)} sh @ ${fmtPrice(rec.orderPrice)}`); break;
      case 5: add('Old ref', `#${rec.ref}`); add('New ref', `#${rec.newRef}`); add('Was', `${fmtInt(rec.orderSharesBefore)} @ ${fmtPrice(rec.orderPrice)}`); add('Now', `${fmtInt(rec.shares)} @ ${fmtPrice(rec.price)}`); break;
      case 6: add('Shares', fmtInt(rec.shares)); add('Price', fmtPrice(rec.price)); add('Match #', rec.match); break;
      case 7: add('Shares', fmtInt(rec.crossShares)); add('Price', fmtPrice(rec.price)); add('Cross', { O: 'Opening', C: 'Closing', H: 'Halt/IPO', I: 'Intraday' }[rec.crossType] || rec.crossType); add('Match #', rec.match); break;
      case 8: add('Match #', rec.match); break;
      default: add('Body', `<code>${Array.from(rec.raw).map((b) => b.toString(16).padStart(2, '0')).join(' ')}</code>`);
    }
    this.root.querySelector('.body').innerHTML = `
      <div class="rec-title"><span class="kind k${k}">${esc(name)}</span>${side}</div>
      <div class="rec-pos">message <b>${fmtInt(index + 1)}</b> of ${fmtInt(total)} for ${esc(stock.symbol)}</div>
      <div class="fields">${f.join('')}</div>`;
  }
}
