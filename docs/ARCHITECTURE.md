# Architecture

One process, `exchange_server`, contains the matching engine and two gateways:
FIX 4.2 for trading clients and HTTP for the browser dashboard.

```
 FIX clients ──TCP 5001──► FixGateway ─┐                      ┌─► FixGateway  (reports, market data)
                                       ├─► Exchange ─► EventDispatcher
 Browser ─────HTTP 8080──► WebGateway ─┤      │               └─► WebGateway  (SSE stream)
 MarketSimulator ──────────────────────┘      └─► Journal ─► disk
```

## Request path

`Exchange` splits work by symbol. Each symbol is a shard with a lock, an
`OrderBook` and its orders. Requests for one symbol are serialised; requests for
different symbols run in parallel. Steps for a new order, on the caller's thread:

1. Validate: symbol, quantity in `[1, kMaxQuantity]`, positive price on the tick
   grid, ClOrdID never used before by this account.
2. Take the symbol lock.
3. Take the account lock, project the worst case, run the risk engine, reserve
   the open quantity, release the account lock.
4. Append the accepted command to the journal.
5. Match, update orders and positions, emit events in order.

Lock order is symbol, then account. At most one account lock is held at a time.
Counters, latency histograms and the account map are striped, and execution IDs are allotted
per symbol, so symbols share almost no written cache lines.
Listener callbacks run under the symbol lock, so `EventDispatcher` only queues them.
Gateways do their network I/O on the dispatcher thread.

## Order semantics

* **Price-time priority.** Trades execute at the resting order's price.
* **Market** orders match up to the circuit limit and never rest, whatever their
  time in force (Day is treated as IOC). Risk values them at the mark price: the
  last trade, or the reference price before the first trade.
* **IOC** cancels its unfilled remainder. **FOK** fills in full or cancels in full.
* **Self-trade prevention.** When the next match would be against the same account,
  the rest of the incoming order is cancelled. Fills already made stand. A FOK that
  would hit its own account's order before filling is cancelled in full.
* **Replace** quantity is the new total, including filled shares, and must exceed
  the filled quantity. Same price and lower quantity keeps time priority; anything
  else loses it. A refused replace leaves the original order untouched.
* **ClOrdIDs** are scoped to an account. A successful replace moves the order to the
  new ClOrdID; the old one still resolves to the order. IDs of cancel requests are
  also consumed.
* Refused requests use up their ClOrdID too, until a restart: only accepted commands are
  journaled.
* An order belonging to another account is reported as "Unknown order".

### Events, in order

| Request | Events |
|---|---|
| New, accepted | `New` with cum 0, leaves = order quantity. For each fill: taker `Trade`, maker `Trade`, `TradePrint`, `BookDelta` for the maker's level. Then `Cancelled` if a remainder was removed, or `BookDelta` if it rested |
| New, refused | `Rejected` with a reason |
| Cancel | `Cancelled` with `cl_ord_id` = the request's ID and `orig_cl_ord_id` = the order's previous ID, then `BookDelta` |
| Replace | `Replaced` with both IDs, `BookDelta` for the old level if it changed, then as for a new order after its `New` report |
| Cancel/replace, refused | `CancelReject` |

`cum_qty`, `leaves_qty` and `avg_px` in each report are the values immediately after
that fill. `leaves_qty` is 0 once an order is closed.

## Risk

For every symbol the account touches, with `pos` the net position:

* worst-case long = `max(0, pos + open buys)`, worst-case short = `max(0, open sells - pos)`
* worst case = the larger of the two
* exposure = worst case x mark price; margin = exposure x (VaR + ELM rate)

The order under test is added to the open quantity first. For a replace, the order size
limits apply to the new unfilled quantity. Position, account
exposure and margin limits apply only if the order raises that symbol's worst case,
so an account over its limit can always reduce. Checks run in this order: circuit
limits (limit orders), order quantity, order notional, position, account notional,
margin. A limit of 0 is off.

Realised P&L uses average cost. A fill that crosses zero closes the old position and
opens the rest at the fill price.

## Journal and recovery

Accepted commands are appended as text records, one per line, with a CRC32. On
start, `Exchange::recover` replays them with risk checks off. Trade IDs come from a
per-symbol counter, so replay reproduces the same books, orders, positions and trade
IDs. Replay stops at the first damaged record.

A damaged tail is cut off when the file is next opened, with the removed bytes kept in
`<path>.damaged`.

Trade-off: a background thread writes the log, so matching never waits for the disk. A
process crash can lose the last few milliseconds of commands, and a power cut anything the
operating system had not written yet, because standard C++ has no fsync. A production venue
would replicate the command stream before acknowledging.

## FIX 4.2 interface

`HeartBtInt` is chosen by the client. The account is the client's CompID.

| In | Notes |
|---|---|
| `D` NewOrderSingle | 40 = 1 or 2; 59 = 0, 3 or 4 (absent means Day); 44 required for limit orders |
| `F` OrderCancelRequest | |
| `G` OrderCancelReplaceRequest | |
| `V` MarketDataRequest | 263 = 0 snapshot, 1 subscribe, 2 unsubscribe; 264 = depth, 0 for full, applied to both W and X; at most 64 subscriptions per session; 267/269 entry types are read but bids, offers and trades are always sent; several 146/55 symbols allowed |

