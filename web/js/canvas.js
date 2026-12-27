// Drawing pieces shared by the two chart views.
import { fmtPrice, fmtQty, fmtTime } from './format.js';
import { isOpen } from './store.js';

export const AXIS_W = 68; // price gutter on the right
export const AXIS_H = 20; // time gutter along the bottom

/** Sizes the backing store for the device pixel ratio and returns CSS dimensions. */
export function fitCanvas(canvas) {
  const dpr = window.devicePixelRatio || 1;
  const width = canvas.clientWidth;
  const height = canvas.clientHeight;
  canvas.width = Math.round(width * dpr);
  canvas.height = Math.round(height * dpr);
  canvas.getContext('2d').setTransform(dpr, 0, 0, dpr, 0, 0);
  return { width, height, dpr };
}

/** A filled label in the price gutter. */
export function priceTag(ctx, theme, { x, y, text, fill, ink }) {
  ctx.fillStyle = fill;
  ctx.fillRect(x, y - 8, AXIS_W, 16);
  ctx.fillStyle = ink;
  ctx.textAlign = 'left';
  ctx.textBaseline = 'middle';
  ctx.font = `500 12px ${theme.font}`;
  ctx.fillText(text, x + 6, y + 0.5);
}

// The last price is coloured by its change on the day, like the header, so it
// does not flip with every trade.
function lastColours(theme, { price, reference }) {
  if (Math.abs(price - reference) < 0.005) return { line: theme.control, fill: theme.ink, ink: theme.surface };
  return price > reference
    ? { line: theme.buy, fill: theme['buy-fill'], ink: theme['on-fill'] }
    : { line: theme.sell, fill: theme['sell-fill'], ink: theme['on-fill'] };
}

export function lastPriceLine(ctx, theme, tag) {
  ctx.fillStyle = lastColours(theme, tag).line;
  for (let x = 0; x < tag.width; x += 4) ctx.fillRect(x, Math.round(tag.y), 1.5, 1);
}

export function lastPriceTag(ctx, theme, tag) {
  const { fill, ink } = lastColours(theme, tag);
  priceTag(ctx, theme, { x: tag.width, y: tag.y, text: fmtPrice(tag.price), fill, ink });
}

/** Horizontal lines the user cares about: working orders and average cost. */
export function userLines(store, symbol) {
  const lines = [];
  for (const o of store.state.orders.values()) {
    if (o.symbol !== symbol || !isOpen(o) || o.type !== 'LIMIT') continue;
    lines.push({ price: o.price, label: `${o.side === 'BUY' ? 'Buy' : 'Sell'} ${fmtQty(o.leaves)}`, side: o.side, dash: [5, 4] });
  }
  const position = store.state.portfolio?.positions.find((p) => p.symbol === symbol && p.net_qty);
  if (position) {
    lines.push({ price: position.avg_cost, label: `Avg cost, ${position.net_qty > 0 ? 'long' : 'short'} ${fmtQty(Math.abs(position.net_qty))}`, side: position.net_qty > 0 ? 'BUY' : 'SELL', dash: [1, 3] });
  }
  return lines;
}

const visibleY = (line, { height, yOf }) => {
  const y = Math.round(yOf(line.price)) + 0.5;
  return y < 9 || y > height - 9 ? null : y;
};

export function drawUserLines(ctx, theme, lines, plot) {
  ctx.lineWidth = 1;
  ctx.strokeStyle = theme['ink-2'];
  for (const line of lines) {
    const y = visibleY(line, plot);
    if (y === null) continue;
    ctx.setLineDash(line.dash);
    ctx.beginPath();
    ctx.moveTo(0, y);
    ctx.lineTo(plot.width, y);
    ctx.stroke();
  }
  ctx.setLineDash([]);
}

export function drawUserLabels(ctx, theme, lines, plot) {
  ctx.font = `500 12px ${theme.font}`;
  ctx.textBaseline = 'middle';
  ctx.textAlign = 'left';
  ctx.lineWidth = 1;
  const placed = [];
  for (const line of lines) {
    const y = visibleY(line, plot);
    if (y === null) continue;
    const text = `${line.label} at ${fmtPrice(line.price)}`;
    const w = Math.ceil(ctx.measureText(text).width) + 12;
    // Labels at nearly the same price sit side by side.
    let x = 8;
    for (const p of placed) if (Math.abs(p.y - y) < 20 && x < p.right) x = p.right + 6;
    placed.push({ y, right: x + w });
    ctx.beginPath();
    ctx.roundRect(x + 0.5, y - 9, w, 18, 4);
    ctx.fillStyle = theme.surface;
    ctx.fill();
    ctx.strokeStyle = theme.control;
    ctx.stroke();
    ctx.fillStyle = line.side === 'BUY' ? theme['buy-text'] : theme['sell-text'];
    ctx.fillText(text, x + 6, y + 0.5);
  }
}

export function timeLabels(ctx, theme, { width, height, start, end }) {
  const span = end - start;
  const every = [5e3, 10e3, 15e3, 30e3, 60e3, 120e3, 300e3, 600e3, 900e3, 1800e3].find((ms) => (width * ms) / span >= 90) ?? 3600e3;
  ctx.font = `400 12px ${theme.font}`;
  ctx.textBaseline = 'middle';
  ctx.textAlign = 'center';
  ctx.fillStyle = theme['ink-2'];
  for (let t = Math.ceil(start / every) * every; t < end; t += every) {
    const x = ((t - start) / span) * width;
    if (x < 30 || x > width - 30) continue;
    ctx.fillText(fmtTime(t), x, height - AXIS_H / 2);
  }
}
