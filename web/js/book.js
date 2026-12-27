// Order book: asks above, spread, bids below, with cumulative depth bars.
import { isOpen } from './store.js';
import { fmtPrice, fmtQty, setText } from './format.js';
import { reducedMotion } from './theme.js';

const ROW = 21; // rows stretch a little from this to fill the column exactly
const GROUPS = [1, 2, 5, 10, 20, 50];

export function createBook({ store, onPick }) {
  const $ = (id) => document.getElementById(id);
  const panel = $('book-panel');
  const group = $('grouping');
  const spread = $('spread');
  const sides = { asks: [], bids: [] };
  let summary = '';
  let groupedFor = null;

  function makeRow(side) {
    const el = document.createElement('button');
    el.type = 'button';
    el.tabIndex = -1; // keyboard users set the price in the ticket with arrow keys
    el.className = 'level';
    const add = (parent, tag, cls = '') => parent.appendChild(Object.assign(document.createElement(tag), { className: cls }));
    const row = { el, bar: add(el, 'i'), price: add(el, 'span', side === 'bids' ? 'up' : 'down'), size: add(el, 'span', 'num'), total: add(el, 'span', 'num'), value: null };
    row.sizeText = add(row.size, 'b');
    row.own = add(row.size, 'em');
    el.addEventListener('click', () => row.value !== null && onPick(row.value));
    $(side).appendChild(el);
    return row;
  }

  /** As many rows a side as fit at a readable height; phones show ten. */
  function buildRows() {
    const docked = matchMedia('(min-width: 1024px)').matches;
    const chrome = panel.querySelector('.head').offsetHeight + panel.querySelector('.columns').offsetHeight + spread.offsetHeight;
    const levels = docked ? Math.max(5, Math.floor((panel.clientHeight - chrome) / 2 / ROW)) : 10;
    for (const [side, rows] of Object.entries(sides)) {
      while (rows.length < levels) rows.push(makeRow(side));
      while (rows.length > levels) rows.pop().el.remove();
    }
  }

  function setGroups(instrument) {
    if (groupedFor === instrument.symbol) return;
    groupedFor = instrument.symbol;
    const chosen = group.value || '1';
    group.replaceChildren(...GROUPS.map((g) => new Option(fmtPrice(g * instrument.tick_size), String(g))));
    group.value = chosen;
  }

  /** Buckets levels to the chosen price step; bids round down and asks up. */
  function grouped(list, step, round) {
    const out = [];
    for (const [price, qty] of list) {
      const paise = round(Math.round(price * 100) / step) * step;
      const prev = out.at(-1);
      if (prev && prev.paise === paise) prev.qty += qty;
      else out.push({ paise, qty });
    }
    let total = 0;
    for (const level of out) level.total = total += level.qty;
    return out;
  }

  function ownByPrice(symbol, side, step, round) {
    const own = new Map();
    for (const o of store.state.orders.values()) {
      if (o.symbol !== symbol || o.side !== side || !isOpen(o) || o.type !== 'LIMIT') continue;
      const paise = round(Math.round(o.price * 100) / step) * step;
      own.set(paise, (own.get(paise) || 0) + o.leaves);
    }
    return own;
  }

  // Ask rows are stacked bottom-up in CSS, so index 0 is the best on both sides.
  function fill(rows, list, own, max) {
    rows.forEach((row, i) => {
      const level = list[i];
      row.value = level ? level.paise / 100 : null;
      setText(row.price, level ? fmtPrice(row.value) : '');
      setText(row.sizeText, level ? fmtQty(level.qty) : '');
      setText(row.total, level ? fmtQty(level.total) : '');
      const mine = level ? own.get(level.paise) : 0;
      setText(row.own, mine ? fmtQty(mine) : '');
      row.own.title = mine ? `Your ${fmtQty(mine)} resting here` : '';
      row.bar.style.transform = `scaleX(${level ? level.total / max : 0})`;
    });
  }

  function render() {
    const symbol = store.state.selected;
    const book = store.state.books[symbol];
    const instrument = store.instrument();
    if (!book || !instrument) return;
    setGroups(instrument);
    const step = Number(group.value) * Math.round(instrument.tick_size * 100);
    const bids = grouped(book.bids, step, Math.floor);
    const asks = grouped(book.asks, step, Math.ceil);
    // Bars are scaled to what is on screen, not to the whole book.
    const shown = (list) => list[Math.min(list.length, sides.bids.length) - 1]?.total ?? 0;
    const max = Math.max(1, shown(bids), shown(asks));
    fill(sides.bids, bids, ownByPrice(symbol, 'BUY', step, Math.floor), max);
    fill(sides.asks, asks, ownByPrice(symbol, 'SELL', step, Math.ceil), max);

    const [bid] = book.bids;
    const [ask] = book.asks;
    const gap = bid && ask ? ask[0] - bid[0] : null;
    setText(spread, gap === null ? 'One side is empty' : `Spread ${fmtPrice(gap)}`);
    summary = bid && ask
      ? `Best bid ${fmtPrice(bid[0])} for ${fmtQty(bid[1])}. Best ask ${fmtPrice(ask[0])} for ${fmtQty(ask[1])}.`
      : 'One side of the book is empty.';
  }

  group.addEventListener('change', render);
  new ResizeObserver(() => {
    buildRows();
    render();
  }).observe(panel);

  return {
    render,
    summary: () => summary,
    /** Briefly lights the level a trade printed at. */
    flash(trade) {
      if (trade.symbol !== store.state.selected || reducedMotion.matches) return;
      const rows = trade.side === 'BUY' ? sides.asks : sides.bids;
      const row = rows.find((r) => r.value !== null && Math.abs(r.value - trade.price) < 0.005);
      row?.el.animate([{ background: 'var(--flash)' }, { background: 'transparent' }], 450);
    },
  };
}
