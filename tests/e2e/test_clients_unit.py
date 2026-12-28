"""Client tests that need no server: codec, session layer, parser, model and view."""

import socket
import sys
import threading
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "clients"))

import commands  # noqa: E402
import console  # noqa: E402
import fixlib  # noqa: E402
import model  # noqa: E402
import view  # noqa: E402


def message(msg_type, *fields):
    return fixlib.FrameParser().feed(fixlib.encode(msg_type, fields))[0]


def execution(**values):
    tags = {"cl_ord_id": 11, "orig": 41, "exec_type": 150, "side": 54, "symbol": 55,
            "quantity": 38, "price": 44, "last_qty": 32, "last_px": 31, "cum": 14,
            "leaves": 151, "avg": 6, "text": 58}
    return fixlib.parse_app(message("8", *[(tags[k], v) for k, v in values.items()]))


class CodecTest(unittest.TestCase):
    def test_length_checksum_and_order(self):
        data = fixlib.encode("D", [(11, "a"), (55, "INFY"), (58, "x=y")])
        head, _, rest = data.partition(b"\x019=")
        self.assertEqual(head, b"8=FIX.4.2")
        length, _, body = rest.partition(b"\x01")
        self.assertEqual(int(length), len(body) - 7)
        self.assertEqual(int(data[-4:-1]), sum(data[:-7]) % 256)
        parsed = fixlib.FrameParser().feed(data)[0]
        self.assertEqual([t for t, _ in parsed.fields], [8, 9, 35, 11, 55, 58, 10])
        self.assertEqual(parsed.get(58), "x=y")

    def test_framing_byte_by_byte_and_after_garbage(self):
        parser = fixlib.FrameParser()
        stream = b"junk\x01\x008=FI" + fixlib.encode("0", []) + b"more junk" + \
            fixlib.encode("1", [(112, "t")])
        seen = [m.msg_type for i in range(len(stream)) for m in parser.feed(stream[i:i + 1])]
        self.assertEqual(seen, ["0", "1"])

    def test_damaged_frames_are_skipped(self):
        good = fixlib.encode("0", [])
        bad_checksum = good[:-4] + b"%03d\x01" % ((int(good[-4:-1]) + 1) % 256)
        short_length = good.replace(b"\x019=5\x01", b"\x019=3\x01")
        long_length = good.replace(b"\x019=5\x01", b"\x019=900\x01")
        for bad in (bad_checksum, short_length, long_length, b"8=FIX.4.2\x019=zz\x01"):
            parser = fixlib.FrameParser()
            self.assertEqual([m.msg_type for m in parser.feed(bad + good)], ["0"], bad)

    def test_field_separator_cannot_be_injected(self):
        with self.assertRaises(fixlib.FixError):
            fixlib.encode("D", [(11, "a\x0144=1")])

    def test_repeating_groups(self):
        snapshot = fixlib.parse_app(message(
            "W", (262, "r"), (55, "INFY"), (268, 4),
            (269, 0), (270, "10.00"), (271, 5), (346, 2),
            (269, 0), (270, "10.05"), (271, 1), (346, 1),
            (269, 1), (270, "10.10"), (271, 7), (346, 1),
            (269, 2), (270, "10.05")))
        self.assertEqual(snapshot.bids, [(10.05, 1, 1), (10.0, 5, 2)])
        self.assertEqual(snapshot.asks, [(10.1, 7, 1)])
        self.assertEqual(snapshot.last, (10.05, 0))
        update = fixlib.parse_app(message(
            "X", (262, "r"), (268, 3),
            (279, 2), (269, 0), (55, "INFY"), (270, "10.00"), (271, 0),
            (279, 1), (269, 1), (55, "INFY"), (270, "10.10"), (271, 3),
            (279, 0), (269, 2), (55, "INFY"), (270, "10.10"), (271, 4)))
        book = fixlib.Book()
        book.apply_snapshot(snapshot)
        for entry in update.entries:
            book.apply(entry)
        self.assertEqual(book.bid_levels(), [(10.05, 1)])
        self.assertEqual(book.ask_levels(), [(10.1, 3)])
        self.assertEqual(book.last, 10.1)


