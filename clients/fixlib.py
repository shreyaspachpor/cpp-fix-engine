"""Minimal FIX 4.2 initiator: codec, session layer and typed order helpers."""

from __future__ import annotations

import itertools
import os
import queue
import socket
import threading
import time
from dataclasses import dataclass, field
from datetime import datetime, timezone
from typing import Callable, Iterable, List, Optional, Sequence, Tuple, Union

SOH = b"\x01"
BEGIN_STRING = "FIX.4.2"
MAX_BODY_LENGTH = 4 * 1024 * 1024
Field = Tuple[int, str]
Number = Union[int, float, str]


class FixError(Exception):
    pass


def utc_timestamp() -> str:
    now = datetime.now(timezone.utc)
    return f"{now:%Y%m%d-%H:%M:%S}.{now.microsecond // 1000:03d}"


class Message:
    """A FIX message as an ordered list of (tag, value), so repeating groups survive."""

    def __init__(self, fields: Sequence[Field]):
        self.fields: List[Field] = list(fields)

    @property
    def msg_type(self) -> str:
        return self.get(35, "")

    def get(self, tag: int, default: Optional[str] = None) -> Optional[str]:
        for key, value in self.fields:
            if key == tag:
                return value
        return default

    def get_int(self, tag: int, default: int = 0) -> int:
        value = self.get(tag)
        try:
            return default if value is None else int(float(value))
        except (ValueError, OverflowError):
            return default

    def get_float(self, tag: int, default: float = 0.0) -> float:
        value = self.get(tag)
        try:
            return default if value is None else float(value)
        except ValueError:
            return default

    def groups(self, count_tag: int, delimiter: int, members: Iterable[int]) -> List[dict]:
        allowed = set(members) | {delimiter}
        entries: List[dict] = []
        inside = False
        for tag, value in self.fields:
            if tag == count_tag:
                inside = True
            elif inside:
                if tag not in allowed:
                    break
                if tag == delimiter:
                    entries.append({})
                if entries:
                    entries[-1][tag] = value
        return entries

    def __str__(self) -> str:
        return "|".join(f"{t}={v}" for t, v in self.fields)


def checksum(data: bytes) -> int:
    return sum(data) % 256


def encode(msg_type: str, fields: Sequence[Tuple[int, object]]) -> bytes:
    """Frames a message: BeginString, BodyLength, MsgType, the fields in order, CheckSum."""
    parts = [f"35={msg_type}"]
    for tag, value in fields:
        text = str(value)
        if "\x01" in text:
            raise FixError(f"tag {tag} contains the field separator")
        parts.append(f"{tag}={text}")
    body = ("\x01".join(parts) + "\x01").encode("latin-1")
    head = f"8={BEGIN_STRING}\x019={len(body)}\x01".encode("ascii")
    return head + body + f"10={checksum(head + body):03d}\x01".encode("ascii")


