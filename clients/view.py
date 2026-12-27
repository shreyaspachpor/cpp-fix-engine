"""Turns terminal state into screen lines. Pure: no I/O."""

from __future__ import annotations

from typing import List, Sequence, Tuple

from commands import HELP_LINES
from model import State

# Segment styles. Bid/buy/gain is green and ask/sell/loss is red; every use also has a
# text label or a sign, so colour is never the only cue.
STYLES = {"": "", "bid": "32", "ask": "31", "title": "1", "dim": "2", "good": "32",
          "error": "31;1", "warn": "33", "info": "", "active": "1;7"}
Segment = Tuple[str, str]
Line = Sequence[Segment]

PROMPT = "> "
MIN_WIDTH, MIN_HEIGHT = 60, 14
MAX_WIDTH = 100  # wider rules and headers are harder to read


def paint(line: Line, width: int, color: bool) -> str:
    """Joins segments, clipped to `width` visible characters."""
    out, room = [], width
    for text, style in line:
        text = "".join(c if c.isprintable() else "?" for c in text)[:room]
        if not text:
            continue
        room -= len(text)
        code = STYLES[style] if color else ""
        out.append(f"\x1b[{code}m{text}\x1b[0m" if code else text)
    return "".join(out)


def money(value: float) -> str:
    return f"{value:+,.2f}" if round(value, 2) else "0.00"


def _sign_style(value: float) -> str:
    value = round(value, 2)
    return "good" if value > 0 else "error" if value < 0 else ""


def _header(state: State, width: int) -> List[Segment]:
    line: List[Segment] = [(f" FIX 4.2  {state.client}  ", "title")]
    for symbol in state.reference:
        if symbol == state.symbol:
            line += [(f"[{symbol}]", "active"), (" ", "")]
        else:
            line.append((f" {symbol}  ", "dim"))
    status = f"{state.status} {state.address}"
    pad = width - sum(len(t) for t, _ in line) - len(status) - 1
    if pad < 1:
        status, pad = state.status, width - sum(len(t) for t, _ in line) - len(state.status) - 1
    line.append((" " * max(1, pad), ""))
    line.append((status, "good" if state.connected else "error"))
    return line


def _book(state: State, depth: int) -> List[List[Segment]]:
    book = state.books[state.symbol]
    bids, asks = book.bid_levels(depth), book.ask_levels(depth)
    largest = max([q for _, q in bids + asks] or [1])
    mine = {(o.side, round(o.price * 100)) for o in state.orders.values()
            if o.symbol == state.symbol and o.price is not None}

    def level(label: str, style: str, side: str, price: float, qty: int) -> List[Segment]:
        bar = "#" * max(1, round(10 * qty / largest))
        own = "*" if (side, round(price * 100)) in mine else " "
        return [(f"  {label} {price:>10.2f} {qty:>8}{own} ", style), (f"{bar:<10}", style)]

    blank = [(" " * 36, "")]
    lines = [[("  side      price      qty   (* yours)", "dim")]]
    lines += [blank] * (depth - len(asks))
    lines += [level("ASK", "ask", "sell", p, q) for p, q in reversed(asks)]
    if bids and asks:
        middle = f"spread {asks[0][0] - bids[0][0]:.2f}"
    else:
        middle = "no offers" if bids else "no bids" if asks else "book is empty"
    if book.last:
        middle += f"   last {book.last:.2f}"
    lines.append([(f"  --- {middle} ".ljust(36, "-"), "dim")])
    lines += [level("BID", "bid", "buy", p, q) for p, q in bids]
    lines += [blank] * (depth - len(bids))
    return lines


def _trades(state: State, rows: int) -> List[List[Segment]]:
    lines = [[("trades      price     qty", "dim")]]
    recent = list(state.trades[state.symbol])[::-1][: rows - 1]
    lines += [[(f"{when}  {price:>9.2f} {qty:>7}", "")] for when, price, qty in recent]
    if not recent:
        lines.append([("none since logon", "dim")])
    return lines


def _side_by_side(left: List[List[Segment]], right: List[List[Segment]],
                  at: int) -> List[List[Segment]]:
    lines = []
    for index, line in enumerate(left):
        used = sum(len(t) for t, _ in line)
        extra = right[index] if index < len(right) else []
        lines.append(line + [(" " * max(1, at - used), ""), ("| ", "dim")] + extra)
    return lines


