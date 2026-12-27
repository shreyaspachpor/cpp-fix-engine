#!/usr/bin/env python3
"""Interactive FIX 4.2 trading terminal.

Usage: python clients/terminal.py [CLIENT] [--host H] [--port P] [--symbol SYM]
With stdin not a terminal, commands are read line by line and output is plain text.
"""

from __future__ import annotations

import argparse
import queue
import shutil
import sys
import threading
import time
from typing import List, Optional

import commands
import console
import fixlib
import model
import view

FRAME_SECONDS = 0.05


class App:
    """Connects a session to the state. Only the main thread touches the state."""

    def __init__(self, client: str, host: str, port: int, symbol: str,
                 reference: Optional[dict] = None, heartbeat: int = 30):
        reference = reference or model.load_instruments()
        self.state = model.State(client, f"{host}:{port}", reference, symbol)
        self.events: "queue.Queue" = queue.Queue()
        self.session = fixlib.Session(
            client, host=host, port=port, heartbeat=heartbeat, auto_reconnect=True,
            on_message=lambda m: self.events.put(("message", m)),
            on_state=lambda up, why: self.events.put(("state", up, why)))
        self.running = True

    def drain(self) -> bool:
        """Applies what has been received; returns True if anything changed."""
        # Bounded so a fast market cannot starve the keyboard.
        for count in range(2000):
            try:
                event = self.events.get_nowait()
            except queue.Empty:
                return count > 0
            self.handle(event)
        return True

    def handle(self, event: tuple) -> None:
        if event[0] == "message":
            self.state.apply(event[1])
            return
        _, up, why = event
        self.state.connection_changed(up, why)
        if up:
            self._send(lambda: self.session.subscribe(list(self.state.reference)))

    def _send(self, action) -> bool:
        try:
            action()
            return True
        except fixlib.FixError as error:
            self.state.log(f"not sent: {error}", "error")
            return False

    def execute(self, line: str) -> None:
        state = self.state
        state.show_help = False
        try:
            command = commands.parse(line)
        except commands.CommandError as error:
            state.log(str(error), "error")
            return
        if command is None or isinstance(command, commands.Show):
            return
        if isinstance(command, commands.Quit):
            self.running = False
        elif isinstance(command, commands.Help):
            state.show_help = True
        elif isinstance(command, commands.Switch):
            if command.symbol not in state.reference:
                state.log(f"unknown symbol {command.symbol}; choose from "
                          f"{', '.join(state.reference)}", "error")
            else:
                state.symbol = command.symbol
                state.log(f"showing {command.symbol}")
        elif not self.session.connected:
            state.log("not connected; nothing was sent", "error")
        elif isinstance(command, commands.NewOrder):
            self._new_order(command)
        elif isinstance(command, commands.Cancel):
            self._cancel(command.number)
        elif isinstance(command, commands.Replace):
            self._replace(command)

    def _new_order(self, command: commands.NewOrder) -> None:
        cl_ord_id = self.session.next_id()
        order = self.state.add_order(cl_ord_id, self.state.symbol, command.side,
                                     command.quantity, command.price)
        sent = self._send(lambda: self.session.new_order(
            order.symbol, command.side, command.quantity, command.price, command.tif,
            cl_ord_id=cl_ord_id))
        if not sent:
            self.state.orders.pop(cl_ord_id, None)

    def _lookup(self, number: int) -> Optional[model.Order]:
        order = self.state.by_number(number)
        if order is None:
            numbers = ", ".join(str(o.number) for o in self.state.working())
            self.state.log(f"no working order #{number}" +
                           (f"; working: {numbers}" if numbers else "; none are working"),
                           "error")
        return order

    def _cancel(self, number: Optional[int]) -> None:
        if number is None:
            orders = self.state.working()
            if not orders:
                self.state.log("no working orders to cancel", "warn")
        else:
            order = self._lookup(number)
            orders = [order] if order else []
        for order in orders:
            self._send(lambda: self.session.cancel(order.cl_ord_id, order.symbol, order.side))

    def _replace(self, command: commands.Replace) -> None:
        order = self._lookup(command.number)
        if order:
            self._send(lambda: self.session.replace(
                order.cl_ord_id, order.symbol, order.side, command.quantity, command.price))


