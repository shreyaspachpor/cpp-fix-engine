"""Terminal client state, changed only by applying server messages."""

from __future__ import annotations

import json
import time
from collections import deque
from dataclasses import dataclass, field
from pathlib import Path
from typing import Deque, Dict, List, Optional, Tuple

import fixlib

DEFAULT_INSTRUMENTS = {"RELIANCE": 1400.0, "INFY": 1500.0, "TCS": 3200.0}
_CONFIG = Path(__file__).resolve().parent.parent / "config" / "exchange.json"


def load_instruments(path: Path = _CONFIG) -> Dict[str, float]:
    """Symbol to reference price, from the server's configuration when present."""
    try:
        with open(path, encoding="utf-8") as handle:
            return {i["symbol"]: float(i["reference_price"])
                    for i in json.load(handle)["instruments"]}
    except (OSError, ValueError, KeyError, TypeError):
        return dict(DEFAULT_INSTRUMENTS)


@dataclass
class Order:
    number: int
    cl_ord_id: str
    symbol: str
    side: str  # "buy" or "sell"
    quantity: int
    price: Optional[float]
    filled: int = 0
    avg_px: float = 0.0
    status: str = "sent"
    stale: bool = False  # fills may have been missed while disconnected


@dataclass
class Position:
    net: int = 0
    avg_cost: float = 0.0
    realized: float = 0.0

    def fill(self, side: str, quantity: int, price: float) -> None:
        signed = quantity if side == "buy" else -quantity
        if self.net * signed >= 0:
            total = abs(self.net) + quantity
            self.avg_cost = (self.avg_cost * abs(self.net) + price * quantity) / total
        else:
            closed = min(abs(self.net), quantity)
            direction = 1 if self.net > 0 else -1
            self.realized += direction * closed * (price - self.avg_cost)
            if quantity > abs(self.net):
                self.avg_cost = price
        self.net += signed
        if self.net == 0:
            self.avg_cost = 0.0

    def unrealized(self, mark: float) -> float:
        return self.net * (mark - self.avg_cost)


