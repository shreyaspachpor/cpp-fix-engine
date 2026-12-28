// Order and simulator requests. Always resolves to {accepted, text, ...}.
async function post(path, body) {
  try {
    const res = await fetch(path, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body),
      signal: AbortSignal.timeout(8000),
    });
    const data = await res.json().catch(() => ({}));
    if (res.ok) return { accepted: true, ...data };
    return { accepted: false, text: data.text || `The server refused the request (${res.status}).` };
  } catch {
    return { accepted: false, text: 'No reply from the server. Check your open orders before retrying.' };
  }
}

export const submitOrder = (order) => post('/api/orders', order);
export const cancelOrder = (clOrdId) => post('/api/orders/cancel', { cl_ord_id: clOrdId });
export const replaceOrder = (clOrdId, price, quantity) =>
  post('/api/orders/replace', { cl_ord_id: clOrdId, price, quantity });
export const setSimulator = (settings) => post('/api/simulator', settings);
