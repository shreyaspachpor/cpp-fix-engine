// Instrument tabs and the statistics for the selected one.
import { fmtPrice, fmtQty, fmtSigned, fmtPercent, trend, setText, setClass } from './format.js';

const SPARK = { width: 48, height: 24 };

export function createHeader({ store, theme }) {
  const nav = document.getElementById('symbols');
  const items = new Map();
  const $ = (id) => document.getElementById(id);

  function build() {
    items.clear();
    nav.replaceChildren(
      ...store.state.instruments.map((instrument, i) => {
        const button = document.createElement('button');
        button.type = 'button';
        button.className = 'symbol';
        button.setAttribute('aria-keyshortcuts', String(i + 1));
        const part = (tag, cls, text = '') =>
          button.appendChild(Object.assign(document.createElement(tag), { className: cls, textContent: text }));
        part('span', 'name', instrument.symbol);
        const item = { button, change: part('span', 'chg'), price: part('span', 'px'), spark: part('canvas', 'spark') };
        item.spark.setAttribute('aria-hidden', 'true');
        button.addEventListener('click', () => store.select(instrument.symbol));
        items.set(instrument.symbol, item);
        return button;
      }),
    );
  }

  function drawSpark(canvas, prices, reference) {
    const dpr = window.devicePixelRatio || 1;
    const { width: w, height: h } = SPARK;
    if (canvas.width !== Math.round(w * dpr)) {
      canvas.width = Math.round(w * dpr);
      canvas.height = Math.round(h * dpr);
    }
    const ctx = canvas.getContext('2d');
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, w, h);
    if (prices.length < 2) return;
    let min = Math.min(...prices);
    let max = Math.max(...prices);
    // Keep a flat market looking flat instead of magnifying a single tick.
    const pad = Math.max(0, reference * 0.001 - (max - min)) / 2;
    min -= pad;
    max += pad;
    ctx.beginPath();
    prices.forEach((p, i) => {
      const x = (i / (prices.length - 1)) * (w - 2) + 1;
      const y = h - 2 - ((p - min) / (max - min || 1)) * (h - 4);
      ctx[i ? 'lineTo' : 'moveTo'](x, y);
    });
    ctx.strokeStyle = theme['ink-2'];
    ctx.lineWidth = 1.25;
    ctx.stroke();
  }

  function renderSymbols() {
    for (const instrument of store.state.instruments) {
      const item = items.get(instrument.symbol);
      const last = store.state.books[instrument.symbol]?.last || instrument.reference_price;
      const change = last - instrument.reference_price;
      setText(item.price, fmtPrice(last));
      setText(item.change, fmtPercent((change / instrument.reference_price) * 100));
      setClass(item.change, `chg ${trend(change)}`);
      item.button.setAttribute('aria-pressed', String(instrument.symbol === store.state.selected));
      drawSpark(item.spark, store.state.history[instrument.symbol].spark, instrument.reference_price);
    }
  }

  function renderStats() {
    const instrument = store.instrument();
    const book = store.state.books[store.state.selected];
    const history = store.state.history[store.state.selected];
    if (!instrument || !book) return;
    const last = book.last || instrument.reference_price;
    const change = last - instrument.reference_price;
    const lastEl = $('q-last');
    setText(lastEl, fmtPrice(last));
    setClass(lastEl, `last ${trend(change)}`);
    setText($('q-change'), `${fmtSigned(change)} (${fmtPercent((change / instrument.reference_price) * 100)})`);
    setClass($('q-change'), trend(change));
    setText($('q-high'), history.high ? fmtPrice(history.high) : '–');
    setText($('q-low'), history.low ? fmtPrice(history.low) : '–');
    setText($('q-volume'), fmtQty(book.volume || 0));
  }

  return {
    build,
    render() {
      renderSymbols();
      renderStats();
    },
  };
}
