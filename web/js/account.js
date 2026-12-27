// The two account figures worth keeping in view: total profit and loss, and margin.
import { fmtSignedMoney, fmtMoneyWhole, trend, setText, setClass } from './format.js';

export function createAccount({ store }) {
  const pnl = document.getElementById('a-pnl');
  const margin = document.getElementById('a-margin');

  return function render() {
    const p = store.state.portfolio;
    if (!p) return;
    const total = p.realized + p.unrealized;
    setText(pnl, fmtSignedMoney(total));
    setClass(pnl, trend(total));
    setText(margin, fmtMoneyWhole(p.margin_available));
  };
}
