// Server-sent events with our own retry, so a refused connection is retried too.
const MAX_DELAY_MS = 4000;

export function connectStream(url, { onSnapshot, onUpdate, onState }) {
  let delay = 500;

  function open() {
    const source = new EventSource(url);
    source.addEventListener('snapshot', (e) => {
      delay = 500;
      onSnapshot(JSON.parse(e.data));
      onState(true);
    });
    source.addEventListener('update', (e) => onUpdate(JSON.parse(e.data)));
    source.addEventListener('error', () => {
      onState(false);
      source.close();
      setTimeout(open, delay);
      delay = Math.min(delay * 2, MAX_DELAY_MS);
    });
  }

  open();
}
