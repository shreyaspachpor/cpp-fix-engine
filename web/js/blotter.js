// Open orders (inline edit, cancel, cancel all), order history and positions.
import { cancelOrder, replaceOrder } from './api.js';
import { isOpen } from './store.js';
import { createTable } from './table.js';
import { fmtPrice, fmtQty, fmtSignedQty, fmtTime, fmtSignedMoney, trend, setText, setClass } from './format.js';
import { checkPrice, checkQuantity, toNumber } from './validate.js';

const STATUS = { NEW: 'Resting', PARTIALLY_FILLED: 'Part filled', FILLED: 'Filled', CANCELLED: 'Cancelled', REJECTED: 'Rejected' };

const statusText = (o) => {
  const status = STATUS[o.status] ?? o.status;
  if (!o.text || o.status === 'FILLED') return status;
  // "Cancelled by user" already says it was cancelled.
  return o.text.startsWith(status) ? o.text : `${status}: ${o.text}`;
};
const TIF = { DAY: 'Day', IOC: 'IOC', FOK: 'FOK' };
const sideColumn = { title: 'Side', value: (o) => o.side, text: (o) => (o.side === 'BUY' ? 'Buy' : 'Sell'), tone: (o) => (o.side === 'BUY' ? 'up' : 'down') };
const leading = [
  { title: 'Time', cls: 'wide-only', value: (o) => o.order_id, text: (o) => fmtTime(o.ts) },
  { title: 'Symbol', value: (o) => o.symbol, text: (o) => o.symbol },
  sideColumn,
  { title: 'Type', cls: 'mid-only', value: (o) => `${o.type} ${o.tif}`, text: (o) => `${o.type === 'MARKET' ? 'Market' : 'Limit'}, ${TIF[o.tif] ?? o.tif}` },
];
const filledOf = (o) => `${fmtQty(o.filled)} / ${fmtQty(o.quantity)}`;
const averageFill = { title: 'Avg fill', cls: 'num mid-only', value: (o) => o.avg_px, text: (o) => (o.filled ? fmtPrice(o.avg_px) : '–') };