def run_interactive(app: App) -> None:
    color = console.use_color()
    editor = console.LineEditor()
    with console.open_console() as screen:
        app.session.start()
        dirty, last_draw, last_size, last_frame = True, 0.0, None, ""
        while app.running:
            since = time.monotonic() - last_draw
            wait = max(0.0, FRAME_SECONDS - since) if dirty else FRAME_SECONDS
            for key in screen.read_keys(wait):
                dirty = True
                if key == "INTERRUPT" or (key == "EOF" and not editor.text):
                    app.running = False
                    break
                line = editor.key(key)
                if line is not None:
                    app.execute(line)
                    if not app.running:
                        break
            dirty = app.drain() or dirty
            size = shutil.get_terminal_size()
            if size != last_size or screen.redraw:
                dirty, last_size, last_frame, screen.redraw = True, size, "", False
            if app.running and dirty and time.monotonic() - last_draw >= FRAME_SECONDS:
                state = app.state
                state.input, state.cursor = editor.text, editor.cursor
                lines = view.render(state, size.columns, size.lines, color)
                _, column = view.input_window(state, size.columns)
                frame = ("\x1b[?25l\x1b[H" + "\x1b[K\r\n".join(lines) + "\x1b[K\x1b[J"
                         + f"\x1b[{len(lines)};{column + 1}H\x1b[?25h")
                if frame != last_frame:
                    sys.stdout.write(frame)
                    sys.stdout.flush()
                    last_frame = frame
                dirty, last_draw = False, time.monotonic()


def run_plain(app: App) -> int:
    lines: "queue.Queue[Optional[str]]" = queue.Queue()
    printed = 0

    def flush() -> None:
        nonlocal printed
        new = min(app.state.logged - printed, len(app.state.messages))
        for when, level, text in list(app.state.messages)[len(app.state.messages) - new:]:
            prefix = level.upper() + ": " if level in ("error", "warn") else ""
            print(f"{when} {prefix}{text}")
        printed = app.state.logged
        sys.stdout.flush()

    def settle(quiet: float = 0.3, limit: float = 2.0) -> None:
        # Market data never goes quiet with the simulator on, so only reports count.
        end, idle_since, seen = time.monotonic() + limit, time.monotonic(), app.state.logged
        while time.monotonic() < end and time.monotonic() - idle_since < quiet:
            time.sleep(0.02)
            app.drain()
            if app.state.logged != seen:
                seen, idle_since = app.state.logged, time.monotonic()
        flush()

    def read_stdin() -> None:
        for line in sys.stdin:
            lines.put(line.strip())
        lines.put(None)

    try:
        app.session.connect()
    except fixlib.FixError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    settle()
    threading.Thread(target=read_stdin, daemon=True).start()
    while app.running:
        try:
            line = lines.get(timeout=FRAME_SECONDS)
        except queue.Empty:
            app.drain()
            flush()
            continue
        if line is None:
            break
        app.drain()
        app.execute(line)
        flush()
        if app.state.show_help:
            print("\n".join(commands.HELP_LINES))
        elif line.split()[:1] == ["show"]:
            app.drain()
            print("\n".join(view.render(app.state, 100, 40, prompt=False)).rstrip())
        elif app.running:
            settle()
    settle()
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    reference = model.load_instruments()
    parser = argparse.ArgumentParser(description="FIX 4.2 trading terminal")
    parser.add_argument("client", nargs="?", default="CLIENT",
                        help="SenderCompID, which is also your account (default CLIENT)")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=5001)
    parser.add_argument("--symbol", default=next(iter(reference)), type=str.upper)
    args = parser.parse_args(argv)
    if args.symbol not in reference:
        parser.error(f"unknown symbol {args.symbol}; choose from {', '.join(reference)}")

    app = App(args.client, args.host, args.port, args.symbol, reference)
    try:
        if sys.stdin.isatty() and sys.stdout.isatty():
            run_interactive(app)
            return 0
        return run_plain(app)
    except KeyboardInterrupt:
        return 130
    finally:
        app.session.close()


if __name__ == "__main__":
    sys.exit(main())
