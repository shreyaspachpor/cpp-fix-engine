// Wires the stream to the views and runs the single render loop.
import { createStore, SAMPLE_MS } from './store.js';
import { connectStream } from './stream.js';
import { createTheme } from './theme.js';
import { createChart } from './chart.js';
import { createBook } from './book.js';
import { createHeader } from './header.js';
import { createTicket } from './ticket.js';
import { createAccount } from './account.js';
import { createBlotter } from './blotter.js';
import { createTape } from './tape.js';
import { createStatus } from './status.js';
import { installKeys } from './keys.js';
import { installSplitters } from './splitters.js';

const $ = (id) => document.getElementById(id);

const store = createStore();
const announce = (text) => ($('announcer').textContent = text);
installSplitters();

const theme = createTheme($('theme'), () => {
  chart.restyle();
  store.dirty.add('header');
});
const ticket = createTicket({ store, announce });
const onPick = (price) => ticket.pick(price);
const chart = createChart({ store, theme, onPick });
const book = createBook({ store, onPick });
const header = createHeader({ store, theme });
const account = createAccount({ store });
const blotter = createBlotter({ store, announce });
const tape = createTape({ store });
const status = createStatus({ store, announce });
installKeys({ store, ticket });

store.on('trade', (trade) => book.flash(trade));
store.on('order', (order) => ticket.follow(order));
store.on('reset', () => chart.reset());

connectStream('/api/stream', {
  onSnapshot: (data) => store.snapshot(data),
  onUpdate: (data) => store.update(data),
  onState: (connected) => store.setConnected(connected),
});

setInterval(() => store.sample(Date.now()), SAMPLE_MS);

// Order matters: instruments must exist before anything that looks them up.
function renderDirty() {
  const d = store.dirty;
  if (!d.size) return;
  const any = (...keys) => keys.some((k) => d.has(k));
  if (d.has('connection')) status.connection();
  if (store.state.ready) {
    if (d.has('instruments')) header.build();
    if (d.has('selection')) {
      chart.reset();
      ticket.symbolChanged();
    }
    if (d.has('header')) header.render();
    if (d.has('portfolio')) account();
    if (d.has('portfolio')) blotter.renderPositions();
    if (any('orders', 'connection')) blotter.renderOrders();
    if (any('book', 'orders', 'selection', 'instruments')) book.render();
    if (any('tape', 'selection')) tape();
    if (d.has('stats')) status.stats();
    if (d.has('simulator')) status.simulator();
  }
  if (any('book', 'connection', 'selection', 'portfolio')) ticket.render();
  d.clear();
}

let previous = performance.now();

function frame(time) {
  const dt = Math.min(100, time - previous);
  previous = time;
  renderDirty();
  if (store.state.ready) chart.draw(Date.now(), dt, book.summary());
  requestAnimationFrame(frame);
}

// Canvas text drawn before the font arrived needs one more pass.
document.fonts.ready.then(() => store.dirty.add('header'));
requestAnimationFrame(frame);