@dataclass
class State:
    client: str
    address: str
    reference: Dict[str, float]
    symbol: str
    books: Dict[str, fixlib.Book] = field(default_factory=dict)
    trades: Dict[str, Deque[Tuple[str, float, int]]] = field(default_factory=dict)
    orders: Dict[str, Order] = field(default_factory=dict)  # current ClOrdID -> working order
    positions: Dict[str, Position] = field(default_factory=dict)
    messages: Deque[Tuple[str, str, str]] = field(default_factory=lambda: deque(maxlen=200))
    logged: int = 0  # total messages ever logged
    connected: bool = False
    status: str = "connecting"
    next_number: int = 1
    show_help: bool = False
    input: str = ""
    cursor: int = 0

    def __post_init__(self) -> None:
        for symbol in self.reference:
            self.books.setdefault(symbol, fixlib.Book())
            self.trades.setdefault(symbol, deque(maxlen=50))

    def log(self, text: str, level: str = "info") -> None:
        self.messages.append((time.strftime("%H:%M:%S"), level, text))
        self.logged += 1

    def mark(self, symbol: str) -> float:
        book = self.books.get(symbol)
        return book.last if book and book.last else self.reference.get(symbol, 0.0)

    def working(self) -> List[Order]:
        return sorted(self.orders.values(), key=lambda order: order.number)

    def by_number(self, number: int) -> Optional[Order]:
        return next((o for o in self.orders.values() if o.number == number), None)

    def add_order(self, cl_ord_id: str, symbol: str, side: str, quantity: int,
                  price: Optional[float]) -> Order:
        order = Order(self.next_number, cl_ord_id, symbol, side, quantity, price)
        self.next_number += 1
        self.orders[cl_ord_id] = order
        return order

    def connection_changed(self, connected: bool, reason: str) -> None:
        was_connected, self.connected = self.connected, connected
        if connected:
            self.status = "connected"
            self.log(f"logged on as {self.client}", "good")
            for book in self.books.values():
                book.bids, book.asks = {}, {}
            if self.orders:
                self.log("orders marked ? may be out of date; cancel to confirm", "warn")
            return
        self.status = "disconnected"
        for order in self.orders.values():
            order.stale = True
        if was_connected:
            self.log(f"connection lost: {reason}. Reconnecting...", "error")
        else:
            self.log(f"{reason}. Retrying...", "error")

    def apply(self, event: fixlib.AppMessage) -> None:
        if isinstance(event, fixlib.ExecutionReport):
            self._execution(event)
        elif isinstance(event, fixlib.CancelReject):
            self._cancel_reject(event)
        elif isinstance(event, fixlib.Snapshot):
            if event.symbol in self.books:
                self.books[event.symbol].apply_snapshot(event)
        elif isinstance(event, fixlib.Incremental):
            for entry in event.entries:
                book = self.books.get(entry.symbol)
                if book is None:
                    continue
                book.apply(entry)
                if entry.entry_type == "2":
                    self.trades[entry.symbol].append(
                        (time.strftime("%H:%M:%S"), entry.price, entry.quantity))
        elif isinstance(event, (fixlib.MarketDataReject, fixlib.SessionReject)):
            self.log(f"server rejected a request: {event.text}", "error")

    def _execution(self, report: fixlib.ExecutionReport) -> None:
        order = self.orders.get(report.cl_ord_id) or self.orders.get(report.orig_cl_ord_id)
        side = "buy" if report.side == "1" else "sell"
        if report.exec_type == fixlib.EXEC_REJECTED:
            if order:
                self.orders.pop(order.cl_ord_id, None)
            self.log(f"{side} {report.symbol} refused: {report.text}", "error")
            return
        # An unknown live order is one from an earlier run of this client still resting.
        if order is None and report.leaves_qty > 0:
            order = self.add_order(report.cl_ord_id, report.symbol, side, report.quantity,
                                   report.price or None)
        label = f"#{order.number} {side} {order.symbol}" if order else f"{side} {report.symbol}"

        if order:
            if report.cl_ord_id != order.cl_ord_id and report.exec_type != fixlib.EXEC_CANCELLED:
                self.orders.pop(order.cl_ord_id, None)
                order.cl_ord_id = report.cl_ord_id
                self.orders[order.cl_ord_id] = order
            order.filled = report.cum_qty
            order.avg_px = report.avg_px
            order.quantity = report.quantity or order.quantity
            if report.price and order.price is not None:
                order.price = report.price
            order.stale = False
            order.status = "partial" if report.cum_qty else "working"

        if report.last_qty > 0:
            self.positions.setdefault(report.symbol, Position()).fill(
                side, report.last_qty, report.last_px)
            self.log(f"{label}: filled {report.last_qty} @ {report.last_px:.2f}"
                     f" ({report.cum_qty} done, {report.leaves_qty} left,"
                     f" avg {report.avg_px:.2f})", "good")
        elif report.exec_type == fixlib.EXEC_NEW:
            price = f"@ {report.price:.2f}" if order and order.price is not None else "at market"
            self.log(f"{label}: accepted {report.quantity} {price}")
        elif report.exec_type == fixlib.EXEC_REPLACED:
            self.log(f"{label}: replaced, now {report.quantity} @ {report.price:.2f}")
        elif report.exec_type == fixlib.EXEC_CANCELLED:
            reason = report.text or "cancelled"
            self.log(f"{label}: cancelled ({reason}), {report.cum_qty} filled", "warn")

        closed = (report.exec_type == fixlib.EXEC_CANCELLED
                  or (report.leaves_qty == 0 and report.exec_type != fixlib.EXEC_NEW))
        if order and closed:
            self.orders.pop(order.cl_ord_id, None)

    def _cancel_reject(self, reject: fixlib.CancelReject) -> None:
        order = self.orders.get(reject.orig_cl_ord_id)
        action = "replace" if reject.response_to == "2" else "cancel"
        label = f"#{order.number}" if order else reject.orig_cl_ord_id
        self.log(f"{action} of {label} refused: {reject.text}", "error")
        if order and reject.reason in ("0", "1"):
            self.orders.pop(order.cl_ord_id, None)
            self.log(f"{label} is no longer working; removed", "warn")
