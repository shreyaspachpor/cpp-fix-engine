// Dark by default with a light option. Canvas colours come from the CSS variables.
import { save } from './prefs.js';

const NAMES = ['surface', 'ink', 'ink-2', 'rule', 'control', 'buy', 'sell', 'buy-fill', 'sell-fill', 'on-fill', 'heat', 'heat-min', 'heat-mid', 'heat-max', 'buy-text', 'sell-text'];

export function createTheme(button, onChange) {
  const theme = {};
  const root = document.documentElement;

  function read() {
    const css = getComputedStyle(root);
    for (const name of NAMES) theme[name] = css.getPropertyValue(`--${name}`).trim();
    theme.font = getComputedStyle(document.body).fontFamily;
    const next = `Switch to ${root.dataset.theme === 'light' ? 'dark' : 'light'} theme`;
    button.setAttribute('aria-label', next);
    button.title = next;
  }

  button.addEventListener('click', () => {
    if (root.dataset.theme === 'light') delete root.dataset.theme;
    else root.dataset.theme = 'light';
    save('theme', root.dataset.theme ?? 'dark');
    read();
    onChange();
  });
  read();
  return theme;
}

export const reducedMotion = matchMedia('(prefers-reduced-motion: reduce)');
