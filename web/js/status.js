// Connection state, engine statistics and simulator controls.
import { setSimulator } from './api.js';
import { fmtQty, setText } from './format.js';

export function createStatus({ store, announce }) {
  const $ = (id) => document.getElementById(id);
  const pause = $('sim-pause');
  const speed = $('sim-speed');
  let wasConnected = null;
  let everConnected = false;

  async function change(settings) {
    const reply = await setSimulator(settings);
    if (!reply.accepted && reply.text) announce(reply.text);
  }
  pause.addEventListener('click', () => change({ paused: !store.state.simulator.paused }));
  speed.addEventListener('change', () => change({ speed: Number(speed.value) }));

  return {
    connection() {
      const { connected } = store.state;
      const label = connected ? 'Connected' : everConnected ? 'Reconnecting' : 'Connecting';
      document.body.classList.toggle('offline', !connected);
      document.body.classList.toggle('stale', !connected && everConnected);
      setText($('conn'), label);
      pause.disabled = speed.disabled = !connected;
      if (connected !== wasConnected) {
        if (everConnected) announce(connected ? 'Connection restored.' : 'Connection lost. Reconnecting.');
        wasConnected = connected;
      }
      everConnected ||= connected;
    },

    stats() {
      const s = store.state.stats;
      if (!s) return;
      const micros = (v) => `${v.toFixed(1)} \u00b5s`;
      setText($('s-rps'), fmtQty(s.requests_per_sec));
      setText($('s-p50'), micros(s.p50_us));
      setText($('s-p99'), micros(s.p99_us));
    },

    simulator() {
      const sim = store.state.simulator;
      $('sim').hidden = !sim?.available;
      if (!sim?.available) return;
      setText(pause, sim.paused ? 'Resume market' : 'Pause market');
      if (![...speed.options].some((o) => Number(o.value) === sim.speed)) {
        speed.add(new Option(`${sim.speed}\u00d7`, String(sim.speed)));
      }
      if (document.activeElement !== speed) speed.value = String(sim.speed);
    },
  };
}
