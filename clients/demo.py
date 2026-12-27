#!/usr/bin/env python3
"""Scripted walkthrough of the exchange with two FIX sessions, DEMO1 and DEMO2.

Every step trades only between those two accounts, so it needs a few price ticks
with nobody else in them. If the market simulator is running it is paused through
the dashboard's HTTP API for the duration and resumed afterwards; if the spread is
too tight, the demo first trades away the inner price levels to make room.
"""

from __future__ import annotations

import argparse
import json
import os
import queue
import sys
import time
import urllib.error
import urllib.request
from typing import List, Optional, Tuple

import console
import fixlib
import model

TICK = 5  # hundredths; every listed instrument trades in 0.05
ROOM = 6  # ticks between best bid and best offer that the script needs
TIMEOUT = 5.0

EXEC_NAMES = {"0": "New", "1": "Partial fill", "2": "Fill", "4": "Cancelled", "5": "Replaced",
              "8": "Rejected"}


class DemoError(Exception):
    pass


class Printer:
    def __init__(self) -> None:
        self.color = console.use_color()
        try:
            "\u2713\u2717".encode(sys.stdout.encoding or "ascii")
            self.ok, self.bad = "\u2713", "\u2717"
        except (UnicodeEncodeError, LookupError):
            self.ok, self.bad = "OK", "FAIL"
        if self.color and os.name == "nt":
            console.enable_windows_vt()

    def paint(self, text: str, code: str) -> str:
        return f"\x1b[{code}m{text}\x1b[0m" if self.color else text

    def side(self, code: str) -> str:
        return self.paint("BUY ", "32") if code == "1" else self.paint("SELL", "31")

    def report(self, who: str, event: fixlib.AppMessage) -> str:
        if isinstance(event, fixlib.CancelReject):
            action = "replace" if event.response_to == "2" else "cancel"
            return (f"     {who}  35=9 OrderCancelReject  434={action}  "
                    f"102={event.reason}  58=\"{event.text}\"")
        parts = [f"     {who}  {self.side(event.side)}  150={EXEC_NAMES.get(event.exec_type, '?'):<12}"]
        if event.last_qty:
            parts.append(f"32/31={event.last_qty} @ {event.last_px:.2f}")
        parts.append(f"38={event.quantity}")
        if event.price:
            parts.append(f"44={event.price:.2f}")
        parts.append(f"14={event.cum_qty} 151={event.leaves_qty}")
        if event.cum_qty:
            parts.append(f"6={event.avg_px:.4f}")
        if event.text:
            parts.append(f"58=\"{event.text}\"")
        return "  ".join(parts)


class Trader:
    """One session plus the replies it has not yet consumed."""

    def __init__(self, name: str, host: str, port: int):
        self.name = name
        self.replies: "queue.Queue[fixlib.AppMessage]" = queue.Queue()
        self.open: dict = {}  # ClOrdID -> (symbol, side) of orders that may still rest
        self.session = fixlib.Session(name, host=host, port=port,
                                      on_message=self.replies.put)

    def wait(self, wanted, what: str) -> fixlib.AppMessage:
        """Returns the first reply matching `wanted`; `seen` keeps all consumed on the way."""
        deadline = time.monotonic() + TIMEOUT
        self.seen: List[fixlib.AppMessage] = []
        while True:
            try:
                event = self.replies.get(timeout=max(0.0, deadline - time.monotonic()))
            except queue.Empty:
                reason = "" if self.session.connected else f" ({self.session.disconnect_reason})"
                raise DemoError(f"{self.name}: no {what} within {TIMEOUT:.0f}s{reason}") from None
            if isinstance(event, fixlib.SessionReject):
                raise DemoError(f"{self.name}: session reject: {event.text}")
            if isinstance(event, fixlib.ExecutionReport):
                if event.leaves_qty == 0:
                    self.open.pop(event.cl_ord_id, None)
                    self.open.pop(event.orig_cl_ord_id, None)
                elif event.exec_type == fixlib.EXEC_REPLACED:
                    self.open.pop(event.orig_cl_ord_id, None)
                    self.open[event.cl_ord_id] = (event.symbol, event.side)
            if isinstance(event, (fixlib.ExecutionReport, fixlib.CancelReject,
                                  fixlib.Snapshot, fixlib.MarketDataReject)):
                self.seen.append(event)
                if wanted(event):
                    return event

    def order(self, symbol: str, side: str, quantity: int, price: Optional[float],
              tif: str = "day") -> str:
        cl_ord_id = self.session.next_id()
        self.open[cl_ord_id] = (symbol, side)
        return self.session.new_order(symbol, side, quantity, price, tif, cl_ord_id=cl_ord_id)

    def book(self, symbol: str) -> fixlib.Snapshot:
        request = self.session.subscribe(symbol, request_type=0)
        return self.wait(lambda e: isinstance(e, (fixlib.Snapshot, fixlib.MarketDataReject))
                         and e.md_req_id == request, "market data snapshot")

    def cancel_open(self) -> None:
        for cl_ord_id, (symbol, side) in list(self.open.items()):
            try:
                request = self.session.cancel(cl_ord_id, symbol, side)
                self.wait(lambda e: getattr(e, "cl_ord_id", None) == request, "cancel reply")
            except (DemoError, fixlib.FixError):
                pass
        self.open.clear()


