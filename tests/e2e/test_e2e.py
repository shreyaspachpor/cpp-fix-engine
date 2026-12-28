"""End-to-end tests over real FIX connections. Set EXCHANGE_SERVER to the server binary."""

import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

try:
    import resource
except ImportError:
    resource = None  # Windows

ROOT = Path(__file__).resolve().parents[2]
CLIENTS = ROOT / "clients"
sys.path.insert(0, str(CLIENTS))

import fixlib  # noqa: E402

SERVER = os.environ.get("EXCHANGE_SERVER")
ACCOUNTS = [f"E2E{n}" for n in range(1, 4)]


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


class Server:
    def __init__(self, journal=None):
        self.directory = tempfile.mkdtemp(prefix="exch-e2e-")
        self.port = free_port()
        config = (ROOT / "config" / "fix_session.cfg").read_text(encoding="utf-8")
        lines = [f"SocketAcceptPort={self.port}" if line.startswith("SocketAcceptPort=") else line
                 for line in config.splitlines()]
        for account in ACCOUNTS:
            lines += ["", "[SESSION]", f"TargetCompID={account}"]
        path = Path(self.directory) / "fix.cfg"
        path.write_text("\n".join(lines) + "\n", encoding="utf-8")
        args = [os.path.abspath(SERVER), "--no-web", "--fix-config", str(path),
                "--config", str(ROOT / "config" / "exchange.json")]
        if journal:
            args += ["--journal", str(journal)]
        self.log = open(Path(self.directory) / "server.log", "w+b")
        self.process = subprocess.Popen(args, cwd=self.directory, stdout=self.log,
                                        stderr=subprocess.STDOUT)
        try:
            self._wait_ready()
        except BaseException:
            self.stop()
            raise

    def _wait_ready(self):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                break
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.2).close()
                return
            except OSError:
                time.sleep(0.05)
        self.log.seek(0)
        raise RuntimeError("server did not start:\n" + self.log.read().decode(errors="replace"))

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(5)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        self.log.close()
        shutil.rmtree(self.directory, ignore_errors=True)


def require_server():
    if not SERVER:
        raise unittest.SkipTest("set EXCHANGE_SERVER to the exchange_server binary to run e2e tests")


shared = None


def setUpModule():
    global shared
    require_server()
    shared = Server()


def tearDownModule():
    if shared:
        shared.stop()


class Client:
    def __init__(self, account, port, heartbeat=30):
        self.session = fixlib.Session(account, port=port, heartbeat=heartbeat)
        self.session.connect()

    def next(self, kind=fixlib.ExecutionReport, timeout=3.0):
        deadline = time.monotonic() + timeout
        while True:
            event = self.session.receive(max(0.0, deadline - time.monotonic()))
            if event is None:
                raise AssertionError(f"no {kind.__name__}; {self.session.disconnect_reason}")
            if isinstance(event, kind):
                return event

    def quiet(self, seconds=0.3):
        return self.session.receive(seconds)

    def snapshot(self, symbol):
        request = self.session.subscribe(symbol, request_type=0)
        while True:
            snapshot = self.next(fixlib.Snapshot)
            if snapshot.md_req_id == request:
                return snapshot


class Base(unittest.TestCase):
    """Each test starts with an empty book and leaves it empty."""

    symbol = "INFY"

    def setUp(self):
        self.clients = []
        self.one = self.connect(ACCOUNTS[0])
        self.two = self.connect(ACCOUNTS[1])
        self.resting = []

    def connect(self, account, heartbeat=30, port=None):
        client = Client(account, port or shared.port, heartbeat)
        self.clients.append(client)
        return client

    def tearDown(self):
        for client, cl_ord_id, side in self.resting:
            if client.session.connected:
                client.session.cancel(cl_ord_id, self.symbol, side)
        time.sleep(0.05)
        for client in self.clients:
            client.session.close()

    def order(self, client, side, quantity, price=None, tif="day", **extra):
        cl_ord_id = client.session.new_order(self.symbol, side, quantity, price, tif, **extra)
        self.resting.append((client, cl_ord_id, side))
        return cl_ord_id

    def rest(self, client, side, quantity, price):
        cl_ord_id = self.order(client, side, quantity, price)
        self.assertEqual(client.next().exec_type, "0")
        return cl_ord_id

    def assertReport(self, report, **expected):
        actual = {name: getattr(report, name) for name in expected}
        self.assertEqual(actual, expected, str(report.message))


