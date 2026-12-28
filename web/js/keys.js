// Keyboard shortcuts. Anything that would clash with typing stays out of fields.
export function installKeys({ store, ticket }) {
  const isField = (t) => t.matches('input:not([type="radio"]), select, textarea');

  document.addEventListener('keydown', (e) => {
    if (e.defaultPrevented || e.ctrlKey || e.metaKey || e.altKey) return;
    const t = e.target;
    // Inline order editing and menus keep their own keys.
    if (isField(t) && !ticket.form.contains(t)) return;

    const key = e.key.toLowerCase();
    const numeric = t === ticket.price || t === ticket.quantity;

    if (key === 'b' || key === 's') {
      ticket.setSide(key === 'b' ? 'BUY' : 'SELL');
    } else if (key === 'escape') {
      if (document.querySelector(':popover-open')) return;
      ticket.clear();
    } else if ((key === 'arrowup' || key === 'arrowdown') && (numeric || t === document.body)) {
      ticket.step(t === ticket.quantity ? ticket.quantity : ticket.price, key === 'arrowup' ? 1 : -1, e.shiftKey);
    } else if (/^[1-9]$/.test(key) && !numeric) {
      const instrument = store.state.instruments[Number(key) - 1];
      if (!instrument) return;
      store.select(instrument.symbol);
    } else if (key === 'enter' && (t === document.body || t.type === 'radio')) {
      ticket.form.requestSubmit();
    } else {
      return;
    }
    e.preventDefault();
  });
}