export function createBlotter({ store, announce }) {
  const $ = (id) => document.getElementById(id);
  const note = $('orders-note');
  const cancelAll = $('cancel-all');
  let noteTimer = 0;

  function report(text, tone) {
    setText(note, text);
    setClass(note, tone);
    note.title = text;
    announce(text);
    clearTimeout(noteTimer);
    noteTimer = setTimeout(() => setText(note, ''), 6000);
  }

  const button = (text) => Object.assign(document.createElement('button'), { type: 'button', className: 'link', textContent: text });
  const cellOf = (row, name) => row.td[openColumns.findIndex((c) => c.name === name)];

  function labelActions(row) {
    const id = row.item.cl_ord_id;
    setText(row.edit, row.editing ? 'Save' : 'Edit');
    setText(row.cancel, row.editing ? 'Discard' : 'Cancel');
    row.edit.setAttribute('aria-label', `${row.edit.textContent} ${id}`);
    row.cancel.setAttribute('aria-label', `${row.editing ? 'Discard changes to' : 'Cancel'} ${id}`);
  }

  function makeOpenRow(row) {
    const actions = row.td.at(-1);
    row.edit = actions.appendChild(button('Edit'));
    row.cancel = actions.appendChild(button('Cancel'));
    row.edit.addEventListener('click', () => (row.editing ? save(row) : startEdit(row)));
    row.cancel.addEventListener('click', () => (row.editing ? stopEdit(row) : cancel(row)));
    row.tr.addEventListener('keydown', (e) => {
      if (!row.editing || (e.key !== 'Enter' && e.key !== 'Escape')) return;
      if (e.key === 'Enter' && e.target.tagName === 'BUTTON') return;
      e.preventDefault();
      if (e.key === 'Enter') save(row);
      else stopEdit(row);
    });
  }

  function updateOpenRow(row) {
    labelActions(row);
    row.edit.disabled = row.cancel.disabled = !store.state.connected;
  }

  function input(label, value) {
    const field = Object.assign(document.createElement('input'), { type: 'text', inputMode: 'decimal', autocomplete: 'off', value });
    field.setAttribute('aria-label', label);
    return field;
  }

  function startEdit(row) {
    row.editing = true;
    row.tr.classList.add('editing');
    row.price = input('New price', row.item.price.toFixed(2));
    row.qty = input('New total quantity', String(row.item.quantity));
    cellOf(row, 'price').replaceChildren(row.price);
    cellOf(row, 'qty').replaceChildren(row.qty);
    labelActions(row);
    row.price.focus();
    row.price.select();
  }

  function stopEdit(row) {
    row.editing = false;
    row.tr.classList.remove('editing');
    cellOf(row, 'price').textContent = fmtPrice(row.item.price);
    cellOf(row, 'qty').textContent = filledOf(row.item);
    labelActions(row);
    row.edit.focus();
  }

  async function save(row) {
    const order = row.item;
    const price = toNumber(row.price.value);
    const quantity = toNumber(row.qty.value);
    const error = checkQuantity(quantity) || checkPrice(price, store.instrument(order.symbol)) ||
      (quantity <= order.filled ? `Quantity must exceed the ${fmtQty(order.filled)} already filled.` : '');
    if (error) return report(error, 'error');
    row.edit.disabled = true;
    const reply = await replaceOrder(order.cl_ord_id, price, quantity);
    row.edit.disabled = false;
    if (!reply.accepted) return report(reply.text, 'error');
    report(`Changed to ${fmtQty(quantity)} at ${fmtPrice(price)}.`, 'ok');
    if (row.editing) stopEdit(row);
  }

  async function cancel(row) {
    const id = row.item.cl_ord_id;
    row.cancel.disabled = true;
    const reply = await cancelOrder(id);
    row.cancel.disabled = false;
    if (reply.accepted) report(`Cancelled ${id}.`, 'ok');
    else report(reply.text, 'error');
  }

  cancelAll.addEventListener('click', async () => {
    cancelAll.disabled = true;
    const open = [...store.state.orders.values()].filter(isOpen);
    let done = 0;
    for (const order of open) if ((await cancelOrder(order.cl_ord_id)).accepted) done++;
    report(`Cancelled ${done} of ${open.length} orders.`, done === open.length ? 'ok' : 'error');
    renderOrders();
  });

  const openColumns = [
    ...leading,
    { name: 'price', title: 'Price', cls: 'num', editable: true, value: (o) => o.price, text: (o) => fmtPrice(o.price) },
    { name: 'qty', title: 'Filled / qty', cls: 'num', editable: true, value: (o) => o.quantity, text: filledOf },
    { cls: 'actions' },
  ];
  const openTable = createTable($('open-table'), {
    columns: openColumns, key: (o) => o.order_id, sort: { index: 0, dir: -1 }, makeRow: makeOpenRow, updateRow: updateOpenRow,
  });

  const pastTable = createTable($('past-table'), {
    columns: [
      ...leading,
      { title: 'Price', cls: 'num', value: (o) => o.price, text: (o) => (o.type === 'MARKET' ? 'Market' : fmtPrice(o.price)) },
      { title: 'Filled / qty', cls: 'num', value: (o) => o.filled, text: filledOf },
      averageFill,
      { title: 'Status', cls: 'note', value: (o) => o.status, text: statusText },
    ],
    key: (o) => o.order_id,
    sort: { index: 0, dir: -1 },
    updateRow: (row, o) => (row.td.at(-1).title = statusText(o)),
  });

  const money = (title, value) => ({ title, cls: 'num', value, text: (p) => fmtSignedMoney(value(p)), tone: (p) => trend(value(p)) });
  const positionTable = createTable($('positions-table'), {
    columns: [
      { title: 'Symbol', value: (p) => p.symbol, text: (p) => p.symbol },
      { title: 'Qty', cls: 'num', value: (p) => p.net_qty, text: (p) => fmtSignedQty(p.net_qty) },
      { title: 'Avg cost', cls: 'num', value: (p) => p.avg_cost, text: (p) => (p.net_qty ? fmtPrice(p.avg_cost) : '–') },
      { title: 'Mark', cls: 'num mid-only', value: (p) => p.mark, text: (p) => fmtPrice(p.mark) },
      money('Unrealised', (p) => p.unrealized),
      money('Realised', (p) => p.realized),
    ],
    key: (p) => p.symbol,
    sort: { index: 0, dir: 1 },
  });

  function renderOrders() {
    const all = [...store.state.orders.values()];
    const open = all.filter(isOpen);
    const past = all.filter((o) => !isOpen(o));
    openTable.render(open);
    pastTable.render(past);
    $('open-empty').hidden = open.length > 0;
    $('past-empty').hidden = past.length > 0;
    setText($('open-count'), String(open.length));
    setText($('past-count'), String(past.length));
    cancelAll.disabled = !store.state.connected || open.length === 0;
  }

  function renderPositions() {
    const list = (store.state.portfolio?.positions ?? []).filter((p) => p.net_qty !== 0 || Math.abs(p.realized) > 0.004);
    positionTable.render(list);
    $('positions-empty').hidden = list.length > 0;
    setText($('positions-count'), String(list.filter((p) => p.net_qty).length));
  }

  const tabs = [...document.querySelectorAll('[role="tab"]')];
  function show(tab) {
    for (const t of tabs) {
      const on = t === tab;
      t.setAttribute('aria-selected', String(on));
      t.tabIndex = on ? 0 : -1;
      $(t.getAttribute('aria-controls')).hidden = !on;
    }
  }
  tabs.forEach((tab, i) => {
    tab.addEventListener('click', () => show(tab));
    tab.addEventListener('keydown', (e) => {
      const move = { ArrowLeft: -1, ArrowRight: 1 }[e.key];
      if (!move) return;
      e.preventDefault();
      const next = tabs[(i + move + tabs.length) % tabs.length];
      show(next);
      next.focus();
    });
  });

  return { renderOrders, renderPositions };
}