class FrameParser:
    """Splits a byte stream into messages. Garbage and damaged frames are skipped."""

    def __init__(self) -> None:
        self.buffer = bytearray()
        self.discarded = 0

    def feed(self, data: bytes) -> List[Message]:
        self.buffer += data
        messages: List[Message] = []
        while True:
            start = self.buffer.find(b"8=FIX")
            if start < 0:
                # Keep a tail that may be the beginning of the next "8=FIX".
                del self.buffer[: max(0, len(self.buffer) - 4)]
                return messages
            del self.buffer[:start]
            frame_length = self._frame_length()
            if frame_length == 0:
                return messages
            if frame_length < 0:
                self._discard()
                continue
            frame = bytes(self.buffer[:frame_length])
            trailer = frame[-7:]
            if (not trailer.startswith(b"10=") or not trailer.endswith(SOH)
                    or trailer[3:6] != b"%03d" % checksum(frame[:-7])):
                self._discard()
                continue
            del self.buffer[:frame_length]
            message = self._parse(frame)
            if message is not None:
                messages.append(message)

    def _discard(self) -> None:
        self.discarded += 1
        del self.buffer[:2]

    def _frame_length(self) -> int:
        """Total length of the frame at the buffer start; 0 if incomplete, -1 if invalid."""
        first = self.buffer.find(SOH)
        if first < 0:
            return 0 if len(self.buffer) < 16 else -1
        second = self.buffer.find(SOH, first + 1)
        if second < 0:
            return 0 if len(self.buffer) - first < 16 else -1
        length_field = bytes(self.buffer[first + 1 : second])
        if not length_field.startswith(b"9=") or not length_field[2:].isdigit():
            return -1
        body_length = int(length_field[2:])
        if body_length > MAX_BODY_LENGTH:
            return -1
        total = second + 1 + body_length + 7
        if len(self.buffer) >= total:
            return total
        # A second header inside the claimed body means the length field was wrong.
        return -1 if self.buffer.find(b"\x018=FIX", second) >= 0 else 0

    @staticmethod
    def _parse(frame: bytes) -> Optional[Message]:
        fields: List[Field] = []
        for item in frame.split(SOH)[:-1]:
            tag, separator, value = item.partition(b"=")
            if not separator or not tag.isdigit():
                return None
            fields.append((int(tag), value.decode("latin-1")))
        return Message(fields)


EXEC_NEW, EXEC_PARTIAL, EXEC_FILL, EXEC_CANCELLED, EXEC_REPLACED, EXEC_REJECTED = "012458"


@dataclass
class ExecutionReport:
    cl_ord_id: str
    orig_cl_ord_id: str
    order_id: str
    exec_type: str
    ord_status: str
    symbol: str
    side: str
    quantity: int
    price: float
    last_qty: int
    last_px: float
    cum_qty: int
    leaves_qty: int
    avg_px: float
    text: str
    message: Message = field(repr=False)


@dataclass
class CancelReject:
    cl_ord_id: str
    orig_cl_ord_id: str
    response_to: str  # "1" cancel, "2" replace
    reason: str  # 102: "0" too late, "1" unknown order, "2" other
    text: str
    message: Message = field(repr=False)


@dataclass
class Snapshot:
    md_req_id: str
    symbol: str
    bids: List[Tuple[float, int, int]]  # price, quantity, order count; best first
    asks: List[Tuple[float, int, int]]
    last: Optional[Tuple[float, int]]
    message: Message = field(repr=False)


@dataclass
class MdEntry:
    action: str  # "0" new, "1" change, "2" delete
    entry_type: str  # "0" bid, "1" offer, "2" trade
    symbol: str
    price: float
    quantity: int


@dataclass
class Incremental:
    md_req_id: str
    entries: List[MdEntry]
    message: Message = field(repr=False)


@dataclass
class MarketDataReject:
    md_req_id: str
    text: str
    message: Message = field(repr=False)


@dataclass
class SessionReject:
    ref_seq_num: str
    text: str
    message: Message = field(repr=False)


AppMessage = Union[ExecutionReport, CancelReject, Snapshot, Incremental, MarketDataReject,
                   SessionReject, Message]


