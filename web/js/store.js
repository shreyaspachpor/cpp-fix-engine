// Client-side copy of the exchange state, merged from the event stream.
export const SLOT_MS = 250;
export const SAMPLE_MS = 50;
export const SLOTS = 360; // 90 s of book history per symbol
const MAX_CHART_TRADES = 3000;
const MAX_TAPE = 100;
const MAX_CLOSED = 50;
const MAX_SPARK = 120;
const MAX_CANDLES = 3600; // one-second bars, so an hour
const OPEN_STATUSES = new Set(['NEW', 'PARTIALLY_FILLED']);
const GAP_FILL_SLOTS = 6; // timers slow down in hidden tabs; bridge up to 1.5 s

export const isOpen = (order) => OPEN_STATUSES.has(order.status);

function newHistory() {
  return {
    columns: new Array(SLOTS), firstSlot: null, lastSlot: null,
    trades: [], tape: [], spark: [], lastId: 0,
    seconds: [], high: null, low: null,
  };
}

// A column keeps the largest size seen at each price during its slot, so a quote
// that is pulled and replaced within the slot does not leave a slit in the chart.
function mergeBook(column, book) {
  if (column.seq === book.seq) return;
  column.seq = book.seq;
  for (const [levels, seen] of [[book.bids, column.bids], [book.asks, column.asks]]) {
    for (const [price, qty] of levels) seen.set(price, Math.max(qty, seen.get(price) ?? 0));
  }
  column.bid = book.bids[0]?.[0] ?? null;
  column.ask = book.asks[0]?.[0] ?? null;
}

function addToCandles(h, trade) {
  const t = Math.floor(trade.ts / 1000);
  let bar = h.seconds.at(-1);
  if (!bar || t > bar.t) {
    bar = { t, o: trade.price, h: trade.price, l: trade.price, c: trade.price, v: 0 };
    h.seconds.push(bar);
    if (h.seconds.length > MAX_CANDLES) h.seconds.shift();
  }
  bar.h = Math.max(bar.h, trade.price);
  bar.l = Math.min(bar.l, trade.price);
  bar.c = trade.price;
  bar.v += trade.quantity;
  h.high = Math.max(h.high ?? trade.price, trade.price);
  h.low = Math.min(h.low ?? trade.price, trade.price);
}

export function createStore() {
  const state = {
    ready: false,
    connected: false,
    instruments: [],
    books: {},
    history: {},
    orders: new Map(),
    portfolio: null,
    simulator: null,
    stats: null,
    selected: null,
  };
  const dirty = new Set();
  const listeners = { trade: [], order: [], reset: [] };
  const emit = (name, value) => listeners[name].forEach((fn) => fn(value));
  const mark = (...keys) => keys.forEach((k) => dirty.add(k));

  function addTrade(trade, live) {
    const h = state.history[trade.symbol];
    // Trade ids count up per symbol, so anything not newer is a repeat.
    if (!h || trade.id <= h.lastId) return;
    h.lastId = trade.id;
    addToCandles(h, trade);
    h.trades.push(trade);
    if (h.trades.length > MAX_CHART_TRADES) h.trades.splice(0, 500);
    h.tape.push(trade);
    if (h.tape.length > MAX_TAPE) h.tape.shift();
    h.spark.push(trade.price);
    if (h.spark.length > MAX_SPARK) h.spark.shift();
    if (live) emit('trade', trade);
    mark('tape', 'header');
  }

  function trimClosed() {
    let closed = 0;
    for (const order of state.orders.values()) if (!isOpen(order)) closed++;
    for (const [id, order] of state.orders) {
      if (closed <= MAX_CLOSED) break;
      if (!isOpen(order)) {
        state.orders.delete(id);
        closed--;
      }
    }
  }

  function takeSections(data) {
    for (const key of ['portfolio', 'simulator', 'stats']) {
      if (data[key]) {
        state[key] = data[key];
        mark(key);
      }
    }
  }

  return {
    state,
    dirty,
    on: (name, fn) => listeners[name].push(fn),

    snapshot(data) {
      state.instruments = data.instruments;
      state.books = data.books || {};
      // Keep what was recorded across a reconnect, unless the server restarted
      // (its trade ids start again from 1).
      const newest = new Map((data.trades || []).map((t) => [t.symbol, t.id]));
      state.history = Object.fromEntries(data.instruments.map(({ symbol }) => {
        const old = state.history[symbol];
        return [symbol, old && newest.get(symbol) >= old.lastId ? old : newHistory()];
      }));
      state.orders = new Map((data.orders || []).map((o) => [o.order_id, o]));
      if (!data.instruments.some((i) => i.symbol === state.selected)) {
        state.selected = data.instruments[0]?.symbol ?? null;
      }
      (data.trades || []).forEach((t) => addTrade(t, false));
      state.ready = true;
      takeSections(data);
      mark('instruments', 'header', 'book', 'tape', 'orders');
      emit('reset');
    },

    update(data) {
      if (data.books) {
        Object.assign(state.books, data.books);
        mark('header', 'book');
      }
      (data.trades || []).forEach((t) => addTrade(t, true));
      if (data.orders) {
        for (const order of data.orders) {
          state.orders.set(order.order_id, order);
          emit('order', order);
        }
        trimClosed();
        mark('orders');
      }
      takeSections(data);
    },

    setConnected(connected) {
      state.connected = connected;
      mark('connection');
    },

    select(symbol) {
      if (symbol === state.selected || !state.history[symbol]) return;
      state.selected = symbol;
      mark('header', 'book', 'tape', 'selection');
    },

    instrument(symbol = state.selected) {
      return state.instruments.find((i) => i.symbol === symbol);
    },

    /** Records every book into the current time slot; does nothing while offline. */
    sample(now) {
      if (!state.connected || !state.ready) return;
      const slot = Math.floor(now / SLOT_MS);
      for (const [symbol, h] of Object.entries(state.history)) {
        const book = state.books[symbol];
        if (!book) continue;
        let column = h.columns[slot % SLOTS];
        if (column?.slot !== slot) {
          if (h.lastSlot !== null && slot - h.lastSlot <= GAP_FILL_SLOTS) {
            const prev = h.columns[h.lastSlot % SLOTS];
            for (let s = h.lastSlot + 1; s < slot; s++) h.columns[s % SLOTS] = { ...prev, slot: s };
          }
          column = h.columns[slot % SLOTS] = { slot, seq: null, bids: new Map(), asks: new Map(), bid: null, ask: null };
        }
        mergeBook(column, book);
        h.firstSlot ??= slot;
        h.lastSlot = slot;
      }
    },
  };
}
