// Order entry: form state, validation and the line that reports what happened.
import { submitOrder } from './api.js';
import { fmtPrice, fmtQty, fmtMoney, fmtMoneyWhole, setText, setClass } from './format.js';
import { checkPrice, checkQuantity, toNumber } from './validate.js';

const QTY_STEP = 10;

export function createTicket({ store, announce }) {
  const form = document.getElementById('ticket');
  const fields = document.getElementById('ticket-fields');
  const { price, quantity } = form.elements;
  const button = document.getElementById('submit');
  const result = document.getElementById('result');
  const estimate = document.getElementById('estimate');
  const hint = document.getElementById('tif-hint');

  const side = () => form.elements.side.value;
  const isMarket = () => form.elements.type.value === 'MARKET';
  let pinned = false; // true once the user chose a price themselves
  let sending = false;
  let watching = null; // the order just sent, whose outcome the result line follows

  function say(text, tone = '') {
    setText(result, text);
    setClass(result, tone);
  }

  /**
   * Follows the best price on the chosen side until the user sets one. It holds
   * still while they are at the ticket, so the button never changes under a click.
   */
  function suggestPrice() {
    if (pinned || isMarket()) return;
    if (price.value && form.matches(':hover, :focus-within')) return;
    const book = store.state.books[store.state.selected];
    const best = (side() === 'BUY' ? book?.bids : book?.asks)?.[0]?.[0] ?? book?.last;
    if (best) price.value = best.toFixed(2);
  }

  /** The price an order is likely to trade near, for estimates. */
  function workingPrice() {
    if (!isMarket()) return toNumber(price.value);
    return store.state.books[store.state.selected]?.last || store.instrument()?.reference_price;
  }

  function hintText() {
    if (!store.state.connected) return 'Order entry is off until the connection returns.';
    const tif = form.elements.tif.value;
    if (tif === 'FOK') return 'Fills completely at once or not at all.';
    if (tif === 'IOC' || isMarket()) return 'Fills what it can now and cancels the rest.';
    return '';
  }

  function render() {
    const symbol = store.state.selected ?? '';
    const market = isMarket();
    price.disabled = market;
    price.placeholder = market ? 'At market' : '';
    if (market) price.value = '';
    else suggestPrice();

    const qty = toNumber(quantity.value);
    const px = workingPrice();
    const known = qty > 0 && px > 0;
    // The API gives no margin rates; use the account's own blended rate once it has one.
    const p = store.state.portfolio;
    const rate = p?.exposure > 0 ? p.margin_used / p.exposure : null;
    const value = known ? `Value ${market ? 'about ' : ''}${fmtMoney(qty * px)}` : 'Value –';
    setText(estimate, known && rate ? `${value}, margin about ${fmtMoneyWhole(qty * px * rate)}` : value);

    const verb = side() === 'BUY' ? 'Buy' : 'Sell';
    const what = checkQuantity(qty) ? `${verb} ${symbol}` : `${verb} ${fmtQty(qty)} ${symbol}`;
    const at = market ? ' at market' : px > 0 ? ` at ${fmtPrice(px)}` : '';
    setText(button, sending ? 'Sending' : what + at);
    setClass(button, side() === 'BUY' ? 'buy' : 'sell');
    button.disabled = sending;
    fields.disabled = !store.state.connected;
    setText(hint, hintText());
  }

  function read() {
    const market = isMarket();
    const order = {
      symbol: store.state.selected,
      side: side(),
      type: form.elements.type.value,
      tif: form.elements.tif.value,
      price: market ? 0 : toNumber(price.value),
      quantity: toNumber(quantity.value),
    };
    const badQty = checkQuantity(order.quantity);
    const badPrice = market ? '' : checkPrice(order.price, store.instrument());
    quantity.setAttribute('aria-invalid', String(Boolean(badQty)));
    price.setAttribute('aria-invalid', String(Boolean(badPrice)));
    return { order, error: badQty || badPrice, field: badQty ? quantity : price };
  }

  async function submit(event) {
    event.preventDefault();
    if (sending || !store.state.connected || !store.state.ready) return;
    const { order, error, field } = read();
    if (error) {
      say(error, 'error');
      announce(error);
      field.focus();
      return;
    }
    render();
    const label = button.textContent;
    sending = true;
    watching = null;
    say('');
    render();
    const reply = await submitOrder(order);
    sending = false;
    if (reply.accepted) {
      watching = { id: reply.order_id, label };
      say(`Accepted: ${label} (${reply.cl_ord_id})`, 'ok');
      announce(`Order accepted. ${label}`);
      const known = store.state.orders.get(reply.order_id);
      if (known) follow(known);
    } else {
      say(reply.text, 'error');
      announce(`Order refused. ${reply.text}`);
    }
    render();
  }

  /** Once the stream reports on the order just sent, say how it ended up. */
  function follow(order) {
    if (!watching || order.order_id !== watching.id) return;
    const done = `${fmtQty(order.filled)} of ${fmtQty(order.quantity)}`;
    const verb = order.side === 'BUY' ? 'Bought' : 'Sold';
    if (order.status === 'FILLED') say(`${verb} ${fmtQty(order.filled)} ${order.symbol} at ${fmtPrice(order.avg_px)}.`, 'ok');
    else if (order.status === 'PARTIALLY_FILLED') say(`Filled ${done}. The rest is resting.`, 'ok');
    else if (order.status === 'CANCELLED') say(`Cancelled after filling ${done}. ${order.text}`, order.filled ? 'ok' : 'error');
    else if (order.status === 'REJECTED') say(order.text, 'error');
    else say(`Resting in the book: ${watching.label}`, 'ok');
  }

  function edited(field) {
    field.removeAttribute('aria-invalid');
    render();
  }

  function step(field, direction, big) {
    const instrument = store.instrument();
    if (!instrument) return;
    if (field === price) {
      if (isMarket()) return;
      const tick = instrument.tick_size;
      const current = toNumber(price.value);
      const base = Number.isFinite(current) ? current : instrument.reference_price;
      price.value = ((Math.round(base / tick) + direction * (big ? 10 : 1)) * tick).toFixed(2);
      pinned = true;
    } else {
      const current = toNumber(quantity.value) || 0;
      const size = big ? QTY_STEP * 10 : QTY_STEP;
      const next = direction > 0 ? Math.floor(current / size) + 1 : Math.ceil(current / size) - 1;
      quantity.value = String(Math.max(1, next * size));
    }
    edited(field);
  }

  /** Sizes the order to a share of available margin, counting full order value. */
  function sizeTo(percent) {
    const px = workingPrice();
    const available = store.state.portfolio?.margin_available;
    if (!(px > 0) || !(available > 0)) return;
    quantity.value = String(Math.max(1, Math.floor((available * percent) / 100 / px)));
    edited(quantity);
  }

  function clear() {
    pinned = false;
    watching = null;
    quantity.value = '100';
    price.value = '';
    quantity.removeAttribute('aria-invalid');
    price.removeAttribute('aria-invalid');
    say('');
    suggestPrice();
    render();
  }

  form.addEventListener('submit', submit);
  form.addEventListener('input', (e) => {
    if (e.target === price) pinned = true;
    edited(e.target);
  });
  form.addEventListener('change', (e) => {
    if (e.target.name === 'side' || e.target.name === 'type') suggestPrice();
    render();
  });
  for (const b of form.querySelectorAll('[data-percent]')) {
    b.addEventListener('click', () => sizeTo(Number(b.dataset.percent)));
  }

  return {
    render,
    step,
    clear,
    follow,
    price,
    quantity,
    form,
    setSide(next) {
      form.elements.side.value = next;
      suggestPrice();
      render();
    },
    pick(picked) {
      if (isMarket()) form.elements.type.value = 'LIMIT';
      price.value = picked.toFixed(2);
      pinned = true;
      say('');
      edited(price);
    },
    symbolChanged() {
      pinned = false;
      watching = null;
      price.value = '';
      price.removeAttribute('aria-invalid');
      say('');
      suggestPrice();
    },
  };
}