class OrderTest(Base):
    def test_rest_and_partial_fill(self):
        sell = self.rest(self.one, "sell", 100, 1500.0)
        buy = self.order(self.two, "buy", 40, 1502.0)
        self.assertReport(self.two.next(), cl_ord_id=buy, exec_type="0", cum_qty=0, leaves_qty=40)
        self.assertReport(self.two.next(), exec_type="2", last_qty=40, last_px=1500.0,
                          cum_qty=40, leaves_qty=0, avg_px=1500.0)
        self.assertReport(self.one.next(), cl_ord_id=sell, exec_type="1", last_qty=40,
                          cum_qty=40, leaves_qty=60)

    def test_sweep_has_average_price(self):
        for offset, quantity in enumerate((10, 20, 30)):
            self.rest(self.one, "sell", quantity, 1500.0 + offset * 0.05)
        self.order(self.two, "buy", 45, 1500.10)
        self.two.next()
        fills = [self.two.next() for _ in range(3)]
        self.assertEqual([(f.last_qty, f.last_px) for f in fills],
                         [(10, 1500.0), (20, 1500.05), (15, 1500.10)])
        self.assertEqual(fills[-1].cum_qty, 45)
        self.assertAlmostEqual(fills[-1].avg_px, (10 * 1500 + 20 * 1500.05 + 15 * 1500.10) / 45, 4)

    def test_replace_and_cancel(self):
        first = self.rest(self.one, "buy", 50, 1490.0)
        second = self.one.session.replace(first, self.symbol, "buy", 70, 1491.0)
        self.assertReport(self.one.next(), cl_ord_id=second, orig_cl_ord_id=first, exec_type="5",
                          quantity=70, price=1491.0, leaves_qty=70)
        self.assertEqual(self.one.snapshot(self.symbol).bids, [(1491.0, 70, 1)])
        third = self.one.session.cancel(second, self.symbol, "buy")
        self.assertReport(self.one.next(), cl_ord_id=third, orig_cl_ord_id=second,
                          exec_type="4", leaves_qty=0)
        self.assertEqual(self.one.snapshot(self.symbol).bids, [])
        self.one.session.cancel(second, self.symbol, "buy")
        reject = self.one.next(fixlib.CancelReject)
        self.assertEqual((reject.response_to, reject.reason), ("1", "0"), reject.text)

    def test_risk_refusal(self):
        for quantity, price in [(20000, 1500.0), (100, 1700.0), (5000, 1500.0)]:
            self.order(self.one, "buy", quantity, price)
            report = self.one.next()
            self.assertEqual(report.exec_type, "8", str(report.message))
            self.assertTrue(report.text)
        self.assertEqual(self.one.snapshot(self.symbol).bids, [])

    def test_bad_quantities_and_prices(self):
        for quantity in ("1.5", "-10", "0"):
            self.order(self.one, "buy", quantity, 1500.0)
            report = self.one.next()
            self.assertEqual((report.exec_type, report.text),
                             ("8", "Quantity must be a positive whole number"), quantity)
        self.order(self.one, "buy", 1, "1500.02")
        self.assertIn("tick", self.one.next().text)
        self.assertTrue(self.one.session.connected)

    def test_market_order_needs_no_price(self):
        self.order(self.two, "buy", 10)
        self.assertEqual(self.two.next().exec_type, "0")
        self.assertReport(self.two.next(), exec_type="4", cum_qty=0, leaves_qty=0)
        self.rest(self.one, "sell", 4, 1500.0)
        self.order(self.two, "buy", 10)
        self.assertEqual(self.two.next().exec_type, "0")
        self.assertReport(self.two.next(), last_qty=4, last_px=1500.0)
        self.assertReport(self.two.next(), exec_type="4", cum_qty=4, leaves_qty=0)

    def test_ioc_cancels_remainder(self):
        self.rest(self.one, "sell", 10, 1500.0)
        self.order(self.two, "buy", 25, 1500.0, "ioc")
        self.two.next()
        self.assertEqual(self.two.next().last_qty, 10)
        self.assertReport(self.two.next(), exec_type="4", cum_qty=10, leaves_qty=0)
        self.assertEqual(self.two.snapshot(self.symbol).bids, [])

    def test_fill_or_kill(self):
        self.rest(self.one, "sell", 30, 1500.0)
        self.order(self.two, "buy", 100, 1500.0, "fok")
        self.two.next()
        self.assertReport(self.two.next(), exec_type="4", cum_qty=0)
        self.order(self.two, "buy", 30, 1500.0, "fok")
        self.two.next()
        self.assertReport(self.two.next(), exec_type="2", cum_qty=30)

    def test_self_trade_prevention(self):
        self.rest(self.one, "sell", 30, 1500.0)
        self.order(self.one, "buy", 10, 1500.0)
        self.one.next()
        self.assertReport(self.one.next(), exec_type="4", cum_qty=0, text="Self-trade prevented")
        self.assertEqual(self.one.snapshot(self.symbol).asks, [(1500.0, 30, 1)])

    def test_foreign_cancel_and_privacy(self):
        sell = self.rest(self.one, "sell", 30, 1500.0)
        self.assertIsNone(self.two.quiet(), "another account saw this order's report")
        self.two.session.cancel(sell, self.symbol, "sell")
        reject = self.two.next(fixlib.CancelReject)
        self.assertEqual((reject.reason, reject.text), ("1", "Unknown order"))
        self.two.session.replace(sell, self.symbol, "sell", 10, 1500.0)
        self.assertEqual(self.two.next(fixlib.CancelReject).reason, "1")
        self.assertIsNone(self.one.quiet(), "owner was told about another account's request")
        self.assertEqual(self.one.snapshot(self.symbol).asks, [(1500.0, 30, 1)])

    def test_duplicate_cl_ord_id(self):
        first = self.rest(self.one, "buy", 1, 1490.0)
        self.order(self.one, "buy", 1, 1490.0, cl_ord_id=first)
        self.assertReport(self.one.next(), exec_type="8", text="Duplicate ClOrdID")
        self.assertEqual(self.one.snapshot(self.symbol).bids, [(1490.0, 1, 1)])

    def test_market_data_incrementals_match_snapshot(self):
        self.rest(self.one, "buy", 5, 1490.0)
        request = self.two.session.subscribe(self.symbol)
        book = fixlib.Book()
        book.apply_snapshot(self.two.next(fixlib.Snapshot))
        second = self.rest(self.one, "buy", 7, 1491.0)
        self.rest(self.one, "sell", 9, 1500.0)
        self.rest(self.one, "sell", 3, 1501.0)
        self.order(self.one, "buy", 2, 1489.0)
        self.one.session.replace(second, self.symbol, "buy", 4, 1492.0)
        self.order(self.two, "buy", 11, 1501.0)
        trades = []
        while True:
            event = self.two.session.receive(0.5)
            if event is None:
                break
            if isinstance(event, fixlib.Incremental):
                self.assertEqual(event.md_req_id, request)
                for entry in event.entries:
                    book.apply(entry)
                    if entry.entry_type == "2":
                        trades.append((entry.price, entry.quantity))
        fresh = self.one.snapshot(self.symbol)
        self.assertEqual(book.bid_levels(), [(p, q) for p, q, _ in fresh.bids])
        self.assertEqual(book.ask_levels(), [(p, q) for p, q, _ in fresh.asks])
        self.assertEqual(trades, [(1500.0, 9), (1501.0, 2)])
        self.assertEqual(book.last, fresh.last[0])

    def test_unknown_symbol_subscription(self):
        self.one.session.subscribe("NOPE")
        self.assertIn("NOPE", self.one.next(fixlib.MarketDataReject).text)


