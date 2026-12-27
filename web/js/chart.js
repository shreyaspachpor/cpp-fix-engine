// The chart panel: switches between candles and heatmap and keeps them sized.
import { createHeatmap } from './heatmap.js';
import { createCandles } from './candles.js';
import { createScale } from './scale.js';
import { load, save } from './prefs.js';
import { setText } from './format.js';

export function createChart({ store, theme, onPick }) {
  const $ = (id) => document.getElementById(id);
  const scale = createScale();
  const heatmap = createHeatmap({ canvas: $('heatmap'), tip: $('tip'), store, scale, theme, onPick });
  const candles = createCandles({ canvas: $('candles'), readout: $('readout'), store, theme, onPick });
  const tabs = [...document.querySelectorAll('[data-view]')];
  const intervals = [...document.querySelectorAll('[data-interval]')];
  const note = $('chart-note');
  let view = load('view', 'heatmap') === 'candles' ? 'candles' : 'heatmap';
  let noteWidth = -1;
  let labelledAt = 0;

  function show(next) {
    view = next;
    save('view', view);
    for (const t of tabs) t.setAttribute('aria-pressed', String(t.dataset.view === view));
    for (const el of document.querySelectorAll('[data-for]')) el.hidden = el.dataset.for !== view;
    $('tip').hidden = true;
    noteWidth = -1;
    setText(note, view === 'candles'
      ? ''
      : 'Recording the book. History builds from the right.');
    resize();
  }

  function setInterval(seconds) {
    candles.setInterval(seconds);
    save('interval', seconds);
    for (const b of intervals) b.setAttribute('aria-pressed', String(Number(b.dataset.interval) === seconds));
  }

  function resize() {
    if (view === 'heatmap') heatmap.resize();
    else candles.resize();
  }

  tabs.forEach((t) => t.addEventListener('click', () => show(t.dataset.view)));
  intervals.forEach((b) => b.addEventListener('click', () => setInterval(Number(b.dataset.interval))));
  setInterval(load('interval', 5));
  show(view);
  new ResizeObserver(resize).observe($('plot'));

  return {
    restyle: heatmap.restyle,
    reset() {
      heatmap.reset();
      candles.reset();
      scale.reset();
    },
    draw(now, dt, summary) {
      if (view === 'heatmap') scale.update(store.state.books[store.state.selected], store.instrument(), heatmap.travel(), dt);
      const blank = Math.round(view === 'heatmap' ? heatmap.draw(now) : candles.draw(now, dt));
      // The note explains the empty part of a young chart and leaves when it no longer fits.
      if (blank !== noteWidth) {
        noteWidth = blank;
        note.hidden = view !== 'heatmap' || blank < 220;
        note.style.width = `${blank}px`;
      }
      if (now - labelledAt > 2000 && summary) {
        labelledAt = now;
        const kind = view === 'heatmap' ? 'liquidity heatmap' : 'candlestick chart';
        $(view).setAttribute('aria-label', `${store.state.selected} ${kind}. ${summary}`);
      }
    },
  };
}
