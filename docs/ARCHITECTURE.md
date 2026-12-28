# Architecture

This document explains how the exchange works and why each part is built the way it is.
Message formats are in [PROTOCOLS.md](PROTOCOLS.md).

1. [The system at a glance](#1-the-system-at-a-glance)
2. [Life of an order](#2-life-of-an-order)
3. [Matching](#3-matching)
4. [Risk](#4-risk)
5. [Concurrency](#5-concurrency)
6. [Delivering events](#6-delivering-events)
7. [Journal and recovery](#7-journal-and-recovery)
8. [Design decisions](#8-design-decisions)
9. [Known limits](#9-known-limits)
10. [Source layout](#10-source-layout)

## 1. The system at a glance

Everything runs in one process, `exchange_server`. Requests enter at the top, the
`Exchange` decides what happens, and events leave at the bottom. Each gateway appears twice
because it handles both directions.

```mermaid
flowchart TD
    fixc["FIX clients"] -->|"TCP 5001"| fixin["FixGateway"]
    browser["Browser"] -->|"HTTP 8080"| webin["WebGateway"]
    fixin --> core["Exchange<br/>risk checks, then one order book per symbol"]
    webin --> core
    sim["MarketSimulator"] --> core
    core -->|"events"| disp["EventDispatcher<br/>queue and thread"]
    core -->|"accepted commands"| journal[("Journal")]
    disp --> fixout["FixGateway"] -->|"reports, market data"| fixc2["FIX clients"]
    disp --> webout["WebGateway"] -->|"live stream"| browser2["Browser"]
```

| Part | Responsibility | Does not know about |
|---|---|---|
| `OrderBook` | Price-time matching for one symbol | Accounts' limits, threads, networks |
| `CashMarketRiskEngine` | Decides whether an order fits the limits | Books, locks |
| `Exchange` | Locking, order and account state, IDs, events | FIX, HTTP |
| `Journal` | Records accepted commands and reads them back | What the commands mean |
| `EventDispatcher` | Moves events off the matching path | Who receives them |
| `FixGateway`, `WebGateway` | Translate between a protocol and the `Exchange` | Each other |
| `MarketSimulator` | Trades through the same public interface as any client | Exchange internals |

The gateways depend on the engine and never the reverse. That is why the engine can be
tested and benchmarked with no network, and built without QuickFIX.

## 2. Life of an order

All of this happens on the thread that submitted the order, before `submit` returns.

```mermaid
flowchart TD
    start(["New order"]) --> known{"Known symbol?"}
    known -- no --> reject["Send Rejected<br/>with the reason"]
    known -- yes --> lock["Lock the symbol"]
    lock --> valid{"Quantity and price valid,<br/>ClOrdID unused?"}
    valid -- no --> reject
    valid -- yes --> risk{"Within the account's<br/>risk limits?"}
    risk -- no --> reject
    risk -- yes --> reserve["Reserve the open quantity<br/>on the account"]
    reserve --> log["Append the command<br/>to the journal"]
    log --> ack["Send New"]
    ack --> match["Match against the book"]
    match --> left{"Quantity left?"}
    left -- no --> done(["Filled"])
    left -- "yes, Day limit order" --> rest(["Rests in the book"])
    left -- "yes, anything else" --> cancel(["Remainder cancelled"])
```

The ClOrdID, risk and reserve steps run under the account's lock as one unit. If the check and the
reservation were separate, two orders sent at the same moment on different symbols could
both pass against the same free margin.

An order then moves through these states:

```mermaid
flowchart LR
    req["Request"] -- accepted --> new["New"]
    req -- refused --> rejected(["Rejected"])
    new -- "part traded" --> part["PartiallyFilled"]
    new -- "all traded" --> filled(["Filled"])
    part -- "rest traded" --> filled
    new -- cancelled --> cancelled(["Cancelled"])
    part -- cancelled --> cancelled
```

Rounded states are final. A replace changes an open order's price or quantity without changing its state. A refused
replace leaves the original untouched.

## 3. Matching

```mermaid
flowchart TD
    in(["Incoming order"]) --> fok{"Fill-or-kill?"}
    fok -- yes --> can{"Fillable in full, without<br/>meeting its own account?"}
    can -- no --> cancelall(["Cancel all of it"])
    can -- yes --> more
    fok -- no --> more{"Quantity left, and best<br/>opposite price acceptable?"}
    more -- no --> finish(["Rest or cancel<br/>the remainder"])
    more -- yes --> self{"Oldest order there is<br/>from the same account?"}
    self -- yes --> stp(["Cancel the remainder"])
    self -- no --> trade["Trade at the<br/>resting order's price"]
    trade --> more
```

**Data structure.** Each side is a sorted map from price to a level, and each level is a
linked list of orders, oldest first. A hash index maps an order ID to its place in the list.

| Operation | Cost | Why |
|---|---|---|
| Find the best price | O(1) | It is the first entry of the map |
| Add an order | O(log P) | P is the number of price levels |
| Match one resting order | O(1) | Always the front of the best level |
| Cancel | O(1), or O(log P) if it empties the level | The index points straight at the order |

**Order rules**

* **Price-time priority.** Better prices trade first, then older orders. The trade happens at
  the resting order's price, so the incoming order gets any improvement.
* **Market** orders match up to the circuit limit and never rest.
* **Immediate-or-cancel** keeps what it can fill and cancels the rest. **Fill-or-kill** fills
  completely or not at all.
* **Replace** takes the new total quantity, including shares already filled. Lowering only
  the quantity keeps the order's place in the queue. Any other change moves it to the back,
  since otherwise a client could hold a place cheaply and enlarge the order later.
* **ClOrdIDs** belong to an account and are used once, including the IDs of cancel requests.
  After a replace, the old ID still finds the order.
* An order belonging to another account is reported as "Unknown order", so a client cannot
  probe for other clients' orders.

## 4. Risk

Each account is judged on the worst position it could reach if its open orders filled. For
one symbol, with `pos` the current net position:

```
worst long  = max(0, pos + open buys)
worst short = max(0, open sells - pos)
worst case  = the larger of the two

exposure    = worst case x mark price
margin      = exposure x (VaR rate + ELM rate)
```

Exposure and margin are summed over all symbols. VaR and ELM are the two margin components
used in Indian cash markets. The mark price is the last trade, or the reference price before
the first one.

```mermaid
flowchart LR
    a["Circuit<br/>limits"] --> b["Order<br/>quantity"] --> c["Order<br/>value"] --> d{"Raises this symbol's<br/>worst case?"}
    d -- no --> ok(["Accept"])
    d -- yes --> e["Position"] --> f["Account<br/>exposure"] --> g["Margin"] --> ok
```

Any failed check refuses the order. An order that does not raise the worst case skips the
last three, so an account over its limit can always reduce its position.

Realised P&L uses average cost. A fill that crosses zero closes the old position and opens
the rest at the fill price.

## 5. Concurrency

```mermaid
flowchart TD
    t1["FIX client thread"] --> s1["RELIANCE<br/>lock, book, orders"]
    t2["HTTP worker"] --> s2["INFY<br/>lock, book, orders"]
    t3["Simulator"] --> s3["TCS<br/>lock, book, orders"]
    s1 --> acc["Account locks<br/>held briefly, one at a time"]
    s2 --> acc
    s3 --> acc
```

* **Same symbol:** requests run one after another, so there is a single true order of events.
* **Different symbols:** requests run in parallel.
* **No deadlock:** a thread takes a symbol lock and then an account lock, never the other way
  round, and never holds two of either kind.

The threads in the process:

| Thread | Work |
|---|---|
| One per FIX connection (QuickFIX) | Reads messages and runs the engine call |
| HTTP worker pool | Serves files and orders, writes the live streams |
| Simulator | Trades as the simulated market |
| Event dispatcher | Hands events to both gateways in order |
| One sender per FIX client | Writes to that client's connection |
| Web broadcaster | Builds one combined update at most every 50 ms |
| Journal writer | Writes commands to disk |

## 6. Delivering events

The engine produces events while it holds the symbol lock, so it must never wait for a
network. It only puts them in a queue.

```mermaid
sequenceDiagram
    participant C as Buyer
    participant E as Exchange
    participant D as Dispatcher
    participant G as FixGateway
    participant S as Seller
    C->>E: New order
    Note over E: Symbol locked: check,<br/>journal, match
    E-)D: Queue reports, trade, book change
    Note over E: Symbol unlocked
    D->>G: Deliver in order
    G-)C: ExecutionReport (own queue)
    G-)S: ExecutionReport (own queue)
```

**A slow FIX client** fills only its own queue. At 10,000 waiting messages it is
disconnected and can log on again.

**A slow browser** also has its own queue. The broadcaster merges everything that changed in
50 ms into one update, because a screen cannot show more than that usefully.

**Joining mid-stream without a gap.** Every book change carries a sequence number. A new FIX
subscriber gets a snapshot stamped with the current number, then only changes with a higher
one:

```mermaid
sequenceDiagram
    participant C as Client
    participant G as FixGateway
    participant E as Exchange
    C->>G: Subscribe to INFY
    G->>E: Read the book
    E-->>G: Snapshot, sequence 91
    G->>C: Snapshot (W)
    E-)G: Change 91
    Note over G: Already in the snapshot: skip
    E-)G: Change 92
    G->>C: Update (X)
```

## 7. Journal and recovery

With `--journal`, every accepted command is appended to a text file, one per line, each with
a CRC32 checksum. On restart the engine replays the commands to rebuild its state.

```mermaid
flowchart TD
    boot(["Server starts"]) --> open["Open the journal"]
    open --> tail{"Damaged record?"}
    tail -- yes --> cut["Move it and all after it<br/>to a .damaged file"]
    tail -- no --> replay
    cut --> replay["Replay each command<br/>through the matcher"]
    replay --> state["Books, orders and<br/>positions are back"]
    state --> go(["Accept new requests"])
```

Replay emits no events and skips the risk checks: the commands were already accepted, and
limits in the configuration may have changed since. Trade IDs come from a per-symbol counter,
so replay produces the same ones.

## 8. Design decisions

Each entry gives the choice, the reason, what else was possible, and what the choice costs.

### Engine

**One lock per symbol**
* **Why:** orders for one symbol must be processed in sequence anyway, and different symbols
  share nothing except accounts. The symbol is the natural line to split on.
* **Alternatives:** one global lock is simpler but limits the exchange to one core. A
  lock-free queue feeding one thread per symbol avoids lock contention, but adds a hand-off
  to every request and makes answering the caller asynchronous.
* **Cost:** a single very busy symbol cannot use more than one core.

**Shared counters split into stripes**
* **Why:** locks per symbol were not enough. In early measurements four threads were no faster
  than one, because every request updated the same few counters and the cores kept taking the
  cache line from each other. Statistics and the account map are now split 16 ways, with each
  part on its own cache line. Four threads now run 3.15 times as fast as one.
* **Cost:** reading a statistic means adding up 16 parts, which only happens for display.

**Integer prices**
* **Why:** decimal prices such as 0.05 have no exact floating-point form, so two equal prices
  could compare as different and create two levels. Prices are whole numbers of 0.01.
* **Alternatives:** a decimal library is exact but slower and one more dependency.
* **Cost:** prices are fixed at two decimals. Average prices, P&L and risk values use
  floating point, where a tiny rounding error does no harm.

**A sorted map of linked lists**
* **Why:** the best price is always first, and an order can be removed from the middle of a
  queue without moving the others. Cancels are the most common request on many markets.
* **Alternatives:** an array indexed by price is faster because it is contiguous in memory,
  but needs a bounded price range and more code. It is the first thing to change if latency
  mattered more than clarity.
* **Cost:** nodes are scattered in memory, so a deep book causes cache misses.

**Self-trade prevention cancels the incoming order**
* **Why:** an account trading with itself creates false volume. Cancelling the newer order
  leaves the queue as others see it unchanged.
* **Alternatives:** cancelling the resting order, or both. Venues commonly let the client choose.
* **Cost:** the client must resend if it wanted the new order to win.

**Risk checks before matching**
* **Why:** a trade cannot be undone, so an order must be proven affordable first. Open orders
  count, because otherwise many small orders could together exceed a limit that each one
  passes.
* **Alternatives:** checking after the trade is faster but only detects the problem.
* **Cost:** the check adds time to every order, and it loops over all symbols.

**The risk engine is an interface**
* **Why:** rules differ between markets, and tests can substitute simple ones. It receives
  plain numbers, so it needs no locks and is easy to test.
* **Cost:** one virtual call per order.

### Events and gateways

**Events go through a queue**
* **Why:** delivering directly would hold the symbol lock during network calls, and one slow
  client would stop trading for everyone. A single dispatcher thread also keeps events in order.
* **Alternatives:** a thread per receiver removes the shared step but adds a queue for each.
* **Cost:** clients hear about a trade slightly after it happens. The dispatcher's own queue
  has no size limit, so it relies on the gateways never blocking.

**Slow clients are disconnected**
* **Why:** the other choices are waiting, which hurts everyone, or dropping messages, which
  leaves the client with a wrong view and no warning. A disconnect is visible and recoverable.
* **Cost:** freeing a thread blocked inside QuickFIX needs its socket, which QuickFIX keeps
  private. `src/fix/fix_outbox.cpp` reaches it through an explicit template instantiation, so
  that file is tied to the pinned QuickFIX version. An accessor in QuickFIX would be cleaner.

**QuickFIX for the FIX session layer**
* **Why:** logon, heartbeats, sequence numbers and gap handling are intricate and well solved.
  The interesting work here is the exchange itself.
* **Alternatives:** writing the session layer gives full control and probably lower latency.
* **Cost:** a slow first build and some allocation per message. It also trusts its peers more
  than an open port allows, so the build applies a small patch, described next.

**A patch for QuickFIX's sockets**
* **Why:** fuzzing the FIX port showed that one bad logon could end the process, that a burst
  of connections could stop all further logons, and that a socket could be closed twice, which
  can cut off another client. None of this can be fixed from outside the library.
  `cmake/quickfix.patch` lists every fix, and the end-to-end tests attack the server in the
  same ways.
* **Alternatives:** a fork would hide the changes among QuickFIX's own code. A patch keeps them
  short enough to review.
* **Cost:** the patch has to be checked again whenever the pinned version changes.

**Server-sent events for the browser**
* **Why:** live data flows one way, from server to browser. Server-sent events do that over
  plain HTTP and browsers reconnect by themselves. Orders use ordinary POST requests, which
  give each one a clear answer.
* **Alternatives:** WebSockets carry both directions but need their own framing, reconnection
  and request matching.
* **Cost:** text only, and each open page occupies a server thread, so streams are capped at 16.

**The dashboard has no framework or build step**
* **Why:** it runs from a fresh clone with no Node installation. The charts redraw constantly
  and are drawn on canvas, where a component framework helps little.
* **Cost:** the page code manages its own updates.

**The dashboard listens on this machine only**
* **Why:** it has no login. The server binds to 127.0.0.1 by default and refuses order
  requests that come from other websites open in the same browser.

### Operations

**Journal commands, not results**
* **Why:** matching is deterministic, so the inputs are enough to rebuild everything. The log
  is small and there is no second copy of the state to disagree with the first.
* **Alternatives:** saving snapshots makes restarts faster. Logging every event is easier to
  audit but larger.
* **Cost:** restart time grows with the log, and a change to the matching rules could make an
  old log replay differently.

**The journal is written in the background**
* **Why:** waiting for the disk on each order would dominate its latency.
* **Alternatives:** a real venue copies commands to a second machine before acknowledging.
* **Cost:** a crash can lose the last few milliseconds of commands. A power cut can lose
  whatever the operating system had not written, because standard C++ has no way to force it.

**A text journal**
* **Why:** it can be read and debugged with ordinary tools.
* **Cost:** larger and slower to parse than a binary format.

**The simulator is an ordinary client**
* **Why:** it uses the same calls and risk checks as everyone else, so the demo exercises the
  real engine and nothing on screen is faked.

**One process**
* **Why:** it starts with one command, and an order reaches the engine by a function call.
* **Alternatives:** separate gateway processes isolate crashes and scale independently.
* **Cost:** a crash in any part stops all of it.

**Dependencies are pinned and fetched by CMake**
* **Why:** every machine builds the same versions, with nothing to install by hand on Linux
  or Windows.
* **Cost:** the first build needs the internet.

### Testing

**The order book is compared with a second, simple one**
* **Why:** hand-written cases only cover situations someone thought of. The model test sends
  random orders to the real book and to a slow, obviously correct version, and requires the
  same result.

**Tests over a real FIX connection**
* **Why:** the first version's worst bugs, such as reports sent to every client, sat between
  the parts, where unit tests do not look. Some of these tests are hostile: malformed logons,
  endless messages, silent connections and more connections than the server can hold.

**Sanitizers in CI**
* **Why:** data races and memory errors often pass ordinary tests. They run with FIX
  switched off, because QuickFIX itself triggers race reports that would hide ours.

## 9. Known limits

* There is one copy of the exchange and no failover.
* A FIX client is identified by its CompID alone. There are no passwords or encryption.
* A FIX resend request is answered with a gap fill, not the original messages.
* Closed orders and used ClOrdIDs stay in memory until a restart, because a reused ClOrdID has
  to be refused. The simulated market at normal speed uses about 200 MB an hour, mostly for the
  IDs of its constant re-quotes. A real venue clears them at the end of each trading day.
* Only accepted commands are journaled, so the ClOrdID of a refused request can be used again
  after a restart.
* There are no trading sessions, auctions or end-of-day processing. Day orders stay open
  until they are filled or cancelled.

## 10. Source layout

| Path | Contents |
|---|---|
| `include/`, `src/` | One folder per part: `common`, `matching`, `risk`, `exchange`, `journal`, `sim`, `web`, `fix` |
| `apps/` | `server_main.cpp`, `benchmark.cpp` |
| `clients/` | Python FIX library, terminal client and scripted demo |
| `web/` | Dashboard: HTML, CSS and JavaScript |
| `tests/` | `unit` (GoogleTest) and `e2e` (Python over a real FIX connection) |

**Where to start reading:** `include/exchange/exchange.h` for the interface,
`src/matching/order_book.cpp` for matching, then `submit` in `src/exchange/exchange.cpp`,
which follows the flowchart in section 2 step by step.