class SessionTest(Base):
    def test_idle_session_stays_connected(self):
        idle = self.connect(ACCOUNTS[2], heartbeat=1)
        time.sleep(3.6)
        self.assertTrue(idle.session.connected, idle.session.disconnect_reason)
        self.assertIn("0", [m.msg_type for m in idle.session.admin_log])
        idle.session.send("1", [(112, "are-you-there")])
        time.sleep(0.3)
        self.assertIn("are-you-there", [m.get(112) for m in idle.session.admin_log])

    def test_bad_checksum_is_ignored(self):
        session = self.one.session
        now = fixlib.utc_timestamp()
        good = fixlib.encode("D", [
            (49, session.sender), (56, "EXCHANGE"), (34, session.next_out), (52, now),
            (11, "corrupt-1"), (21, 1), (55, self.symbol), (54, 1), (60, now), (38, 1), (40, 2),
            (44, "1490.00")])
        session._sock.sendall(good[:-4] + b"%03d\x01" % ((int(good[-4:-1]) + 1) % 256))
        self.assertIsNone(self.one.quiet())
        self.rest(self.one, "buy", 2, 1490.0)
        self.assertEqual(self.one.snapshot(self.symbol).bids, [(1490.0, 2, 1)])

    def test_resend_request_from_either_side(self):
        session = self.one.session
        session.send("2", [(7, 1), (16, 0)])
        time.sleep(0.2)
        self.assertIn("4", [m.msg_type for m in session.admin_log])
        session.next_out += 3  # the server sees a gap and asks us to fill it
        session.send("0", [])
        time.sleep(0.5)
        self.assertIn("2", [m.msg_type for m in session.admin_log])
        self.rest(self.one, "buy", 1, 1490.0)

    def test_orders_survive_logout_and_reconnect(self):
        first = self.rest(self.one, "buy", 5, 1490.0)
        self.one.session.close()
        self.assertFalse(self.one.session.connected)
        self.one.session.connect()
        self.one.session.cancel(first, self.symbol, "buy")
        self.assertEqual(self.one.next().exec_type, "4")

    def test_auto_reconnect_after_drop(self):
        states = []
        session = fixlib.Session(ACCOUNTS[2], port=shared.port, reconnect_delay=0.2,
                                 on_state=lambda up, why: states.append(up))
        self.addCleanup(session.close)
        session.start()
        self.assertTrue(session._logged_on.wait(3))
        session.abort()
        deadline = time.monotonic() + 5
        while states.count(True) < 2 and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(states[:3], [True, False, True])