class FakeAcceptor:
    """Accepts one connection and speaks just enough FIX to test the session."""

    def __init__(self):
        self.server = socket.create_server(("127.0.0.1", 0))
        self.port = self.server.getsockname()[1]
        self.parser = fixlib.FrameParser()
        self.pending = []
        self.sequence = 0
        self.connection = None
        threading.Thread(target=self._logon, daemon=True).start()

    def _logon(self):
        self.connection, _ = self.server.accept()
        self.connection.settimeout(5)
        self.read("A")
        self.send("A", [(98, 0), (108, 1)])

    def send(self, msg_type, fields, sequence=None):
        self.sequence = sequence or self.sequence + 1
        head = [(49, "EXCHANGE"), (56, "T"), (34, self.sequence), (52, fixlib.utc_timestamp())]
        self.connection.sendall(fixlib.encode(msg_type, head + fields))

    def read(self, msg_type):
        while True:
            while self.pending:
                received = self.pending.pop(0)
                if received.msg_type == msg_type:
                    return received
            data = self.connection.recv(4096)
            if not data:
                raise AssertionError("closed while waiting for " + msg_type)
            self.pending += self.parser.feed(data)

    def close(self):
        for sock in (self.connection, self.server):
            if sock:
                sock.close()


class SessionTest(unittest.TestCase):
    def setUp(self):
        self.acceptor = FakeAcceptor()
        self.states = []
        self.session = fixlib.Session("T", port=self.acceptor.port, heartbeat=1,
                                      on_state=lambda up, why: self.states.append((up, why)))
        self.session.connect()

    def tearDown(self):
        self.session.abort()
        self.acceptor.close()

    def test_heartbeat_and_test_request(self):
        self.acceptor.read("0")
        self.acceptor.send("1", [(112, "ping")])
        while True:
            reply = self.acceptor.read("0")
            if reply.get(112) == "ping":
                break

    def test_resend_request_is_answered_with_gap_fill(self):
        self.session.new_order("INFY", "buy", 1, 10.0)
        order = self.acceptor.read("D")
        self.acceptor.send("2", [(7, 1), (16, 0)])
        fill = self.acceptor.read("4")
        self.assertEqual((fill.get(34), fill.get(123), fill.get(43)), ("1", "Y", "Y"))
        self.assertEqual(int(fill.get(36)), int(order.get(34)) + 1)
        self.session.new_order("INFY", "buy", 1, 10.0)
        self.assertEqual(self.acceptor.read("D").get(34), fill.get(36))

    def test_gap_from_server_requests_resend(self):
        self.acceptor.send("8", [(11, "x")], sequence=5)
        request = self.acceptor.read("2")
        self.assertEqual(request.get(7), "2")
        self.acceptor.send("4", [(43, "Y"), (123, "Y"), (36, 6)], sequence=2)
        self.acceptor.send("8", [(11, "y")], sequence=6)
        self.assertEqual(self.session.receive().cl_ord_id, "y")

    def test_server_logout_reports_reason(self):
        self.acceptor.send("5", [(58, "bye now")])
        self.assertTrue(self.session.wait_down(2))
        self.assertIn("bye now", self.session.disconnect_reason)
        time.sleep(0.1)  # the callback runs just after the session is marked down
        self.assertEqual(self.states[-1][0], False)

    def test_silent_server_is_dropped(self):
        self.acceptor.read("1")
        self.assertTrue(self.session.wait_down(6))
        self.assertIn("no data", self.session.disconnect_reason)

    def test_cl_ord_ids_differ_between_sessions(self):
        first = fixlib.Session("T").next_id()
        time.sleep(0.005)
        self.assertNotEqual(first, fixlib.Session("T").next_id())


class CommandTest(unittest.TestCase):
    def test_orders(self):
        self.assertEqual(commands.parse("buy 10 1400.05"),
                         commands.NewOrder("buy", 10, 1400.05, "day"))
        self.assertEqual(commands.parse("SELL 5 ioc"), commands.NewOrder("sell", 5, None, "ioc"))
        self.assertEqual(commands.parse("b 5 10 fok").tif, "fok")
        self.assertEqual(commands.parse("cancel all"), commands.Cancel(None))
        self.assertEqual(commands.parse("cancel #2"), commands.Cancel(2))
        self.assertEqual(commands.parse("replace 1 20 9.5"), commands.Replace(1, 20, 9.5))
        self.assertEqual(commands.parse("switch tcs"), commands.Switch("TCS"))
        self.assertIsNone(commands.parse("   "))

    def test_errors_say_what_is_wrong(self):
        for line, fragment in [
            ("buy 1.5 10", "whole number"), ("buy -5 10", "whole number"),
            ("buy 0 10", "whole number"), ("buy ten", "whole number"),
            ("buy 1 abc", "price must be a number"), ("buy 1 -3", "above zero"),
            ("buy 1 nan", "above zero"), ("buy 1 1.234", "decimals"), ("buy", "usage"),
            ("cancel x", "order number"), ("replace 1 2", "usage"), ("fly", "unknown command"),
            ("quit now", "usage"),
        ]:
            with self.assertRaises(commands.CommandError, msg=line) as caught:
                commands.parse(line)
            self.assertIn(fragment, str(caught.exception), line)


