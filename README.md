# FIX trading exchange

A working stock exchange in C++17: a multi-symbol matching engine with pre-trade risk
checks, a FIX 4.2 gateway for trading clients, and a live trading terminal in the browser.
It is one program with no services to install. It is tested on Linux. On Windows, the engine,
simulator and dashboard server pass their tests when built with MinGW and run under Wine; the
Visual Studio build, which adds FIX, has not been verified yet.

![The trading terminal with a simulated market](docs/images/terminal.png)

## Run it

You need CMake 3.16+, Git and a C++17 compiler (GCC, Clang or Visual Studio 2022). CMake
downloads and builds everything else. The first build takes a few minutes, mostly QuickFIX.

```
scripts/run_demo.sh        # Linux
scripts\run_demo.bat       # Windows
```

This builds the server, starts it with a simulated market and opens
<http://127.0.0.1:8080>. With Docker instead:

```
docker build -t fix-exchange .
docker run --rm -p 127.0.0.1:8080:8080 -p 127.0.0.1:5001:5001 fix-exchange
```

## See it work over FIX

With the server running, in a second terminal (Python 3.9+, nothing to install):

```
python clients/demo.py --pause      # guided tour, checks every step
python clients/terminal.py CLIENT1  # trade by hand; open more as CLIENT, CLIENT2, CLIENT3
```

The tour uses two FIX sessions to show a partial fill, a multi-level sweep with its average
price, replace, cancel, a risk refusal, fill-or-kill, self-trade prevention and one client
failing to cancel another's order.

## What it does

* **Matching:** price-time priority; limit and market orders; day, immediate-or-cancel and
  fill-or-kill; replace that keeps queue priority when only the size goes down; self-trade
  prevention.
* **Risk before matching:** circuit limits, order size and value, position limit, account
  exposure and VaR + ELM margin, all counting open orders.
* **FIX 4.2:** orders, cancels, replaces, private execution reports, and market data as a
  snapshot plus incremental updates with no gap between them.
* **Accounts:** live positions, average cost, realised and unrealised P&L.
* **Recovery:** a checksummed command journal rebuilds books, orders and positions after a
  restart (`--journal exchange.journal`).
* **Trading terminal:** a heatmap of resting orders over time, candles with volume, the order
  book, an order ticket, and open orders, history and positions. Orders can be edited and
  cancelled in place. Plain JavaScript with no build step; dark and light themes.
* **Simulated market:** two market makers and a taker, with pause and speed controls.

## Design in brief

```mermaid
flowchart LR
    fix["FIX clients"] --> fg["FixGateway"] --> ex["Exchange<br/>risk, then matching"]
    br["Browser"] --> wg["WebGateway"] --> ex
    sim["MarketSimulator"] --> ex
    ex --> j[("Journal")]
    ex --> d["EventDispatcher"] --> out["Reports and live data<br/>to FIX clients and browsers"]
```

* Each symbol is a shard with its own lock and book, so different symbols match in parallel
  and one symbol's events stay strictly ordered.
* Prices are integers, so price levels compare exactly.
* A cancel finds its order through a hash index and unlinks it without scanning the queue.
* Events leave the matching path through a queue. Slow clients are disconnected rather than
  allowed to hold up the market.

[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) explains each part with flowcharts and gives the
reason, the alternatives and the cost of every main design decision.
[docs/PROTOCOLS.md](docs/PROTOCOLS.md) lists the FIX messages and the HTTP API.

## Performance

Measured with `exchange_benchmark` on a 4-vCPU cloud VM (GCC 13, Release). This is the full
in-process path: validation, risk, matching and event construction, without journal or network.

| Mixed adds, cancels and aggressive orders, one symbol, 1M requests | |
|---|---|
| Latency p50 / p90 / p99 / p99.9 | 1.2 / 2.6 / 4.6 / 19.7 µs |
| Throughput, one thread | 0.53 M requests/s |

| Threads, one symbol each | Throughput | Speed-up | Ceiling: a separate exchange per thread |
|---|---|---|---|
| 1 | 0.89 M/s | 1.00x | 1.00x |
| 2 | 1.58 M/s | 1.76x | 1.78x |
| 4 | 2.81 M/s | 3.15x | 3.25x |

The last column shows what the machine itself allows, so symbols barely contend. A cancel
takes 0.5 µs with 1,000 orders queued at the price and 1.4 µs with 100,000: the work is
constant, and the difference is most likely cache misses.

The dashboard shows live latency, which reads higher (around 10 µs at the median) than the
benchmark. At a few hundred requests a second the CPU sleeps between orders and caches go
cold, and each request also wakes the event thread.

## Tests

```
cmake -B build
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

Unit tests cover the book, risk, exchange, journal, simulator and HTTP API. They include a
randomised comparison of the order book with a simple reference model, and a multithreaded
stress test that checks no shares are created or lost. End-to-end tests start the real server
and trade with it over FIX, and also attack it with malformed and excessive input. CI builds
with GCC, Clang and MSVC, and runs the unit tests under address, undefined-behaviour and thread
sanitizers.

## Limits

This is a portfolio project, not a production venue. There is no authentication beyond the FIX
CompID. The dashboard is reachable only from this machine by default, but QuickFIX accepts FIX
connections on every network interface, so keep port 5001 behind a firewall. Used order IDs stay
in memory until restart, about 200 MB an hour with the simulated market running. The journal is
written in the background, so a crash can lose the last few milliseconds. Resend requests get a
gap fill instead of the original messages.

## Licence

[MIT](LICENSE). QuickFIX, cpp-httplib, nlohmann/json and GoogleTest are fetched at build time
under their own licences. IBM Plex Sans is bundled under the SIL Open Font License.