def parse_app(msg: Message) -> AppMessage:
    kind = msg.msg_type
    text = msg.get(58, "")
    if kind == "8":
        return ExecutionReport(
            cl_ord_id=msg.get(11, ""), orig_cl_ord_id=msg.get(41, ""), order_id=msg.get(37, ""),
            exec_type=msg.get(150, ""), ord_status=msg.get(39, ""), symbol=msg.get(55, ""),
            side=msg.get(54, ""), quantity=msg.get_int(38), price=msg.get_float(44),
            last_qty=msg.get_int(32), last_px=msg.get_float(31), cum_qty=msg.get_int(14),
            leaves_qty=msg.get_int(151), avg_px=msg.get_float(6), text=text, message=msg)
    if kind == "9":
        return CancelReject(msg.get(11, ""), msg.get(41, ""), msg.get(434, ""), msg.get(102, ""),
                            text, msg)
    if kind == "W":
        bids, asks, last = [], [], None
        for entry in msg.groups(268, 269, (270, 271, 346, 272, 273, 290)):
            price, qty = float(entry.get(270, 0)), int(float(entry.get(271, 0)))
            if entry[269] == "2":
                last = (price, qty)
            else:
                side = bids if entry[269] == "0" else asks
                side.append((price, qty, int(float(entry.get(346, 0)))))
        bids.sort(key=lambda level: -level[0])
        asks.sort(key=lambda level: level[0])
        return Snapshot(msg.get(262, ""), msg.get(55, ""), bids, asks, last, msg)
    if kind == "X":
        entries = [
            MdEntry(e.get(279, "0"), e.get(269, ""), e.get(55, msg.get(55, "")),
                    float(e.get(270, 0)), int(float(e.get(271, 0))))
            for e in msg.groups(268, 279, (269, 55, 270, 271, 346, 272, 273, 278, 290))
        ]
        return Incremental(msg.get(262, ""), entries, msg)
    if kind == "Y":
        return MarketDataReject(msg.get(262, ""), text or f"reason {msg.get(281, '?')}", msg)
    if kind in ("3", "j"):
        return SessionReject(msg.get(45, ""), text, msg)
    return msg


class Book:
    """Public book for one symbol, built from a snapshot and later incrementals."""

    def __init__(self) -> None:
        self.bids: dict = {}  # price in hundredths -> quantity
        self.asks: dict = {}
        self.last: Optional[float] = None

    @staticmethod
    def key(price: float) -> int:
        return round(price * 100)

    def apply_snapshot(self, snapshot: Snapshot) -> None:
        self.bids = {self.key(p): q for p, q, _ in snapshot.bids}
        self.asks = {self.key(p): q for p, q, _ in snapshot.asks}
        self.last = snapshot.last[0] if snapshot.last else None

    def apply(self, entry: MdEntry) -> None:
        if entry.entry_type == "2":
            self.last = entry.price
            return
        side = self.bids if entry.entry_type == "0" else self.asks
        if entry.action == "2" or entry.quantity <= 0:
            side.pop(self.key(entry.price), None)
        else:
            side[self.key(entry.price)] = entry.quantity

    def bid_levels(self, depth: Optional[int] = None) -> List[Tuple[float, int]]:
        return [(k / 100, self.bids[k]) for k in sorted(self.bids, reverse=True)[:depth]]

    def ask_levels(self, depth: Optional[int] = None) -> List[Tuple[float, int]]:
        return [(k / 100, self.asks[k]) for k in sorted(self.asks)[:depth]]


_BASE36 = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"


def _base36(number: int) -> str:
    digits = ""
    while True:
        number, remainder = divmod(number, 36)
        digits = _BASE36[remainder] + digits
        if not number:
            return digits


def side_code(side: str) -> str:
    codes = {"buy": "1", "sell": "2", "1": "1", "2": "2"}
    try:
        return codes[side.lower()]
    except KeyError:
        raise FixError(f"unknown side {side!r}") from None


def _price_text(price: Number) -> str:
    return price if isinstance(price, str) else f"{price:.2f}"