class HostilePeerTest(unittest.TestCase):
    """Raw sockets that break the protocol. The server drops them and keeps serving others."""

    def connect(self):
        sock = socket.create_connection(("127.0.0.1", shared.port), timeout=15)
        self.addCleanup(sock.close)
        return sock

    def send_logon(self, sock, interval):
        sock.sendall(fixlib.encode("A", [
            (49, ACCOUNTS[2]), (56, "EXCHANGE"), (34, 1), (52, fixlib.utc_timestamp()), (98, 0),
            (108, interval), (141, "Y")]))

    def assertDropped(self, sock):
        try:
            while sock.recv(4096):
                pass
        except socket.timeout:
            self.fail("the connection is still open")
        except OSError:
            pass  # reset instead of closed

    def assertServing(self):
        self.assertIsNone(shared.process.poll(), "the server died")
        client = Client(ACCOUNTS[2], shared.port)
        self.assertTrue(client.session.connected)
        client.session.close()

    def test_unusable_heartbeat_interval_is_refused(self):
        for interval in ("99999999999", "-1", "1.5", "abc"):
            with self.subTest(interval=interval):
                sock = self.connect()
                self.send_logon(sock, interval)
                self.assertDropped(sock)
                self.assertServing()

    def test_endless_message_is_cut_off(self):
        for start in (b"", b"8=FIX.4.2\x019=999999999\x01"):
            with self.subTest(start=start):
                sock = self.connect()
                started = time.monotonic()
                try:
                    sock.sendall(start + b"A" * (64 << 20))
                except OSError:
                    pass  # cut off part way; Windows buffers it all and reports success
                self.assertDropped(sock)
                self.assertLess(time.monotonic() - started, 5, "only the logon limit applied")
                self.assertServing()

    def test_connection_without_logon_is_closed(self):
        silent = self.connect()
        malformed = self.connect()
        self.send_logon(malformed, "")  # rejected, but names an account and so holds its session
        started = time.monotonic()
        self.assertDropped(silent)
        self.assertGreater(time.monotonic() - started, 5)
        self.assertDropped(malformed)
        self.assertServing()

    @unittest.skipUnless(hasattr(resource, "prlimit"), "needs Linux's prlimit")
    def test_logons_work_again_after_running_out_of_descriptors(self):
        server = Server()
        self.addCleanup(server.stop)
        in_use = len(os.listdir(f"/proc/{server.process.pid}/fd"))
        resource.prlimit(server.process.pid, resource.RLIMIT_NOFILE, (in_use + 5, in_use + 5))
        flood = [socket.create_connection(("127.0.0.1", server.port)) for _ in range(20)]
        time.sleep(0.5)
        for sock in flood:
            sock.close()
        client = Client(ACCOUNTS[0], server.port)
        self.assertTrue(client.session.connected)
        client.session.close()


