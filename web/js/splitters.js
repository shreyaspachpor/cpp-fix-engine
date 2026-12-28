// Draggable dividers between the docked panels. Sizes are remembered.
import { load, save } from './prefs.js';

const KEY_STEP = 16;
// Which CSS variable each divider drives, and its limits in pixels.
const PANELS = {
  '--book-w': { min: 232, max: 420, axis: 'x' },
  '--ticket-w': { min: 264, max: 400, axis: 'x' },
  '--blotter-h': { min: 108, max: 460, axis: 'y' },
};

export function installSplitters() {
  const root = document.documentElement;
  const sizes = load('panels', {});

  function set(name, value) {
    const { min, max, axis } = PANELS[name];
    const limit = axis === 'y' ? Math.min(max, window.innerHeight - 380) : max;
    sizes[name] = Math.round(Math.max(min, Math.min(limit, value)));
    root.style.setProperty(name, `${sizes[name]}px`);
  }

  for (const name of Object.keys(sizes)) if (PANELS[name]) set(name, sizes[name]);

  for (const bar of document.querySelectorAll('[data-resize]')) {
    const name = bar.dataset.resize;
    const { axis } = PANELS[name];
    const panel = document.getElementById(bar.getAttribute('aria-controls'));
    const current = () => (axis === 'x' ? panel.offsetWidth : panel.offsetHeight);
    // A focusable separator has to report its position to assistive technology.
    bar.setAttribute('aria-valuemin', String(PANELS[name].min));
    bar.setAttribute('aria-valuemax', String(PANELS[name].max));
    new ResizeObserver(() => bar.setAttribute('aria-valuenow', String(current()))).observe(panel);

    bar.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      bar.setPointerCapture(e.pointerId);
      const start = axis === 'x' ? e.clientX : e.clientY;
      const size = current();
      const move = (m) => set(name, size + start - (axis === 'x' ? m.clientX : m.clientY));
      const up = () => {
        bar.removeEventListener('pointermove', move);
        save('panels', sizes);
      };
      bar.addEventListener('pointermove', move);
      bar.addEventListener('lostpointercapture', up, { once: true });
    });

    bar.addEventListener('keydown', (e) => {
      const grow = axis === 'x' ? { ArrowLeft: 1, ArrowRight: -1 } : { ArrowUp: 1, ArrowDown: -1 };
      if (!grow[e.key]) return;
      e.preventDefault();
      set(name, current() + grow[e.key] * KEY_STEP);
      save('panels', sizes);
    });

    bar.addEventListener('dblclick', () => {
      delete sizes[name];
      root.style.removeProperty(name);
      save('panels', sizes);
    });
  }
}
