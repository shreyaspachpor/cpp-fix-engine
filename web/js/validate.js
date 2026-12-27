// Mirrors the exchange's own checks so obvious mistakes never leave the browser.
import { fmtPrice } from './format.js';

export const toNumber = (text) => Number(String(text).replace(/[,\s\u20b9]/g, '') || NaN);

export function checkQuantity(quantity) {
  if (!Number.isInteger(quantity) || quantity <= 0) return 'Enter a whole number of shares, 1 or more.';
  if (quantity > 1e9) return 'Quantity is too large.';
  return '';
}

export function checkPrice(price, instrument) {
  if (!Number.isFinite(price) || price <= 0) return 'Enter a price.';
  const paise = Math.round(price * 100);
  const tick = Math.round(instrument.tick_size * 100);
  if (Math.abs(price * 100 - paise) > 1e-4 || paise % tick !== 0) {
    return `Price must be a multiple of ${fmtPrice(instrument.tick_size)}.`;
  }
  if (price < instrument.lower_circuit || price > instrument.upper_circuit) {
    return `Price is outside the circuit limits, ${fmtPrice(instrument.lower_circuit)} to ${fmtPrice(instrument.upper_circuit)}.`;
  }
  return '';
}