class Simulator:
    """Pauses the server's market simulator through POST /api/simulator."""

    def __init__(self, host: str, port: int):
        self.url = f"http://{'[::1]' if host == '::1' else host}:{port}/api/simulator"
        self.resume = False
        # A proxy from the environment would break requests to the local server.
        self.opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

    def _post(self, body: dict) -> Optional[dict]:
        request = urllib.request.Request(self.url, json.dumps(body).encode(),
                                         {"Content-Type": "application/json"})
        try:
            with self.opener.open(request, timeout=2) as response:
                return json.load(response)
        except (OSError, ValueError, urllib.error.URLError):
            return None

    def pause(self) -> str:
        state = self._post({})
        if not state or not state.get("available"):
            return ""
        if state.get("paused"):
            return "market simulator is already paused"
        if self._post({"paused": True}) is None:
            return ""
        self.resume = True
        return "market simulator paused while the demo runs"

    def restore(self) -> None:
        if self.resume:
            self._post({"paused": False})
            self.resume = False


def ticks(price: float) -> int:
    return round(price * 100) // TICK


def price_of(tick: int) -> float:
    return tick * TICK / 100


def market_is_moving(trader: Trader, symbol: str) -> bool:
    first = trader.book(symbol)
    time.sleep(0.6)
    second = trader.book(symbol)
    return (first.bids, first.asks, first.last) != (second.bids, second.asks, second.last)