| Out | Notes |
|---|---|
| `8` ExecutionReport | To the owner only. 150: 0 new, 1 partial fill, 2 fill, 4 cancelled, 5 replaced, 8 rejected. Carries 32/31 on fills, 6 as the true average price, 41 on cancel and replace, 58 with the reason |
| `9` OrderCancelReject | 434 = 1 cancel, 2 replace; 102 = 0 too late, 1 unknown order, 2 other |
| `W` snapshot | One per symbol: 262, 55, 268 group of 269/270/271/346, then 269=2 with the last trade if any |
| `X` incremental | 279 = 0 new level, 1 changed level, 2 deleted level; 269 = 0 bid, 1 offer, 2 trade; 55, 270, 271 |
| `Y` MarketDataRequestReject | Unknown symbol or bad request |

After a subscription the client gets `W`, then `X` only for later changes.

Each session has its own outbound thread and a queue of 10,000 messages. A client whose
queue overflows is disconnected and can log on again. Freeing a thread that is blocked in
QuickFIX's send needs the socket, which QuickFIX keeps private, so `src/fix/fix_outbox.cpp`
reads it through an explicit template instantiation. That ties the file to the pinned
QuickFIX commit; the clean alternative is an upstream patch.

## HTTP interface

Bound to 127.0.0.1 by default. Prices are JSON numbers in currency units. POST
bodies are `application/json`; other content types get 415, and a foreign `Origin` or,
on loopback, an unexpected `Host` gets 403.

* `GET /` and other paths: files from `web/`.
* `GET /api/stream`: server-sent events. First `event: snapshot`, then `event: update`
  at most every 50 ms and only when something changed, with a `: ping` comment every 10 s
  when idle.
* `POST /api/orders` `{symbol, side: "BUY"|"SELL", type: "LIMIT"|"MARKET", tif: "DAY"|"IOC"|"FOK", price, quantity}`
* `POST /api/orders/cancel` `{cl_ord_id}`
* `POST /api/orders/replace` `{cl_ord_id, price, quantity}`
* `POST /api/simulator` `{paused?: bool, speed?: number}`

The simulator endpoint answers 200 `{accepted, available, paused, speed}`, or 422 when the
server runs without a simulator.

Order endpoints answer 200 `{accepted: true, cl_ord_id, order_id}`, 422
`{accepted: false, text}` when refused, and 400 `{accepted: false, text}` for a malformed body.
The server assigns ClOrdIDs, `WEB-1`, `WEB-2` and so on, skipping any already used.

`snapshot` data:

```json
{
  "account": "WEB",
  "instruments": [{"symbol": "INFY", "tick_size": 0.05, "reference_price": 1500.0, "lower_circuit": 1350.0, "upper_circuit": 1650.0}],
  "books": {"INFY": {"seq": 91, "bids": [[1499.95, 120, 3]], "asks": [[1500.05, 80, 1]], "last": 1500.0, "volume": 5300}},
  "trades": [{"id": 7, "symbol": "INFY", "price": 1500.0, "quantity": 40, "side": "BUY", "ts": 1767000000000}],
  "orders": [{"cl_ord_id": "WEB-1", "order_id": 12, "symbol": "INFY", "side": "BUY", "type": "LIMIT", "tif": "DAY", "status": "NEW", "price": 1499.0, "quantity": 100, "filled": 0, "leaves": 100, "avg_px": 0.0, "text": "", "ts": 1767000000000}],
  "portfolio": {"positions": [{"symbol": "INFY", "net_qty": 100, "avg_cost": 1499.0, "mark": 1500.0, "realized": 0.0, "unrealized": 100.0}], "realized": 0.0, "unrealized": 100.0, "exposure": 150000.0, "margin_used": 24000.0, "margin_available": 4976000.0},
  "simulator": {"available": true, "paused": false, "speed": 1.0},
  "stats": {"orders": 1000, "cancels": 400, "replaces": 0, "rejects": 1, "trades": 320, "requests_per_sec": 118.0, "p50_us": 1.9, "p99_us": 9.4}
}
```

Book levels are `[price, quantity, order count]`, best first, up to 50 a side. `trades` holds the
latest 400 of each symbol, oldest first. `orders` holds the account's open orders and
its latest 50 closed ones, keyed by `order_id`, oldest first. An `update` has the same shape
but omits unchanged keys. In an update, `books` has only the changed symbols, each complete;
`trades` has only new trades; `orders` has only changed orders. `stats` is sent every 500 ms.
Trade and order `ts` values are epoch milliseconds; `side` on a trade is the aggressor.

## Source layout

| Path | Contents |
|---|---|
| `include/`, `src/` | `common`, `matching`, `risk`, `exchange`, `journal`, `sim`, `web`, `fix` |
| `apps/` | `server_main.cpp`, `benchmark.cpp` |
| `clients/` | Python FIX library, terminal client and scripted demo, standard library only |
| `web/` | Dashboard, plain HTML, CSS and JavaScript with no build step |
| `tests/` | `unit` (GoogleTest) and `e2e` (Python over a real FIX connection) |