def _orders(state: State, rows: int) -> List[List[Segment]]:
    orders = state.working()
    lines = [[(" YOUR ORDERS", "title")]]
    if not orders:
        return lines + [[("  none working", "dim")]]
    lines.append([("    #  side symbol         qty  filled       price  status", "dim")])
    hidden = 0
    if len(orders) > rows:
        hidden = len(orders) - (rows - 1)
        orders = orders[hidden:]
    for order in orders:
        price = f"{order.price:.2f}" if order.price is not None else "market"
        status = order.status + (" ?" if order.stale else "")
        style = "bid" if order.side == "buy" else "ask"
        lines.append([(f"  {order.number:>3}  ", ""), (f"{order.side.upper():<4} ", style),
                      (f"{order.symbol:<10} {order.quantity:>7} {order.filled:>7} "
                       f"{price:>11}  {status}", "")])
    if hidden:
        lines.append([(f"  ... {hidden} older not shown", "dim")])
    return lines


def _positions(state: State) -> List[List[Segment]]:
    lines = [[(" POSITION", "title"), ("  from fills seen by this run", "dim")]]
    if not state.positions:
        return lines + [[("  flat", "dim")]]
    for symbol, position in state.positions.items():
        mark = state.mark(symbol)
        unrealized = position.unrealized(mark)
        lines.append([
            (f"  {symbol:<8} {position.net:>+6} @ {position.avg_cost:>8.2f} "
             f" mark {mark:>8.2f} ", ""),
            (f" P&L open {money(unrealized)}", _sign_style(unrealized)),
            (f"  realised {money(position.realized)}", _sign_style(position.realized)),
        ])
    return lines


def render_lines(state: State, width: int, height: int) -> List[List[Segment]]:
    """The frame above the prompt, at most `height - 1` lines."""
    if width < MIN_WIDTH - 1 or height < MIN_HEIGHT:
        return [[("Terminal too small.", "warn")],
                [(f"Need {MIN_WIDTH}x{MIN_HEIGHT}.", "")]][: height - 1]
    body = height - 1
    rule = [("-" * width, "dim")]
    positions = _positions(state)
    order_count = len(state.orders)
    # header, 3 rules, book header and spread, 2 order titles, 3 message lines
    spare = body - 1 - 3 - 2 - 2 - len(positions) - 3 - min(order_count, 6)
    depth = max(1, min(8, spare // 2))

    lines: List[List[Segment]] = [_header(state, width), rule]
    book = _book(state, depth)
    lines += _side_by_side(book, _trades(state, len(book)), 40) if width >= 71 else book
    lines.append(rule)
    message_rows = len(HELP_LINES) if state.show_help else 3
    # Order block: two titles, the rows and possibly a "not shown" line.
    order_rows = body - len(lines) - len(positions) - message_rows - 3
    lines += _orders(state, max(1, order_rows))
    lines += positions
    lines.append(rule)
    room = max(1, body - len(lines))
    if state.show_help:
        lines += [[("  " + text, "")] for text in HELP_LINES[:room]]
    else:
        recent = list(state.messages)[-room:]
        lines += [[(f" {when} ", "dim"), (text, level)] for when, level, text in recent]
        lines += [[]] * (room - len(recent))
    return lines[:body]


def input_window(state: State, width: int) -> Tuple[str, int]:
    """Visible part of the prompt line and the cursor column within it."""
    room = max(1, width - len(PROMPT) - 1)
    start = max(0, state.cursor - room)
    return PROMPT + state.input[start : start + room], len(PROMPT) + state.cursor - start


def render(state: State, width: int, height: int, color: bool = False,
           prompt: bool = True) -> List[str]:
    width = min(width, MAX_WIDTH)
    lines = [paint(line, width - 1, color) for line in render_lines(state, width - 1, height)]
    if prompt:
        text, _ = input_window(state, width)
        line = [(text, "title")]
        if not state.input:
            line.append((f"{state.symbol}: buy 10 {state.mark(state.symbol):.2f}  (help)", "dim"))
        lines.append(paint(line, width - 1, color))
    return lines
