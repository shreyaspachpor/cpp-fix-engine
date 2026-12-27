// Resting liquidity over time. Columns are painted once into an offscreen canvas
// (one pixel per time slot and price row); each frame only copies and scales it.
import { SLOT_MS, SLOTS } from './store.js';
import { AXIS_W, AXIS_H, fitCanvas, lastPriceLine, lastPriceTag, userLines, drawUserLines, drawUserLabels, timeLabels } from './canvas.js';
import { fmtPrice, fmtQty, fmtTime, setText } from './format.js';

const BUFFER_ROWS = 1024;
const MIN_SPAN_SLOTS = 80; // the first 20 s fill the plot, then it widens to 90 s
const STALE_SLOTS = 6; // older than this, the newest column is not stretched to now
const SHADES = 64;

export function createHeatmap({ canvas, tip, store, scale, theme, onPick }) {
  const ctx = canvas.getContext('2d');
  const buffer = document.createElement('canvas');
  buffer.width = SLOTS;
  buffer.height = BUFFER_ROWS;
  const bctx = buffer.getContext('2d');

  let size = { width: 0, height: 0, dpr: 1 };
  let width = 0; // plot width, without the price gutter
  let painted = { symbol: null, ticks: 0, slot: null, top: 0 };
  let shades = [];
  let sizeScale = 0; // quantity that gets the strongest shade
  let hover = null;
  let extent = { slot: null, symbol: null };
  let grouped = { key: '', list: [] };

  // Two slopes: a quiet one for ordinary depth, then a steep one up to the walls.
  function buildShades() {
    const [min, mid, max] = ['heat-min', 'heat-mid', 'heat-max'].map((n) => Number(theme[n]));
    const half = SHADES / 2;
    shades = Array.from({ length: SHADES }, (_, i) => {
      const alpha = i < half
        ? min + ((mid - min) * i) / (half - 1)
        : mid + ((max - mid) * (i - half + 1)) / half;
      return `rgba(${theme.heat},${alpha.toFixed(3)})`;
    });
  }
  buildShades();

  /** The 90th percentile of resting sizes: the top of the ordinary range. */
  function typicalPeak(history) {
    const sizes = [];
    for (let i = 0; i < SLOTS; i += 4) {
      const column = history.columns[i];
      if (column) sizes.push(...column.bids.values(), ...column.asks.values());
    }
    sizes.sort((a, b) => a - b);
    return sizes.length ? sizes[Math.floor(sizes.length * 0.9)] : 0;
  }

  function shadeFor(quantity) {
    const ordinary = sizeScale * painted.ticks ** 0.8;
    const half = SHADES / 2;
    if (quantity <= ordinary) return shades[Math.round((quantity / ordinary) ** 1.3 * (half - 1))];
    const wall = Math.min(1, (quantity - ordinary) / (2 * ordinary));
    return shades[Math.min(SHADES - 1, half + Math.round(wall ** 0.6 * (half - 1)))];
  }

  /** Total size per price row for one side of a column. */
  function rowTotals(levels, round) {
    const totals = new Map();
    for (const [price, qty] of levels) {
      const b = scale.bucket(price, round);
      totals.set(b, (totals.get(b) ?? 0) + qty);
    }
    return totals;
  }

  function paintSide(x, levels, round) {
    for (const [bucket, total] of rowTotals(levels, round)) {
      const row = painted.top - bucket;
      if (row < 0 || row >= BUFFER_ROWS) continue;
      bctx.clearRect(x, row, 1, 1);
      bctx.fillStyle = shadeFor(total);
      bctx.fillRect(x, row, 1, 1);
    }
  }

  function paintColumn(history, slot) {
    const x = slot % SLOTS;
    bctx.clearRect(x, 0, 1, BUFFER_ROWS);
    const column = history.columns[x];
    if (!column || column.slot !== slot) return;
    paintSide(x, column.bids, Math.floor);
    paintSide(x, column.asks, Math.ceil);
  }

  /** Paints new columns, or everything when the symbol, grouping or shading changed. */
  function syncBuffer(history, symbol) {
    const changedSymbol = painted.symbol !== symbol;
    let repaint = changedSymbol || painted.slot === null || painted.ticks !== scale.ticks ||
      Math.abs(scale.center - (painted.top - BUFFER_ROWS / 2)) > BUFFER_ROWS / 4;
    if (repaint || history.lastSlot % 8 === 0) {
      const peak = typicalPeak(history);
      if (changedSymbol || sizeScale === 0 || peak > sizeScale * 1.6 || peak < sizeScale / 1.6) {
        repaint ||= peak !== sizeScale;
        sizeScale = peak;
      }
    }
    if (repaint) {
      painted = { symbol, ticks: scale.ticks, slot: null, top: Math.round(scale.center) + BUFFER_ROWS / 2 };
      bctx.clearRect(0, 0, SLOTS, BUFFER_ROWS);
    }
    const oldest = history.lastSlot - SLOTS + 1;
    // The last painted column may still have been collecting samples, so redo it.
    for (let s = Math.max(oldest, painted.slot ?? 0); s <= history.lastSlot; s++) paintColumn(history, s);
    painted.slot = history.lastSlot;
  }

  /** Time on screen. It ends at the newest data when offline, so the picture freezes. */
  function timeWindow(history, now) {
    const end = store.state.connected ? now : (history.lastSlot + 1) * SLOT_MS;
    const recorded = end / SLOT_MS - history.firstSlot;
    const span = Math.min(SLOTS - 2, Math.max(MIN_SPAN_SLOTS, recorded)) * SLOT_MS;
    return { start: end - span, end, pxPerMs: width / span };
  }

  const firstVisible = (history, win) =>
    Math.max(history.firstSlot, Math.floor(win.start / SLOT_MS), history.lastSlot - SLOTS + 1);

  function drawBands(history, win) {
    const last = history.lastSlot;
    const topBucket = scale.bucketAt(0) + 1;
    const rows = Math.ceil(scale.rows) + 3;
    const srcY = painted.top - topBucket;
    const dy = scale.y(topBucket) - scale.rowHeight / 2;
    const x = (slot) => (slot * SLOT_MS - win.start) * win.pxPerMs;
    const slotPx = SLOT_MS * win.pxPerMs;

    ctx.imageSmoothingEnabled = false;
    // The ring buffer wraps at most once across the window.
    for (let s = firstVisible(history, win); s <= last; ) {
      const sx = s % SLOTS;
      const count = Math.min(SLOTS - sx, last - s + 1);
      ctx.drawImage(buffer, sx, srcY, count, rows, x(s), dy, count * slotPx, rows * scale.rowHeight);
      s += count;
    }
    // Stretch the newest column to "now" so the right edge does not flicker.
    const tail = x(last + 1);
    if (tail < width && win.end / SLOT_MS - last < STALE_SLOTS) {
      ctx.drawImage(buffer, last % SLOTS, srcY, 1, rows, tail - 0.5, dy, width - tail + 0.5, rows * scale.rowHeight);
    }
  }

  function drawBestLine(history, win, side, colour) {
    ctx.beginPath();
    let pen = false;
    let lastY = 0;
    for (let s = firstVisible(history, win); s <= history.lastSlot; s++) {
      const column = history.columns[s % SLOTS];
      const price = column && column.slot === s ? column[side] : null;
      if (price === null) {
        pen = false;
        continue;
      }
      const x = (s * SLOT_MS - win.start) * win.pxPerMs;
      const y = scale.yOfPrice(price);
      if (!pen) ctx.moveTo(x, y);
      else if (y !== lastY) {
        ctx.lineTo(x, lastY);
        ctx.lineTo(x, y);
      }
      pen = true;
      lastY = y;
    }
    if (pen) ctx.lineTo(width, lastY);
    ctx.strokeStyle = colour;
    ctx.lineWidth = 1.25;
    ctx.stroke();
  }

  /** Merges trades at the same price and side that would land within a few pixels. */
  function clusters(history, win) {
    const bucketMs = SLOT_MS * Math.max(1, Math.ceil(9 / (win.pxPerMs * SLOT_MS)));
    const last = history.trades.at(-1);
    const key = `${store.state.selected}:${last?.id}:${bucketMs}`;
    if (grouped.key === key) return grouped.list;
    const map = new Map();
    for (let i = history.trades.length - 1; i >= 0; i--) {
      const t = history.trades[i];
      if (t.ts < win.start) break;
      const id = `${Math.floor(t.ts / bucketMs)}:${t.price}:${t.side}`;
      let c = map.get(id);
      if (!c) map.set(id, (c = { price: t.price, side: t.side, quantity: 0, weighted: 0 }));
      c.quantity += t.quantity;
      c.weighted += t.ts * t.quantity;
    }
    // Large ones first, so small ones stay visible on top of them.
    grouped = { key, list: [...map.values()].sort((a, b) => b.quantity - a.quantity) };
    return grouped.list;
  }

  function drawTrades(history, win) {
    const shrink = Math.min(1, Math.max(0.7, width / 800));
    ctx.lineWidth = 1;
    ctx.strokeStyle = theme.surface;
    for (const c of clusters(history, win)) {
      // Radius follows the square root, so area is proportional to quantity.
      const radius = shrink * Math.max(2, Math.min(10, Math.sqrt(c.quantity) * 0.42));
      ctx.beginPath();
      ctx.arc((c.weighted / c.quantity - win.start) * win.pxPerMs, scale.yOfPrice(c.price), radius, 0, Math.PI * 2);
      ctx.globalAlpha = 0.72;
      ctx.fillStyle = c.side === 'BUY' ? theme.buy : theme.sell;
      ctx.fill();
      ctx.globalAlpha = 1;
      if (radius >= 5) ctx.stroke();
    }
  }

  /** Where the last-price tag sits, or null when it is off the plot. */
  function lastTag(history) {
    const last = history.trades.at(-1);
    if (!last) return null;
    const y = scale.yOfPrice(last.price);
    const reference = store.instrument().reference_price;
    return y > 8 && y < scale.height - 8 ? { width, y, price: last.price, reference } : null;
  }

  function drawAxis(tag) {
    ctx.clearRect(width, 0, AXIS_W, size.height);
    ctx.fillStyle = theme.rule;
    ctx.fillRect(width, 0, 1, size.height);
    ctx.fillRect(0, scale.height, size.width, 1);
    ctx.fillStyle = theme['ink-2'];
    ctx.font = `400 12px ${theme.font}`;
    ctx.textAlign = 'left';
    ctx.textBaseline = 'middle';
    // Label every so many rows, keeping the numbers round and at least 32px apart.
    const every = [1, 2, 5, 10, 20, 50].find((n) => n * scale.rowHeight >= 32) ?? 100;
    const top = scale.bucketAt(0);
    for (let b = top - (((top % every) + every) % every); b > top - scale.rows - every; b -= every) {
      const y = scale.y(b);
      if (y > 8 && y < scale.height - 8 && !(tag && Math.abs(y - tag.y) < 15)) ctx.fillText(fmtPrice(scale.price(b)), width + 6, y);
    }
    if (tag) lastPriceTag(ctx, theme, tag);
  }

  function drawHover(history, win) {
    tip.hidden = !hover || hover.x > width || hover.y > scale.height;
    if (tip.hidden) return;
    const bucket = scale.bucketAt(hover.y);
    const slot = Math.floor((win.start + hover.x / win.pxPerMs) / SLOT_MS);
    const column = history.columns[slot % SLOTS];
    ctx.fillStyle = theme.control;
    ctx.fillRect(Math.round(hover.x), 0, 1, scale.height);
    ctx.fillRect(0, Math.round(scale.y(bucket)), width, 1);
    let detail = 'no record';
    if (column && column.slot === slot) {
      detail = 'nothing resting';
      for (const [side, levels, round] of [['bid', column.bids, Math.floor], ['ask', column.asks, Math.ceil]]) {
        const qty = rowTotals(levels, round).get(bucket);
        if (qty) detail = `${fmtQty(qty)} ${side}`;
      }
    }
    setText(tip, `${fmtPrice(scale.price(bucket))}, ${detail}, ${fmtTime(slot * SLOT_MS)}`);
    const x = Math.max(4, Math.min(hover.x + 12, width - tip.offsetWidth - 4));
    tip.style.transform = `translate(${x}px, ${Math.max(4, hover.y - 36)}px)`;
  }

  canvas.addEventListener('pointermove', (e) => (hover = { x: e.offsetX, y: e.offsetY }));
  canvas.addEventListener('pointerleave', () => {
    hover = null;
    tip.hidden = true;
  });
  canvas.addEventListener('click', (e) => {
    if (scale.center !== null && e.offsetY <= scale.height) onPick(scale.price(scale.bucketAt(e.offsetY)));
  });

  return {
    resize() {
      size = fitCanvas(canvas);
      width = Math.max(1, size.width - AXIS_W);
      scale.setHeight(Math.max(0, size.height - AXIS_H));
    },
    restyle() {
      buildShades();
      painted.slot = null;
    },
    /** Lowest best bid and highest best ask in the recorded window. */
    travel() {
      const history = store.state.history[store.state.selected];
      if (!history || history.lastSlot === null) return null;
      if (extent.slot === history.lastSlot && extent.symbol === store.state.selected) return extent;
      let low = Infinity;
      let high = -Infinity;
      for (const column of history.columns) {
        if (!column || column.slot <= history.lastSlot - SLOTS) continue;
        if (column.bid !== null) low = Math.min(low, column.bid);
        if (column.ask !== null) high = Math.max(high, column.ask);
      }
      extent = { low, high, slot: history.lastSlot, symbol: store.state.selected };
      return low <= high ? extent : null;
    },
    reset() {
      painted.slot = null;
      sizeScale = 0;
      grouped = { key: '', list: [] };
    },
    /** Draws a frame and returns how many pixels, from the left, have no history yet. */
    draw(now) {
      const symbol = store.state.selected;
      const history = store.state.history[symbol];
      ctx.clearRect(0, 0, size.width, size.height);
      if (!history || history.lastSlot === null || scale.center === null) return width;
      syncBuffer(history, symbol);
      const win = timeWindow(history, now);
      // Nothing from the data may spill into the price or time gutters.
      ctx.save();
      ctx.beginPath();
      ctx.rect(0, 0, width, scale.height);
      ctx.clip();
      drawBands(history, win);
      drawTrades(history, win);
      drawBestLine(history, win, 'bid', theme.buy);
      drawBestLine(history, win, 'ask', theme.sell);
      // Lines first, labels after all of them, so no line strikes through a label.
      const lines = userLines(store, symbol);
      const plot = { width, height: scale.height, yOf: (p) => scale.yOfPrice(p) };
      const tag = lastTag(history);
      drawUserLines(ctx, theme, lines, plot);
      if (tag) lastPriceLine(ctx, theme, tag);
      drawUserLabels(ctx, theme, lines, plot);
      ctx.restore();
      drawAxis(tag);
      drawHover(history, win);
      timeLabels(ctx, theme, { width, height: size.height, ...win });
      return Math.max(0, (history.firstSlot * SLOT_MS - win.start) * win.pxPerMs);
    },
  };
}