class EditorTest(unittest.TestCase):
    def test_editing_and_history(self):
        editor = console.LineEditor()
        for key in "buz":
            editor.key(key)
        editor.key("BACKSPACE")
        editor.key("y")
        editor.key("LEFT")
        editor.key("LEFT")
        editor.key("DELETE")
        editor.key("u")
        self.assertEqual(editor.key("ENTER"), "buy")
        editor.key("x")
        editor.key("UP")
        self.assertEqual(editor.text, "buy")
        editor.key("DOWN")
        self.assertEqual(editor.text, "x")

    def test_escape_sequences(self):
        self.assertEqual(console.decode_keys("a\x1b[A\x1b[D\x1b[3~\r\x7f\x1b[99Zb"),
                         ["a", "UP", "LEFT", "DELETE", "ENTER", "BACKSPACE", "b"])


class ModelViewTest(unittest.TestCase):
    def state(self):
        state = model.State("T", "h:1", {"INFY": 1500.0, "TCS": 3200.0}, "INFY")
        state.connection_changed(True, "")
        return state

    def test_order_lifecycle_and_position(self):
        state = self.state()
        state.add_order("a", "INFY", "buy", 100, 1500.0)
        state.apply(execution(cl_ord_id="a", exec_type="1", side=1, symbol="INFY", quantity=100,
                              price=1500, last_qty=40, last_px=1500, cum=40, leaves=60, avg=1500))
        self.assertEqual(state.by_number(1).filled, 40)
        self.assertEqual(state.positions["INFY"].net, 40)
        state.apply(execution(cl_ord_id="b", orig="a", exec_type="5", side=1, symbol="INFY",
                              quantity=80, price=1499, cum=40, leaves=40))
        self.assertEqual(state.by_number(1).cl_ord_id, "b")
        state.apply(execution(cl_ord_id="c", orig="b", exec_type="4", side=1, symbol="INFY",
                              quantity=80, cum=40, leaves=0, text="Cancelled by user"))
        self.assertEqual(state.orders, {})

    def test_cancel_reject_removes_closed_orders_only(self):
        state = self.state()
        state.add_order("a", "INFY", "buy", 1, 1.0)
        reject = [(11, "x"), (41, "a"), (434, 1), (58, "no")]
        state.apply(fixlib.parse_app(message("9", *reject, (102, 2))))
        self.assertEqual(len(state.orders), 1)
        state.apply(fixlib.parse_app(message("9", *reject, (102, 0))))
        self.assertEqual(len(state.orders), 0)

    def test_realised_pnl_crossing_zero(self):
        position = model.Position()
        position.fill("buy", 10, 100.0)
        position.fill("sell", 15, 110.0)
        self.assertEqual((position.net, position.avg_cost, position.realized), (-5, 110.0, 100.0))
        self.assertEqual(position.unrealized(100.0), 50.0)

    def test_disconnect_marks_orders_stale(self):
        state = self.state()
        state.add_order("a", "INFY", "buy", 1, 1.0)
        state.connection_changed(False, "gone")
        screen = "\n".join(view.render(state, 100, 30))
        self.assertIn("disconnected", screen)
        self.assertIn("sent ?", screen)

    def test_frame_content_and_size(self):
        state = self.state()
        state.books["INFY"].bids = {150000: 10}
        state.books["INFY"].asks = {150010: 20}
        for number in range(30):
            state.add_order(f"o{number}", "INFY", "buy", 1, 1500.0)
        state.log("something happened")
        for width, height in [(60, 14), (80, 24), (100, 40), (200, 60)]:
            lines = view.render(state, width, height)
            self.assertLessEqual(len(lines), height, (width, height))
            self.assertTrue(all(len(line) < width for line in lines), (width, height))
            screen = "\n".join(lines)
            for expected in ("ASK", "BID", "1500.10", "1500.00", "spread 0.10", "YOUR ORDERS",
                             "POSITION", "[INFY]"):
                self.assertIn(expected, screen, (width, height))
            self.assertEqual("older not shown" in screen, height < 60, (width, height))
        self.assertNotIn("\x1b", screen)

    def test_colours_and_tiny_terminal(self):
        state = self.state()
        state.books["INFY"].bids = {150000: 10}
        state.books["INFY"].asks = {150010: 20}
        screen = view.render(state, 100, 30, color=True)
        self.assertTrue(any("\x1b[32m  BID" in line for line in screen))
        self.assertTrue(any("\x1b[31m  ASK" in line for line in screen))
        small = view.render(state, 30, 8)
        self.assertIn("too small", small[0])
        self.assertLessEqual(len(small), 8)


if __name__ == "__main__":
    unittest.main()
