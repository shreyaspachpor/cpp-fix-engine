// Candlesticks with volume, built from the trades received by this page.
// An interval without trades is a flat bar at the previous close with no volume.
import { AXIS_W, AXIS_H, fitCanvas, priceTag, lastPriceLine, lastPriceTag, userLines, drawUserLines, drawUserLabels, timeLabels } from './canvas.js';
import { fmtPrice, fmtQty, fmtTime, setText } from './format.js';

const BAR_PX = 10; // narrowest slot
const MIN_BARS = 40; // with little history, bars widen only this far
const VOLUME_SHARE = 0.18;
const HEADROOM = 24; // keeps the readout clear of the candles

export function createCandles({ canvas, readout, store, theme, onPick }) {
  const ctx = canvas.getContext('2d');
  let size = { width: 0, height: 0 };
  let interval = 1;
  let hover = null;
  let range = null; // eased {low, high}
  let view = null; // geometry of the last frame, for clicks

  /** Merges one-second bars into bars of the chosen interval. */
  function bars(seconds, count, end) {
    const out = new Array(count).fill(null);
    const first = end - count + 1;
    for (let i = seconds.length - 1; i >= 0; i--) {
      const s = seconds[i];
      const index = Math.floor(s.t / interval) - first;
      if (index < 0) break;
      if (index >= count) continue;
      const bar = out[index];
      if (!bar) out[index] = { o: s.o, h: s.h, l: s.l, c: s.c, v: s.v };
      else {
        bar.o = s.o;
        bar.h = Math.max(bar.h, s.h);
        bar.l = Math.min(bar.l, s.l);
        bar.v += s.v;
      }
    }
    // Carry the close across quiet intervals, from the first trade to the latest.
    const latest = Math.floor(seconds.at(-1).t / interval) - first;
    let close = null;
    for (let i = seconds.length - 1; i >= 0; i--) {
      if (Math.floor(seconds[i].t / interval) < first) {
        close = seconds[i].c;
        break;
      }
    }
    for (let i = 0; i < count && i <= latest; i++) {
      if (out[i]) close = out[i].c;
      else if (close !== null) out[i] = { o: close, h: close, l: close, c: close, v: 0 };
    }
    return out;
  }

  function easeRange(list, tick, dt) {
    let low = Infinity;
    let high = -Infinity;
    for (const bar of list) {
      if (!bar) continue;
      low = Math.min(low, bar.l);
      high = Math.max(high, bar.h);
    }
    if (low > high) return range;
    const pad = Math.max((high - low) * 0.12, tick * 6 - (high - low) / 2);
    const goal = { low: low - pad, high: high + pad };
    const k = range ? 1 - Math.exp(-dt / 180) : 1;
    range = { low: (range?.low ?? 0) + (goal.low - (range?.low ?? 0)) * k, high: (range?.high ?? 0) + (goal.high - (range?.high ?? 0)) * k };
    return range;
  }

  function gridStep(span, height, tick) {
    const wanted = (span * 44) / height;
    let step = tick;
    for (let i = 0; step < wanted; i++) step *= i % 3 === 1 ? 2.5 : 2;
    return step;
  }

  function drawGrid(width, plot, yOf, tick, tagY) {
    const step = gridStep(range.high - range.low, plot, tick);
    ctx.font = `400 12px ${theme.font}`;
    ctx.textAlign = 'left';
    ctx.textBaseline = 'middle';
    for (let p = Math.ceil(range.low / step) * step; p < range.high; p += step) {
      const y = Math.round(yOf(p));
      ctx.fillStyle = theme.rule;
      ctx.fillRect(0, y, width, 1);
      ctx.fillStyle = theme['ink-2'];
      if (y > 8 && y < plot - 4 && !(tagY !== null && Math.abs(y - tagY) < 15)) ctx.fillText(fmtPrice(p), width + 6, y);
    }
  }

  function drawBars(list, { slot, yOf, volumeTop, volumeHeight }) {
    const peak = Math.max(1, ...list.map((b) => b?.v ?? 0));
    const body = Math.max(3, Math.floor(slot * 0.7));
    list.forEach((bar, i) => {
      if (!bar) return;
      const x = Math.round(i * slot + (slot - body) / 2);
      const mid = x + Math.floor(body / 2);
      const top = Math.round(yOf(Math.max(bar.o, bar.c)));
      const height = Math.max(1, Math.round(yOf(Math.min(bar.o, bar.c))) - top);
      ctx.fillStyle = bar.v === 0 ? theme.control : bar.c >= bar.o ? theme.buy : theme.sell;
      ctx.fillRect(mid, Math.round(yOf(bar.h)), 1, top - Math.round(yOf(bar.h)));
      ctx.fillRect(mid, top + height, 1, Math.round(yOf(bar.l)) - top - height);
      ctx.fillRect(x, top, body, height);
      if (bar.v === 0) return;
      const v = Math.max(1, Math.round((bar.v / peak) * volumeHeight));
      ctx.globalAlpha = 0.45;
      ctx.fillRect(x, volumeTop + volumeHeight - v, body, v);
      ctx.globalAlpha = 1;
    });
  }

  function describe(bar, time) {
    return `${fmtTime(time)}  O ${fmtPrice(bar.o)}  H ${fmtPrice(bar.h)}  L ${fmtPrice(bar.l)}  C ${fmtPrice(bar.c)}  Vol ${fmtQty(bar.v)}`;
  }

  canvas.addEventListener('pointermove', (e) => (hover = { x: e.offsetX, y: e.offsetY }));
  canvas.addEventListener('pointerleave', () => (hover = null));
  canvas.addEventListener('click', (e) => {
    if (!view || e.offsetY > view.priceHeight) return;
    const tick = store.instrument().tick_size;
    onPick(Math.round(view.priceAt(e.offsetY) / tick) * tick);
  });

  return {
    resize() {
      size = fitCanvas(canvas);
    },
    setInterval(seconds) {
      interval = seconds;
      range = null;
    },
    reset() {
      range = null;
    },
    /** Draws a frame and returns how many pixels, from the left, have no history yet. */
    draw(now, dt) {
      const history = store.state.history[store.state.selected];
      const instrument = store.instrument();
      ctx.clearRect(0, 0, size.width, size.height);
      view = null;
      const width = size.width - AXIS_W;
      const height = size.height - AXIS_H;
      if (!history?.seconds.length || width <= 0 || height <= 0) return width;

      const lastSecond = history.seconds.at(-1).t;
      const recorded = Math.floor(lastSecond / interval) - Math.floor(history.seconds[0].t / interval) + 3;
      const count = Math.max(10, Math.min(Math.floor(width / BAR_PX), Math.max(MIN_BARS, recorded)));
      const slot = (width - BAR_PX / 2) / count; // a little air before the axis
      const end = Math.floor((store.state.connected ? now / 1000 : lastSecond) / interval);
      const list = bars(history.seconds, count, end);
      if (!easeRange(list, instrument.tick_size, dt)) return width;

      const volumeHeight = Math.round(height * VOLUME_SHARE);
      const priceHeight = height - volumeHeight - 10;
      const scaled = priceHeight - HEADROOM;
      const yOf = (p) => HEADROOM + ((range.high - p) / (range.high - range.low)) * scaled;
      const priceAt = (y) => range.high - ((y - HEADROOM) / scaled) * (range.high - range.low);
      view = { priceHeight, priceAt };

      const last = history.trades.at(-1);
      const tag = last && {
        width, y: Math.min(priceHeight, Math.max(8, yOf(last.price))), price: last.price, reference: instrument.reference_price,
      };
      const lines = userLines(store, store.state.selected);
      const plot = { width, height: priceHeight, yOf };
      drawGrid(width, priceHeight, yOf, instrument.tick_size, tag?.y ?? null);
      drawBars(list, { slot, yOf, volumeTop: height - volumeHeight - 1, volumeHeight });
      ctx.fillStyle = theme.rule;
      ctx.fillRect(0, priceHeight + 4, width, 1);
      ctx.fillRect(width, 0, 1, size.height);
      ctx.fillRect(0, height, size.width, 1);
      drawUserLines(ctx, theme, lines, plot);
      if (tag) lastPriceLine(ctx, theme, tag);
      drawUserLabels(ctx, theme, lines, plot);
      if (tag) lastPriceTag(ctx, theme, tag);

      let shown = list.findLastIndex(Boolean);
      if (hover && hover.x < width && hover.y < height) {
        const index = Math.min(count - 1, Math.floor(hover.x / slot));
        if (list[index]) shown = index;
        ctx.fillStyle = theme.control;
        ctx.fillRect(Math.round((index + 0.5) * slot), 0, 1, height);
        ctx.fillRect(0, Math.round(hover.y), width, 1);
        if (hover.y < priceHeight) {
          priceTag(ctx, theme, { x: width, y: hover.y, text: fmtPrice(priceAt(hover.y)), fill: theme.ink, ink: theme.surface });
        }
      }
      const line = shown < 0 ? '' : describe(list[shown], (end - count + 1 + shown) * interval * 1000);
      // Phones have no room for the time as well; the axis shows it.
      setText(readout, size.width < 420 ? line.slice(line.indexOf('  ') + 2) : line);
      timeLabels(ctx, theme, { width, height: size.height, start: (end - count + 1) * interval * 1000, end: (end + 1) * interval * 1000 });
      const firstIndex = Math.floor(history.seconds[0].t / interval) - (end - count + 1);
      return Math.max(0, firstIndex * slot);
    },
  };
}
