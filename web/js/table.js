// A sortable table body that reuses one row per key.
import { setText, setClass } from './format.js';

/**
 * columns: {title, cls, value(item) for sorting, text(item), tone(item)}.
 * A column with `actions` is filled by makeRow instead.
 */
export function createTable(table, { columns, key, sort, makeRow, updateRow }) {
  const rows = new Map();
  const body = table.createTBody();
  const head = table.createTHead().insertRow();
  let order = { ...sort };
  let items = [];

  const headers = columns.map((column, i) => {
    const th = head.appendChild(document.createElement('th'));
    th.scope = 'col';
    th.className = column.cls ?? '';
    if (!column.value) {
      th.innerHTML = '<span class="sr-only">Actions</span>';
      return th;
    }
    const button = th.appendChild(document.createElement('button'));
    button.type = 'button';
    button.textContent = column.title;
    button.addEventListener('click', () => {
      order = { index: i, dir: order.index === i ? -order.dir : 1 };
      render(items);
    });
    return th;
  });

  function createRow() {
    const tr = document.createElement('tr');
    const td = columns.map((c) => tr.appendChild(Object.assign(document.createElement('td'), { className: c.cls ?? '' })));
    const row = { tr, td, editing: false };
    makeRow?.(row);
    return row;
  }

  function fill(row, item) {
    row.item = item;
    columns.forEach((c, i) => {
      // A row being edited keeps its inputs.
      if (!c.text || (row.editing && c.editable)) return;
      setText(row.td[i], c.text(item));
      if (c.tone) setClass(row.td[i], `${c.cls ?? ''} ${c.tone(item)}`.trim());
    });
    updateRow?.(row, item);
    if (item.cl_ord_id) row.tr.title = `Order ${item.cl_ord_id}`;
  }

  function render(next) {
    items = next;
    headers.forEach((th, i) => {
      if (i === order.index) th.setAttribute('aria-sort', order.dir > 0 ? 'ascending' : 'descending');
      else th.removeAttribute('aria-sort');
    });
    const { value } = columns[order.index];
    const sorted = [...items].sort((a, b) => {
      const x = value(a);
      const y = value(b);
      return (x < y ? -1 : x > y ? 1 : 0) * order.dir;
    });
    const keep = new Set();
    sorted.forEach((item, i) => {
      const id = key(item);
      keep.add(id);
      let row = rows.get(id);
      if (!row) rows.set(id, (row = createRow()));
      fill(row, item);
      // Moving a row would steal focus from an edit in progress, so only move when needed.
      if (body.rows[i] !== row.tr) body.insertBefore(row.tr, body.rows[i] ?? null);
    });
    for (const [id, row] of rows) {
      if (!keep.has(id)) {
        row.tr.remove();
        rows.delete(id);
      }
    }
    table.hidden = items.length === 0;
  }

  return { render };
}