class ScriptTest(unittest.TestCase):
    def run_script(self, *args, **kwargs):
        env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1", PYTHONIOENCODING="utf-8")
        return subprocess.run([sys.executable, *map(str, args)], capture_output=True, env=env,
                              encoding="utf-8", timeout=30, **kwargs)

    def test_demo_passes_twice(self):
        for _ in range(2):
            result = self.run_script(CLIENTS / "demo.py", "--fast", "--port", shared.port,
                                     "--web-port", free_port())
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("9 of 9 checks passed", result.stdout)

    def test_demo_makes_room_in_a_tight_book(self):
        maker = Client(ACCOUNTS[2], shared.port)
        self.addCleanup(maker.session.close)
        placed = []
        for level in range(8):
            for side, price in (("buy", 3199.95 - level * 0.05), ("sell", 3200.0 + level * 0.05)):
                placed.append((maker.session.new_order("TCS", side, 10, price), side))
                maker.next()
        result = self.run_script(CLIENTS / "demo.py", "--fast", "--symbol", "TCS",
                                 "--port", shared.port, "--web-port", free_port())
        for cl_ord_id, side in placed:
            maker.session.cancel(cl_ord_id, "TCS", side)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("gap", result.stdout)

    def test_terminal_reads_commands_from_a_pipe(self):
        script = ("buy 5 3100\nbuy 1.5 3100\nreplace 1 8 3101\nshow\ncancel 1\ncancel 1\n"
                  "nonsense\nquit\n")
        result = self.run_script(CLIENTS / "terminal.py", ACCOUNTS[2], "--port", shared.port,
                                 "--symbol", "TCS", input=script)
        self.assertEqual(result.returncode, 0, result.stderr)
        for expected in ("#1 buy TCS: accepted 5 @ 3100.00", "positive whole number",
                         "replaced, now 8 @ 3101.00", "BID    3101.00        8*",
                         "cancelled (Cancelled by user)", "no working order #1",
                         "unknown command 'nonsense'"):
            self.assertIn(expected, result.stdout)
        self.assertNotIn("\x1b", result.stdout)

    def test_terminal_reports_no_server(self):
        result = self.run_script(CLIENTS / "terminal.py", "--port", free_port(), input="")
        self.assertEqual(result.returncode, 1)
        self.assertIn("cannot connect", result.stderr)


@unittest.skipIf(os.name == "nt", "needs a POSIX pseudo-terminal")
class TerminalScreenTest(Base):
    symbol = "TCS"

    def test_screen_updates_while_typing_and_tty_is_restored(self):
        import pty
        import select
        import termios

        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        before = termios.tcgetattr(slave)
        env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1", COLUMNS="100", LINES="32",
                   TERM="xterm")
        env.pop("NO_COLOR", None)
        process = subprocess.Popen(
            [sys.executable, str(CLIENTS / "terminal.py"), ACCOUNTS[2], "--port",
             str(shared.port), "--symbol", "TCS"], stdin=slave, stdout=slave, stderr=slave, env=env)
        self.addCleanup(process.kill)
        output = bytearray()

        def until(text):
            deadline = time.monotonic() + 5
            while text.encode() not in output:
                self.assertLess(time.monotonic(), deadline,
                                f"{text!r} not shown: {bytes(output[-1500:])!r}")
                if select.select([master], [], [], 0.05)[0]:
                    output.extend(os.read(master, 65536))

        until("logged on as")
        os.write(master, b"buy 7 31")
        until("> buy 7 31")
        output.clear()
        self.rest(self.one, "sell", 123, 3300.0)
        until("123")
        until("> buy 7 31")
        os.write(master, b"00\r")
        until("accepted 7 @ 3100.00")
        output.clear()
        os.write(master, b"cancel all\r")
        until("Cancelled by user")
        process.send_signal(signal.SIGINT)  # what Ctrl+C on a controlling terminal does
        process.wait(5)
        while select.select([master], [], [], 0.1)[0]:
            output.extend(os.read(master, 65536))
        self.assertEqual(process.returncode, 130)
        self.assertEqual(termios.tcgetattr(slave), before)
        self.assertIn(b"\x1b[?1049l", output)


class JournalTest(unittest.TestCase):
    def test_orders_and_positions_recover_after_restart(self):
        require_server()
        with tempfile.TemporaryDirectory() as directory:
            journal = Path(directory) / "journal.log"
            server = Server(journal)
            try:
                one, two = Client(ACCOUNTS[0], server.port), Client(ACCOUNTS[1], server.port)
                resting = one.session.new_order("INFY", "sell", 50, 1500.0)
                one.next()
                two.session.new_order("INFY", "buy", 20, 1500.0)
                two.next()
                two.next()
                one.next()
                one.session.close()
                two.session.close()
                time.sleep(0.5)  # the journal is written by a background thread
            finally:
                server.stop()
            server = Server(journal)
            try:
                one = Client(ACCOUNTS[0], server.port)
                self.assertEqual(one.snapshot("INFY").asks, [(1500.0, 30, 1)])
                self.assertEqual(one.snapshot("INFY").last[0], 1500.0)
                one.session.cancel(resting, "INFY", "sell")
                report = one.next()
                self.assertEqual((report.exec_type, report.cum_qty), ("4", 20), report.text)
                one.session.new_order("INFY", "buy", 1, 1400.0, cl_ord_id=resting)
                self.assertEqual(one.next().text, "Duplicate ClOrdID")
                one.session.close()
            finally:
                server.stop()


if __name__ == "__main__":
    unittest.main()