def take_levels(traders: Tuple[Trader, Trader], symbol: str, side: str, limit: float,
                quantity: int) -> None:
    """Fills `quantity` of the liquidity up to `limit` with IOC orders."""
    taker = 0
    while quantity > 0:
        # Stays under the per-order quantity and value limits.
        chunk = min(quantity, 5000, int(4_000_000 // limit))
        cl_ord_id = traders[taker].order(symbol, side, chunk, limit, "ioc")
        report = traders[taker].wait(
            lambda e: isinstance(e, fixlib.ExecutionReport) and e.cl_ord_id == cl_ord_id
            and e.leaves_qty == 0, "result of the order making room")
        quantity -= report.cum_qty
        if report.cum_qty < chunk:
            if "Self-trade" in report.text and taker == 0:
                taker = 1
                continue
            if report.cum_qty == 0:
                raise DemoError(f"could not clear liquidity: {report.text}")


def find_window(traders: Tuple[Trader, Trader], symbol: str, reference: float) -> Tuple[int, str]:
    """Returns the lowest tick of four empty price levels, and a note on what was done."""
    note = ""
    for _ in range(4):
        book = traders[0].book(symbol)
        bid = ticks(book.bids[0][0]) if book.bids else None
        ask = ticks(book.asks[0][0]) if book.asks else None
        if bid is None and ask is None:
            return ticks(reference), note
        if bid is None:
            return ask - ROOM + 1, note
        if ask is None or ask - bid >= ROOM:
            return bid + 1, note
        middle = (bid + ask) // 2
        low, high = middle - ROOM // 2, middle + ROOM // 2
        asks = sum(q for p, q, _ in book.asks if ticks(p) < high)
        bids = sum(q for p, q, _ in book.bids if ticks(p) > low)
        note = f"traded {asks} + {bids} shares at the touch to open a {ROOM}-tick gap"
        take_levels((traders[1], traders[0]), symbol, "buy", price_of(high - 1), asks)
        take_levels((traders[1], traders[0]), symbol, "sell", price_of(low + 1), bids)
    raise DemoError("could not find a quiet price range; is someone else trading?")


class Demo:
    def __init__(self, one: Trader, two: Trader, symbol: str, base: int, out: Printer,
                 pause: bool, delay: float):
        self.one, self.two, self.symbol, self.out = one, two, symbol, out
        self.pause, self.delay = pause, delay
        self.base = base
        self.number = 0
        self.failures = 0
        self.resting = ""

    def price(self, offset: int) -> float:
        return price_of(self.base + offset)

    def report(self, trader: Trader, cl_ord_id: str, exec_type: str) -> fixlib.ExecutionReport:
        """Waits for and prints an ExecutionReport of the given type for one order."""
        report = trader.wait(
            lambda e: isinstance(e, fixlib.ExecutionReport) and e.cl_ord_id == cl_ord_id
            and e.exec_type in exec_type, f"ExecutionReport 150={exec_type}")
        for event in trader.seen:
            if isinstance(event, (fixlib.ExecutionReport, fixlib.CancelReject)):
                print(self.out.report(trader.name, event))
        return report

    def check(self, condition: bool, what: str) -> None:
        if not condition:
            raise DemoError(f"expected {what}")

    def quantity_at(self, side: str, offset: int) -> int:
        book = self.two.book(self.symbol)
        levels = book.asks if side == "sell" else book.bids
        return sum(q for p, q, _ in levels if ticks(p) == self.base + offset)

    def step(self, title: str, action) -> None:
        self.number += 1
        print(f"\n{self.out.paint(f'{self.number:>2}. {title}', '1')}")
        if self.pause:
            try:
                input("    [Enter] ")
            except EOFError:
                self.pause = False
        try:
            summary = action()
            print(f"    {self.out.paint(self.out.ok, '32')} {summary}")
        except (DemoError, fixlib.FixError) as error:
            self.failures += 1
            print(f"    {self.out.paint(self.out.bad, '31')} {error}")
        sys.stdout.flush()
        time.sleep(self.delay)

    def rest(self) -> str:
        self.resting = self.one.order(self.symbol, "sell", 100, self.price(0))
        report = self.report(self.one, self.resting, "0")
        self.check(report.leaves_qty == 100, "151=100")
        self.check(self.quantity_at("sell", 0) == 100, "100 shares in the public book")
        return f"order rests; the public book shows 100 offered at {self.price(0):.2f}"

    def partial_fill(self) -> str:
        buy = self.two.order(self.symbol, "buy", 40, self.price(0))
        taker = self.report(self.two, buy, "2")
        maker = self.report(self.one, self.resting, "1")
        self.check(taker.cum_qty == 40 and taker.leaves_qty == 0, "the buyer filled for 40")
        self.check((maker.cum_qty, maker.leaves_qty) == (40, 60), "14=40 151=60 on the seller")
        return "buyer filled; seller partially filled with 60 left, both at the resting price"

    def sweep(self) -> str:
        second = self.one.order(self.symbol, "sell", 50, self.price(1))
        third = self.one.order(self.symbol, "sell", 50, self.price(2))
        self.report(self.one, third, "0")
        buy = self.two.order(self.symbol, "buy", 135, self.price(2))
        taker = self.report(self.two, buy, "2")
        self.report(self.one, third, "1")
        expected = (60 * self.price(0) + 50 * self.price(1) + 25 * self.price(2)) / 135
        self.check(taker.cum_qty == 135, "135 filled")
        self.check(abs(taker.avg_px - expected) < 1e-4, f"average price {expected:.4f}")
        self.check(second not in self.one.open, "the middle level to be used up")
        self.resting = third
        return f"3 price levels, best first; average price {taker.avg_px:.4f}"

    def replace(self) -> str:
        new_id = self.one.session.replace(self.resting, self.symbol, "sell", 80, self.price(3))
        report = self.report(self.one, new_id, "5")
        self.check((report.cum_qty, report.leaves_qty) == (25, 55), "14=25 151=55")
        self.check(report.orig_cl_ord_id == self.resting, "41 to name the old ClOrdID")
        self.check(self.quantity_at("sell", 3) == 55, "55 shares at the new price")
        self.resting = new_id
        return f"new total 80, of which 25 already filled; 55 now offered at {self.price(3):.2f}"

    def cancel(self) -> str:
        request = self.one.session.cancel(self.resting, self.symbol, "sell")
        report = self.report(self.one, request, "4")
        self.one.open.pop(self.resting, None)
        self.check(report.leaves_qty == 0 and report.cum_qty == 25, "151=0 14=25")
        self.check(self.quantity_at("sell", 3) == 0, "the level to leave the book")
        return "cancelled and gone from the book; the 25 filled shares stand"

    def risk(self) -> str:
        buy = self.two.order(self.symbol, "buy", 20000, self.price(0))
        report = self.report(self.two, buy, "8")
        self.check(bool(report.text), "a reason in 58")
        return f"refused before reaching the book: {report.text}"

    def fill_or_kill(self) -> str:
        self.resting = self.one.order(self.symbol, "sell", 30, self.price(0))
        self.report(self.one, self.resting, "0")
        buy = self.two.order(self.symbol, "buy", 100, self.price(0), "fok")
        report = self.report(self.two, buy, "4")
        self.check(report.cum_qty == 0, "no fill at all")
        self.check(self.quantity_at("sell", 0) == 30, "the resting 30 to be untouched")
        return "only 30 of 100 available, so nothing traded"

    def self_trade(self) -> str:
        buy = self.one.order(self.symbol, "buy", 10, self.price(0))
        report = self.report(self.one, buy, "4")
        self.check(report.cum_qty == 0 and "Self-trade" in report.text, "self-trade prevention")
        self.check(self.quantity_at("sell", 0) == 30, "the resting order to survive")
        return "an account cannot trade with itself; the incoming order was cancelled"

    def foreign_cancel(self) -> str:
        request = self.two.session.cancel(self.resting, self.symbol, "sell")
        reject = self.two.wait(
            lambda e: isinstance(e, (fixlib.CancelReject, fixlib.ExecutionReport))
            and e.cl_ord_id == request, "cancel reject")
        print(self.out.report(self.two.name, reject))
        self.check(isinstance(reject, fixlib.CancelReject) and reject.reason == "1",
                   "102=1 unknown order")
        self.check(self.quantity_at("sell", 0) == 30, "the order to survive")
        own = self.one.session.cancel(self.resting, self.symbol, "sell")
        self.report(self.one, own, "4")
        self.one.open.pop(self.resting, None)
        return "DEMO2 cannot see or touch DEMO1's order; its owner then cancels it"

    def run(self) -> int:
        self.step("DEMO1 rests a limit order: sell 100", self.rest)
        self.step("DEMO2 buys 40 of it: partial fill", self.partial_fill)
        self.step("DEMO2 buys 135 across three price levels", self.sweep)
        self.step("DEMO1 replaces the remainder: new quantity and price", self.replace)
        self.step("DEMO1 cancels it", self.cancel)
        self.step("DEMO2 sends an oversized order: pre-trade risk", self.risk)
        self.step("DEMO2 sends fill-or-kill for more than is offered", self.fill_or_kill)
        self.step("DEMO1 tries to buy its own offer", self.self_trade)
        self.step("DEMO2 tries to cancel DEMO1's order", self.foreign_cancel)
        passed = self.number - self.failures
        print(f"\n{passed} of {self.number} checks passed")
        return 1 if self.failures else 0


def main(argv: Optional[List[str]] = None) -> int:
    reference = model.load_instruments()
    parser = argparse.ArgumentParser(description="Scripted FIX walkthrough")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=5001, help="FIX port")
    parser.add_argument("--web-port", type=int, default=8080,
                        help="dashboard port, used to pause the simulator")
    parser.add_argument("--symbol", default="INFY", type=str.upper, choices=list(reference))
    parser.add_argument("--pause", action="store_true", help="wait for Enter before each step")
    parser.add_argument("--fast", action="store_true", help="no delays between steps")
    args = parser.parse_args(argv)

    out = Printer()
    one = Trader("DEMO1", args.host, args.port)
    two = Trader("DEMO2", args.host, args.port)
    simulator = Simulator(args.host, args.web_port)
    try:
        one.session.connect()
        two.session.connect()
        print(out.paint(f"FIX 4.2 walkthrough on {args.symbol} at {args.host}:{args.port}", "1"))
        note = simulator.pause()
        if note:
            print(f"  {note}")
            time.sleep(0.3)
        elif market_is_moving(one, args.symbol):
            raise DemoError(
                "the market is moving and the simulator cannot be paused. Start the server "
                "with the dashboard (no --no-web; see --web-port) or without --demo")
        base, room_note = find_window((one, two), args.symbol, reference[args.symbol])
        if room_note:
            print(f"  {room_note}")
        demo = Demo(one, two, args.symbol, base, out, args.pause, 0.0 if args.fast else 0.8)
        return demo.run()
    except (DemoError, fixlib.FixError) as error:
        print(f"{out.paint(out.bad, '31')} {error}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130
    finally:
        for trader in (one, two):
            if trader.session.connected:
                trader.cancel_open()
            trader.session.close()
        simulator.restore()


if __name__ == "__main__":
    sys.exit(main())
