// The heatmap's price axis. Prices are grouped into rows of whole ticks;
// `center` is a fractional row that eases after the market.
import { reducedMotion } from './theme.js';

const STEPS = [1, 2, 4, 5, 10, 20, 50, 100, 200, 500, 1000];
const EASE_MS = 220;
const TICKS_IN_VIEW = 70; // one row per tick unless the price path needs more

export function createScale() {
  return {
    height: 0,
    rowHeight: 16,
    ticks: 1, // ticks per row
    tickPaise: 5,
    center: null,
    goal: null,

    get rows() {
      return this.height / this.rowHeight;
    },
    /** Price as a fractional row number. */
    position(price) {
      return Math.round(price * 100) / (this.tickPaise * this.ticks);
    },
    /** Row holding a price. Bids round down and asks up, so no row overstates either. */
    bucket(price, round = Math.round) {
      return round(this.position(price));
    },
    price(bucket) {
      return (bucket * this.ticks * this.tickPaise) / 100;
    },
    /** Pixel y of the middle of a row. */
    y(bucket) {
      return this.height / 2 - (bucket - this.center) * this.rowHeight;
    },
    yOfPrice(price) {
      return this.y(this.position(price));
    },
    bucketAt(y) {
      return Math.round(this.center + (this.height / 2 - y) / this.rowHeight);
    },

    // Rows are thin so that the plot shows the depth of the book, not a dozen prices.
    setHeight(height) {
      this.height = height;
      this.rowHeight = Math.max(5, Math.min(14, height / TICKS_IN_VIEW));
    },

    reset() {
      this.center = null;
      this.ticks = 1;
    },

    /**
     * `travel` is the lowest bid and highest ask over the time on screen, so the
     * axis keeps the whole price path in view and not only the current book.
     */
    update(book, instrument, travel, dt) {
      if (!book || !instrument || this.height <= 0) return;
      this.tickPaise = Math.round(instrument.tick_size * 100);
      const bid = book.bids[0]?.[0];
      const ask = book.asks[0]?.[0];
      const mid = bid && ask ? (bid + ask) / 2 : bid || ask || book.last || instrument.reference_price;
      // A little room beyond the path, so it never runs along the edge.
      const room = (this.tickPaise * 10) / 100;
      const low = Math.min(mid, travel?.low ?? mid) - room;
      const high = Math.max(mid, travel?.high ?? mid) + room;
      this.fitTicks(Math.round((high - low) * 100) / this.tickPaise);
      const target = this.position((low + high) / 2);
      if (this.center === null) {
        this.center = this.goal = Math.round(target);
        return;
      }
      // A dead band keeps the axis still while the price only wobbles.
      if (Math.abs(target - this.goal) > Math.max(2, this.rows * 0.08)) this.goal = Math.round(target);
      const k = reducedMotion.matches ? 1 : 1 - Math.exp(-dt / EASE_MS);
      this.center += (this.goal - this.center) * k;
      if (Math.abs(this.goal - this.center) < 0.002) this.center = this.goal;
    },

    // Widen rows only when the span stops fitting, and narrow them only when there
    // is plenty of room, so the grouping does not flip back and forth.
    fitTicks(span) {
      if (!(span > 0)) return;
      let i = Math.max(0, STEPS.indexOf(this.ticks));
      while (i < STEPS.length - 1 && span / STEPS[i] > this.rows) i++;
      while (i > 0 && span / STEPS[i - 1] < this.rows * 0.85) i--;
      if (STEPS[i] === this.ticks) return;
      if (this.center !== null) {
        const ratio = this.ticks / STEPS[i];
        this.center *= ratio;
        this.goal = Math.round(this.goal * ratio);
      }
      this.ticks = STEPS[i];
    },
  };
}