class Session:
    """One FIX 4.2 initiator session.

    Application messages go to `on_message` (called on the reader thread) or, without
    one, to a queue read with `receive`. `on_state(connected, reason)` reports logon
    and disconnect.
    """

    def __init__(self, sender: str, target: str = "EXCHANGE", host: str = "127.0.0.1",
                 port: int = 5001, heartbeat: int = 30, auto_reconnect: bool = False,
                 reconnect_delay: float = 1.0,
                 on_message: Optional[Callable[[AppMessage], None]] = None,
                 on_state: Optional[Callable[[bool, str], None]] = None):
        self.sender, self.target = sender, target
        self.host, self.port = host, port
        self.heartbeat = heartbeat
        self.auto_reconnect = auto_reconnect
        self.reconnect_delay = reconnect_delay
        self.on_message = on_message
        self.on_state = on_state
        self.inbox: "queue.Queue[AppMessage]" = queue.Queue()
        self.disconnect_reason = "not connected"
        self.next_out = 1
        self.next_in = 1
        self.admin_log: List[Message] = []  # recent admin messages received

        self._lock = threading.RLock()
        self._sock: Optional[socket.socket] = None
        self._logged_on = threading.Event()
        self._down = threading.Event()
        self._down.set()
        self._stopping = threading.Event()
        self._reconnector: Optional[threading.Thread] = None
        self._last_sent = self._last_received = 0.0
        self._test_pending = False
        self._resend_until = 0
        self._logout_sent = False
        # Time plus pid keeps ClOrdIDs unique across restarts and concurrent processes.
        self._id_prefix = _base36(int(time.time() * 1000)) + _base36(os.getpid() % 1296)
        self._ids = itertools.count(1)

    @property
    def connected(self) -> bool:
        return self._logged_on.is_set()

    def next_id(self) -> str:
        return f"{self._id_prefix}-{next(self._ids)}"

    def connect(self, timeout: float = 5.0) -> None:
        """Connects and logs on, raising FixError on failure."""
        self._stopping.clear()
        self._open(timeout)

    def start(self) -> None:
        """Connects in the background and keeps reconnecting until `close`."""
        self.auto_reconnect = True
        self._stopping.clear()
        self._start_reconnector(0.0)

    def _open(self, timeout: float) -> None:
        try:
            sock = socket.create_connection((self.host, self.port), timeout=timeout)
        except OSError as error:
            self.disconnect_reason = f"cannot connect to {self.host}:{self.port}: {error}"
            raise FixError(self.disconnect_reason) from None
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.settimeout(timeout)
        with self._lock:
            self._sock = sock
            self.next_out = self.next_in = 1
            self._resend_until = 0
            self._test_pending = self._logout_sent = False
            self._last_sent = self._last_received = time.monotonic()
            self._logged_on.clear()
            self._down.clear()
            self.disconnect_reason = ""
        threading.Thread(target=self._read_loop, args=(sock,), daemon=True).start()
        try:
            self.send("A", [(98, 0), (108, self.heartbeat), (141, "Y")])
        except FixError:
            pass
        deadline = time.monotonic() + timeout
        while not self._logged_on.wait(0.02):
            if self._down.is_set() or time.monotonic() > deadline:
                self._drop(sock, "no logon reply from server")
                raise FixError(f"logon failed for {self.sender}: {self.disconnect_reason} "
                               "(is it a session in the server's fix_session.cfg?)")
        threading.Thread(target=self._timer_loop, args=(sock,), daemon=True).start()

    def close(self, timeout: float = 2.0) -> None:
        """Logs out and stops reconnecting."""
        self._stopping.set()
        with self._lock:
            sock = self._sock
        if sock is None:
            return
        if self.connected:
            self._logout_sent = True
            try:
                self.send("5", [])
                self._down.wait(timeout)
            except FixError:
                pass
        self._drop(sock, "closed")

    def abort(self) -> None:
        """Drops the TCP connection without a Logout."""
        with self._lock:
            sock = self._sock
        if sock is not None:
            self._drop(sock, "connection aborted")

    def wait_down(self, timeout: float) -> bool:
        return self._down.wait(timeout)

    def send(self, msg_type: str, body: Sequence[Tuple[int, object]]) -> int:
        with self._lock:
            sequence = self.next_out
            self._write(msg_type, sequence, body)
            self.next_out = sequence + 1
            return sequence

    def _write(self, msg_type: str, sequence: int, body: Sequence[Tuple[int, object]]) -> None:
        sock = self._sock
        if sock is None or self._down.is_set():
            raise FixError(f"not connected: {self.disconnect_reason}")
        header = [(49, self.sender), (56, self.target), (34, sequence), (52, utc_timestamp())]
        data = encode(msg_type, header + list(body))
        try:
            sock.sendall(data)
        except OSError as error:
            self._drop(sock, f"send failed: {error}")
            raise FixError(self.disconnect_reason) from None
        self._last_sent = time.monotonic()

    def _drop(self, sock: socket.socket, reason: str) -> None:
        with self._lock:
            if sock is not self._sock or self._down.is_set():
                return
            was_logged_on = self._logged_on.is_set()
            self.disconnect_reason = reason
            self._logged_on.clear()
            self._down.set()
            for action in (lambda: sock.shutdown(socket.SHUT_RDWR), sock.close):
                try:
                    action()
                except OSError:
                    pass
        if was_logged_on:
            if self.on_state:
                self.on_state(False, reason)
            if self.auto_reconnect and not self._stopping.is_set():
                self._start_reconnector(self.reconnect_delay)

    def _start_reconnector(self, delay: float) -> None:
        with self._lock:
            if self._reconnector and self._reconnector.is_alive():
                return
            self._reconnector = threading.Thread(target=self._reconnect_loop, args=(delay,),
                                                 daemon=True)
            self._reconnector.start()

    def _reconnect_loop(self, delay: float) -> None:
        last_error = ""
        while not self._stopping.wait(delay):
            try:
                self._open(5.0)
                if self._stopping.is_set():
                    self.abort()
                    return
                # A drop between logon and here found this thread alive and started none.
                if not self._down.wait(0.5):
                    with self._lock:
                        if not self._down.is_set():
                            self._reconnector = None
                            return
            except FixError as error:
                if self.on_state and str(error) != last_error:
                    last_error = str(error)
                    self.on_state(False, last_error)
            delay = min(max(delay, self.reconnect_delay) * 1.5, 5.0)

    def _timer_loop(self, sock: socket.socket) -> None:
        interval = self.heartbeat
        if interval <= 0:
            return
        while not self._down.wait(min(0.2, interval / 5)):
            if sock is not self._sock:
                return
            now = time.monotonic()
            silent = now - self._last_received
            try:
                if silent > interval * 2.5 + 1:
                    self._drop(sock, f"no data from server for {silent:.0f}s")
                    return
                if silent > interval * 1.2 + 0.5 and not self._test_pending:
                    self._test_pending = True
                    self.send("1", [(112, self.next_id())])
                elif now - self._last_sent >= interval:
                    self.send("0", [])
            except FixError:
                return

    def _read_loop(self, sock: socket.socket) -> None:
        parser = FrameParser()
        reason = "server closed the connection"
        while not self._down.is_set() and sock is self._sock:
            try:
                data = sock.recv(65536)
            except socket.timeout:
                continue
            except OSError as error:
                reason = f"connection lost: {error}"
                break
            if not data:
                break
            self._last_received = time.monotonic()
            self._test_pending = False
            try:
                for message in parser.feed(data):
                    if sock is not self._sock or self._down.is_set():
                        return
                    self._handle(sock, message)
            except FixError as error:
                reason = str(error)
                break
            except Exception as error:  # a bad message or callback must not kill the reader silently
                reason = f"error handling server data: {error!r}"
                break
        self._drop(sock, reason)

    def _handle(self, sock: socket.socket, msg: Message) -> None:
        kind = msg.msg_type
        sequence = msg.get_int(34)
        if kind in ("A", "0", "1", "2", "3", "4", "5"):
            self.admin_log.append(msg)
            del self.admin_log[:-200]

        if kind == "4" and msg.get(123) != "Y":
            self.next_in = msg.get_int(36, self.next_in)
            return
        if sequence < self.next_in:
            if msg.get(43) == "Y":
                return
            reason = f"MsgSeqNum too low: got {sequence}, expected {self.next_in}"
            try:
                self.send("5", [(58, reason)])
            except FixError:
                pass
            self._drop(sock, reason)
            return
        if sequence > self.next_in:
            # Ask for the gap; the server replays it, this message included.
            if sequence > self._resend_until:
                self._resend_until = sequence
                self.send("2", [(7, self.next_in), (16, 0)])
            if kind not in ("A", "2", "5"):
                return
        else:
            self.next_in = sequence + 1

        if kind == "A":
            self._logged_on.set()
            if self.on_state:
                self.on_state(True, "logged on")
        elif kind == "1":
            self.send("0", [(112, msg.get(112, ""))])
        elif kind == "2":
            self._gap_fill(msg.get_int(7, 1))
        elif kind == "4":
            self.next_in = max(self.next_in, msg.get_int(36))
        elif kind == "5":
            text = msg.get(58, "")
            if not self._logout_sent:
                try:
                    self.send("5", [])
                except FixError:
                    pass
            self._drop(sock, "logged out" + (f" by server: {text}" if text else ""))
        elif kind != "0":
            parsed = parse_app(msg)
            if self.on_message:
                self.on_message(parsed)
            else:
                self.inbox.put(parsed)

    def _gap_fill(self, begin: int) -> None:
        with self._lock:
            # Orders are never replayed: a stale order resent later could trade.
            self._write("4", begin, [(43, "Y"), (122, utc_timestamp()), (123, "Y"),
                                     (36, self.next_out)])

    def receive(self, timeout: float = 2.0) -> Optional[AppMessage]:
        try:
            return self.inbox.get(timeout=timeout)
        except queue.Empty:
            return None

    def new_order(self, symbol: str, side: str, quantity: Number,
                  price: Optional[Number] = None, tif: str = "day",
                  cl_ord_id: Optional[str] = None, ord_type: Optional[str] = None) -> str:
        cl_ord_id = cl_ord_id or self.next_id()
        ord_type = ord_type or ("1" if price is None else "2")
        body = [(11, cl_ord_id), (21, 1), (55, symbol), (54, side_code(side)),
                (60, utc_timestamp()), (38, quantity), (40, ord_type)]
        if price is not None:
            body.append((44, _price_text(price)))
        body.append((59, {"day": 0, "ioc": 3, "fok": 4}[tif]))
        self.send("D", body)
        return cl_ord_id

    def cancel(self, orig_cl_ord_id: str, symbol: str, side: str,
               cl_ord_id: Optional[str] = None) -> str:
        cl_ord_id = cl_ord_id or self.next_id()
        self.send("F", [(41, orig_cl_ord_id), (11, cl_ord_id), (55, symbol),
                        (54, side_code(side)), (60, utc_timestamp())])
        return cl_ord_id

    def replace(self, orig_cl_ord_id: str, symbol: str, side: str, quantity: Number,
                price: Number, cl_ord_id: Optional[str] = None) -> str:
        cl_ord_id = cl_ord_id or self.next_id()
        self.send("G", [(41, orig_cl_ord_id), (11, cl_ord_id), (21, 1), (55, symbol),
                        (54, side_code(side)), (60, utc_timestamp()), (38, quantity), (40, 2),
                        (44, _price_text(price))])
        return cl_ord_id

    def subscribe(self, symbols: Union[str, Sequence[str]], depth: int = 0,
                  request_type: int = 1, md_req_id: Optional[str] = None) -> str:
        """request_type: 0 snapshot, 1 snapshot plus updates, 2 unsubscribe."""
        symbols = [symbols] if isinstance(symbols, str) else list(symbols)
        md_req_id = md_req_id or self.next_id()
        body = [(262, md_req_id), (263, request_type), (264, depth)]
        if request_type == 1:
            body.append((265, 1))
        body += [(267, 3), (269, 0), (269, 1), (269, 2), (146, len(symbols))]
        body += [(55, symbol) for symbol in symbols]
        self.send("V", body)
        return md_req_id
