// Runs before first paint so a saved light theme does not flash dark.
try {
  if (localStorage.getItem('theme') === '"light"') document.documentElement.dataset.theme = 'light';
} catch { /* storage can be blocked; dark is the default anyway */ }
