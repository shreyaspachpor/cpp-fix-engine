// Display formatting. Indian digit grouping throughout; prices always show paise.
const price2 = new Intl.NumberFormat('en-IN', { minimumFractionDigits: 2, maximumFractionDigits: 2 });
const whole = new Intl.NumberFormat('en-IN', { maximumFractionDigits: 0 });
const clock = new Intl.DateTimeFormat('en-GB', { hour: '2-digit', minute: '2-digit', second: '2-digit', hour12: false });

const RUPEE = '\u20b9';
const MINUS = '\u2212';

export const fmtPrice = (v) => price2.format(v);
export const fmtQty = (v) => whole.format(v);
export const fmtSignedQty = (v) => (v < 0 ? MINUS : '') + whole.format(Math.abs(v));
export const fmtMoney = (v) => RUPEE + price2.format(v);
export const fmtMoneyWhole = (v) => (v < -0.5 ? MINUS : '') + RUPEE + whole.format(Math.abs(v));
export const fmtSigned = (v) => sign(v) + price2.format(Math.abs(v));
export const fmtSignedMoney = (v) => sign(v) + RUPEE + price2.format(Math.abs(v));
export const fmtPercent = (v) => sign(v) + Math.abs(v).toFixed(2) + '%';
export const fmtTime = (ms) => clock.format(ms);

function sign(v) {
  if (v > 0.004) return '+';
  return v < -0.004 ? MINUS : '';
}

/** "up", "down" or "" for colouring a signed value. */
export const trend = (v) => (v > 0.004 ? 'up' : v < -0.004 ? 'down' : '');

/** Writes text only when it changed, to keep the DOM quiet. */
export function setText(el, text) {
  if (el.textContent !== text) el.textContent = text;
}

export function setClass(el, name) {
  if (el.className !== name) el.className = name;
}
