// Latest trades in the selected symbol, newest first, in a fixed set of rows.
import { fmtPrice, fmtQty, fmtTime, setText, setClass } from './format.js';

const ROWS = 40;

export function createTape({ store }) {
  const body = document.getElementById('tape-body');
  const empty = document.getElementById('tape-empty');
  const rows = Array.from({ length: ROWS }, () => {
    const tr = body.appendChild(document.createElement('tr'));
    tr.hidden = true;
    const td = ['', 'num', 'num', 'num'].map((c) =>
      tr.appendChild(Object.assign(document.createElement('td'), { className: c })));
    return { tr, td };
  });

  return function render() {
    const tape = store.state.history[store.state.selected]?.tape ?? [];
    empty.hidden = tape.length > 0;
    rows.forEach((row, i) => {
      const t = tape[tape.length - 1 - i];
      row.tr.hidden = !t;
      if (!t) return;
      const tone = t.side === 'BUY' ? 'up' : 'down';
      setText(row.td[0], fmtTime(t.ts));
      setText(row.td[1], fmtPrice(t.price));
      setClass(row.td[1], `num ${tone}`);
      setText(row.td[2], fmtQty(t.quantity));
      setText(row.td[3], t.side === 'BUY' ? 'Buy' : 'Sell');
      setClass(row.td[3], `num ${tone}`);
    });
  };
}
