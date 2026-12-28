"""Parsing of terminal commands. Pure: no I/O and no session state."""

from __future__ import annotations

from dataclasses import dataclass
from typing import Optional, Union

USAGE = {
    "buy": "buy QTY [PRICE] [ioc|fok]",
    "sell": "sell QTY [PRICE] [ioc|fok]",
    "cancel": "cancel N | cancel all",
    "replace": "replace N QTY PRICE",
    "switch": "switch SYMBOL",
    "show": "show",
    "help": "help",
    "quit": "quit",
}

HELP_LINES = [
    "buy 10 1400.05      rest a limit order     (add ioc or fok at the end)",
    "sell 10             market order           (no price)",
    "replace 1 20 1400   new total qty and price of order 1",
    "cancel 1            cancel order 1         (cancel all: every one)",
    "switch INFY         show another symbol    (quit: leave)",
]


class CommandError(ValueError):
    pass


@dataclass(frozen=True)
class NewOrder:
    side: str  # "buy" or "sell"
    quantity: int
    price: Optional[float]  # None for a market order
    tif: str = "day"


@dataclass(frozen=True)
class Cancel:
    number: Optional[int]  # None cancels all


@dataclass(frozen=True)
class Replace:
    number: int
    quantity: int
    price: float


@dataclass(frozen=True)
class Switch:
    symbol: str


@dataclass(frozen=True)
class Show:
    pass


@dataclass(frozen=True)
class Help:
    pass


@dataclass(frozen=True)
class Quit:
    pass


Command = Union[NewOrder, Cancel, Replace, Switch, Show, Help, Quit]

_ALIASES = {"b": "buy", "s": "sell", "exit": "quit", "q": "quit", "h": "help", "?": "help"}


def _quantity(text: str) -> int:
    if not (text.isascii() and text.isdigit()) or int(text) == 0:
        raise CommandError(f"quantity must be a positive whole number, not '{text}'")
    return int(text)


def _price(text: str) -> float:
    try:
        value = float(text)
    except ValueError:
        raise CommandError(f"price must be a number, not '{text}'") from None
    if not 0 < value < 1e9:
        raise CommandError(f"price must be above zero, not '{text}'")
    if abs(value * 100 - round(value * 100)) > 1e-6:
        raise CommandError(f"price has more than two decimals: '{text}'")
    return value


def _number(text: str) -> int:
    digits = text.lstrip("#")
    if not (digits.isascii() and digits.isdigit()):
        raise CommandError(f"'{text}' is not an order number; use the # column of your orders")
    return int(digits)


def parse(line: str) -> Optional[Command]:
    """Returns None for an empty line and raises CommandError with a specific message."""
    words = line.split()
    if not words:
        return None
    name = words[0].lower()
    name = _ALIASES.get(name, name)
    args = words[1:]
    if name not in USAGE:
        raise CommandError(f"unknown command '{words[0]}'; type help")
    usage = f"usage: {USAGE[name]}"

    if name in ("buy", "sell"):
        tif = "day"
        if args and args[-1].lower() in ("ioc", "fok", "day"):
            tif = args.pop().lower()
        if not 1 <= len(args) <= 2:
            raise CommandError(usage)
        price = _price(args[1]) if len(args) == 2 else None
        return NewOrder(name, _quantity(args[0]), price, tif)
    if name == "cancel":
        if len(args) != 1:
            raise CommandError(usage)
        return Cancel(None if args[0].lower() == "all" else _number(args[0]))
    if name == "replace":
        if len(args) != 3:
            raise CommandError(usage)
        return Replace(_number(args[0]), _quantity(args[1]), _price(args[2]))
    if name == "switch":
        if len(args) != 1:
            raise CommandError(usage)
        return Switch(args[0].upper())
    if args:
        raise CommandError(usage)
    return {"show": Show, "help": Help, "quit": Quit}[name]()
