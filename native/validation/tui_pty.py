#!/usr/bin/env python3
"""Exercise the shipping C++ terminal through a real macOS/Linux pseudoterminal."""

import argparse
import errno
import fcntl
import json
import math
import os
import pty
import re
import select
import signal
import struct
import subprocess
import tempfile
import termios
import threading
import time
from decimal import Decimal
from pathlib import Path

from live_binary import live_test_binary


PALETTE_MARKERS = (b"38;2;", b"38;5;", b"48;2;", b"48;5;")
TRUECOLOR_BID_ASK = (b"38;2;87;235;176", b"38;2;255;141;162")
PALETTE_BID_ASK = (b"38;5;115", b"38;5;210")


class TerminalOutput:
    # The C++ renderer caps the viewport at 160 rows and 512 columns.
    max_rows = 160
    max_line_bytes = 16 * 1024
    max_escape_bytes = 64
    max_tail_bytes = 16 * 1024

    _row_position = re.compile(rb"\x1b\[([0-9]{1,3});1H")
    _sgr = re.compile(rb"\x1b\[[0-9;]*m")
    _markers = (b"\x1b[?1049h", b"\x1b[?1049l", b"\x1b[?25h", b"\x1b[?2004h", b"\x1b[?2004l",
                b"\x1b[?2026h", b"\x1b[?2026l", b"\x1b[>1u", b"\x1b[<u",
                b"\x1b[?1000h", b"\x1b[?1000l", b"\x1b[?1006h", b"\x1b[?1006l",
                b"\x1b]8;;https://", b"\x1b]8;;file://", b"\x1b]8;;\x1b\\",
                b"\x1b]52;", b"External chat is disabled in this build",
                *PALETTE_MARKERS, *TRUECOLOR_BID_ASK, *PALETTE_BID_ASK)
    _marker_overlap = max(map(len, _markers)) - 1

    def __init__(self):
        self.rows = {}
        self.clears = 0
        self.byte_count = 0
        self.tail = b""
        self.observer = None
        self._counts = dict.fromkeys(self._markers, 0)
        self._row = None
        self._line = bytearray()
        self._escape = bytearray()
        self._osc = 0  # 1 inside an operating-system command, 2 after an ESC within it

    def count(self, marker):
        return self._counts[marker]

    @property
    def frame_complete(self):
        # Every frame is one synchronized update: cursor home, then the end mark.
        return self.tail.endswith(b"\x1b[H\x1b[?2026l")

    def _discard_row(self):
        self._row = None
        self._line.clear()

    def _apply_escape(self, received):
        if self._row is not None and self._sgr.fullmatch(self._escape):
            return
        if self._escape == b"\x1b[K" and self._row is not None:
            line = self._line.decode("utf-8", "replace").rstrip()
            self.rows[self._row] = line
            if self.observer:
                self.observer(line, received)
        elif self._escape == b"\x1b[2J":
            self.rows.clear()
            self.clears += 1
        self._discard_row()
        if match := self._row_position.fullmatch(self._escape):
            row = int(match[1])
            if 1 <= row <= self.max_rows:
                self._row = row

    def feed(self, chunk, received):
        self.byte_count += len(chunk)
        # Keep counts after markers leave the diagnostic tail. The prefix
        # completes split markers, and subtracting its matches avoids recounting.
        prefix = self.tail[-self._marker_overlap:]
        joined = prefix + chunk
        for marker in self._markers:
            self._counts[marker] += joined.count(marker) - prefix.count(marker)
        self.tail = (self.tail + chunk)[-self.max_tail_bytes:]

        # Commit only complete row patches. Text runs and CSI sequences are
        # consumed once, and an oversized or malformed patch is discarded.
        pos = 0
        while pos < len(chunk):
            if self._osc:
                # An operating-system command, such as a hyperlink, draws nothing and ends at
                # BEL or at ESC \. The row it sits in carries on after it.
                byte = chunk[pos]
                pos += 1
                if byte == 0x07 or (self._osc == 2 and byte == ord("\\")):
                    self._osc = 0
                else:
                    self._osc = 2 if byte == 0x1b else 1
                continue
            if not self._escape:
                escape_at = chunk.find(b"\x1b", pos)
                end = len(chunk) if escape_at < 0 else escape_at
                if self._row is not None:
                    if len(self._line) + end - pos <= self.max_line_bytes:
                        self._line.extend(chunk[pos:end])
                    else:
                        self._discard_row()
                if escape_at < 0:
                    break
                self._escape.append(0x1b)
                pos = end + 1
                continue

            byte = chunk[pos]
            pos += 1
            if byte == 0x1b:
                self._discard_row()
                self._escape[:] = b"\x1b"
            elif len(self._escape) == 1 and byte == ord("["):
                self._escape.append(byte)
            elif len(self._escape) == 1 and byte == ord("]"):
                self._escape.clear()
                self._osc = 1
            elif len(self._escape) > 1 and 0x40 <= byte <= 0x7e:
                self._escape.append(byte)
                self._apply_escape(received)
                self._escape.clear()
            elif len(self._escape) > 1 and 0x30 <= byte <= 0x3f and len(self._escape) < self.max_escape_bytes - 1:
                self._escape.append(byte)
            else:
                self._discard_row()
                self._escape.clear()


class Terminal:
    def __init__(self, binary, *, live_args=None, fps=60, venues=2, fixture_mode=None, env=None):
        self.master, self.slave = pty.openpty()
        self.original = termios.tcgetattr(self.slave)
        self.output = TerminalOutput()
        # Chat captures the last fully written screen. Exercise split reads
        # deliberately, including splits between route text and cursor-home.
        self.chat_fixture = fixture_mode == "workspace-claude"
        self.seq = 0
        self.input_fd = None
        self.resize(38, 132)
        args = [binary, *live_args] if live_args else [binary]
        read_fd = None
        try:
            if live_args is None:
                read_fd, self.input_fd = os.pipe()
                os.set_blocking(self.input_fd, False)
                args.extend([str(read_fd), str(fps)])
                if venues != 2 or fixture_mode:
                    args.append(str(venues))
                if fixture_mode:
                    args.append(fixture_mode)
            self.child = subprocess.Popen(
                args, executable=binary, stdin=self.slave, stdout=self.slave, stderr=self.slave,
                pass_fds=(read_fd,) if read_fd is not None else (),
                env={**os.environ, "TERM": "xterm-256color", **(env or {})},
                start_new_session=True,
            )
        except BaseException:
            self.close()
            raise
        finally:
            if read_fd is not None:
                os.close(read_fd)

    def __enter__(self):
        return self

    def __exit__(self, error, *_):
        try:
            self.close()
        except subprocess.TimeoutExpired:
            if error is None:
                raise

    def close(self):
        try:
            if hasattr(self, "child") and self.child.poll() is None:
                self.child.kill()
                self.child.wait(timeout=5)
        finally:
            for fd in (self.input_fd, self.slave, self.master):
                if fd is not None:
                    os.close(fd)

    def resize(self, height, width):
        fcntl.ioctl(self.slave, termios.TIOCSWINSZ, struct.pack("HHHH", height, width, 0, 0))
        if hasattr(self, "child"):
            self.child.send_signal(signal.SIGWINCH)

    def receive(self, timeout):
        if not select.select([self.master], [], [], max(0, timeout))[0]:
            return False
        try:
            chunk = os.read(self.master, 257 if self.chat_fixture else 65536)
        except OSError as exc:
            if exc.errno == errno.EIO:
                return False
            raise
        if not chunk:
            return False
        self.output.feed(chunk, time.monotonic_ns())
        return True

    @property
    def screen(self):
        return "\n".join(self.output.rows[row] for row in sorted(self.output.rows))

    def until(self, predicate, description, timeout=4):
        deadline = time.monotonic() + timeout
        while (self.chat_fixture and not self.output.frame_complete) or not predicate(self.screen):
            if time.monotonic() >= deadline or (self.child.poll() is not None and not self.receive(0)):
                raise AssertionError(f"Missing {description}; exit={self.child.poll()}\n{self.screen}\n"
                                     f"Last terminal bytes {self.output.tail[-320:]!r}")
            self.receive(min(0.05, deadline - time.monotonic()))

    def send(self, event, **fields):
        self.seq += 1
        row = {"event": event, "schema_version": 1, "seq": self.seq, **fields}
        payload = (json.dumps(row, separators=(",", ":")) + "\n").encode()
        deadline = time.monotonic() + 3
        while payload:
            if not select.select([], [self.input_fd], [], max(0, deadline - time.monotonic()))[1]:
                raise AssertionError("TUI fixture stopped processing input")
            try:
                payload = payload[os.write(self.input_fd, payload):]
            except BlockingIOError:
                continue

    def keys(self, data):
        os.write(self.master, data)

    def fill_output(self):
        # Open an independent file description so setting O_NONBLOCK leaves
        # the child's descriptor flags intact. The master remains unread.
        # EAGAIN confirms that the terminal writer faces backpressure.
        fd = os.open(os.ttyname(self.slave), os.O_WRONLY | os.O_NONBLOCK | os.O_NOCTTY)
        try:
            added = 0
            while added < 4 * 1024 * 1024:
                try:
                    added += os.write(fd, b" " * 4096)
                except BlockingIOError:
                    return
            raise AssertionError("PTY did not saturate during stalled-reader test")
        finally:
            os.close(fd)

    def finish(self, expected, timeout=4, drain=True):
        deadline = time.monotonic() + timeout
        while self.child.poll() is None and time.monotonic() < deadline:
            if drain:
                self.receive(0.02)
            else:
                time.sleep(0.01)
        # A crash is told by any failing status: the signal itself, or a sanitizer's own exit code.
        code = self.child.poll()
        if not (expected(code) if callable(expected) else code == expected):
            wanted = "a failing status" if callable(expected) else expected
            raise AssertionError(f"exit {code}, expected {wanted}; screen={self.screen}")
        while self.receive(0):
            pass
        self.check_mode()
        assert self.output.count(b"\x1b[?1049l") and self.output.count(b"\x1b[?25h"), "screen cleanup missing"
        entered = self.output.count(b"\x1b[?1049h")
        assert self.output.count(b"\x1b[>1u") == entered and self.output.count(b"\x1b[<u") == entered, \
            "the keyboard mode was not pushed and popped once per screen"
        assert self.output.count(b"\x1b[?2026l") >= self.output.count(b"\x1b[?2026h") > 0, \
            "a synchronized frame was left open"
        # Each screen that was entered was also left, and leaving switches the mouse off whether
        # or not it was on, so a click after the program has gone types nothing at the shell.
        assert self.output.count(b"\x1b[?1000h") == self.output.count(b"\x1b[?1006h"), \
            "the mouse was asked for without its SGR form"
        assert self.output.count(b"\x1b[?1000l") == self.output.count(b"\x1b[?1006l") >= entered, \
            "mouse reporting was left on"

    def check_mode(self):
        after = termios.tcgetattr(self.slave)
        # Darwin sets PENDIN when switching back to canonical input.
        flag = getattr(termios, "PENDIN", 0)
        after[3] &= ~flag
        original = self.original.copy()
        original[3] &= ~flag
        assert after == original, f"terminal attributes not restored: {after} vs {original}"


def now_ms():
    return time.time_ns() // 1_000_000


def plain(screen):
    """The screen with digit grouping removed: the overview groups prices in threes where they fit."""
    return re.sub(r"(?<=\d),(?=\d{3}(?!\d))", "", screen)


def start(t, *, dense=False):
    feeds = [{"venue": v, "product": p, "channel": c, "base": "BTC", "quote": "USD"}
             for v, p in (("kraken", "BTC/USD"), ("coinbase", "BTC-USD")) for c in ("book", "trade")]
    if dense:
        feeds += [{"venue": "bithumb", "product": "KRW-BTC", "channel": c, "base": "BTC", "quote": "KRW"}
                  for c in ("book", "trade")]
    omitted = []
    if dense:
        omitted = [{"venue": venue, "channels": ["book", "trade"], "reason": f"{venue}_feed_unavailable"}
                   for venue in ("gopax", "omission1", "omission2", "omission3", "omission4", "omission5")]
    t.send("start", feeds=feeds, asset="BTC", quote="USD", size="0.01", max_age_ms=15000, max_skew_ms=2000,
           omitted_venues=omitted)


def book(t, bid, venue="kraken", observed=None, asset="BTC"):
    ts = now_ms() if observed is None else observed
    product = f"{asset}/USD" if venue == "kraken" else f"{asset}-USD"
    native = ("XBTUSD" if asset == "BTC" else f"{asset}USD") if venue == "kraken" else product
    t.send("book", venue=venue, product=product, channel="book",
           state="synchronized", epoch=1, updates=t.seq, gaps=0, received_ms=ts, as_of_ms=ts, exchange_ms=ts,
           oldest_observation_ms=ts, native_market_id=native,
           base=asset, quote="USD", ready=True, quality="usable", synchronized=True,
           bids=[[str(bid), "1.25"]], asks=[["99000", "2.75"]], spot_spreads=[],
           spot_comparison_coverage={"evaluated": 0})


def trades(t, price):
    t.send("trade", venue="kraken", product="BTC/USD", base="BTC", quote="USD", channel="trade",
           state="subscribed", epoch=1, received_ms=now_ms(), time_ms=now_ms(), side="buy",
           side_basis="taker", id=str(t.seq), amount="0.125", price=str(price))


def pointer(t):
    """The mouse, the editing keys and the help screen, on the two-venue overview."""
    focused = lambda name: lambda s: re.search(fr"(?im)^\s*>\s*{name}\b", s)
    assert t.output.count(b"\x1b[?1000h") == 1 and t.output.count(b"\x1b[?1006h") == 1, "mouse not requested"
    # A terminal row is counted from one, as the mouse reports it.
    row = next(i for i, text in enumerate(t.screen.splitlines(), 1) if re.match(r"\s*coinbase\b", text))
    ladder = next(i for i, text in enumerate(t.screen.splitlines(), 1) if "Bid USD" in text)
    # The left button going down on a venue focuses it; its release, a drag and the other buttons do nothing.
    t.keys(b"\x1b[<2;10;%dM\x1b[<32;10;%dM\x1b[<0;10;%dm" % (row, row, row))
    t.keys(b"\x1b[<0;10;%dM\x1b[<0;10;%dm" % (row, row))
    t.until(focused("coinbase"), "a click focused the venue under it")
    # The wheel over the venue list moves the focus and stops at the first venue.
    t.keys(b"\x1b[<64;10;%dM" % row * 3)
    t.until(focused("kraken"), "the wheel moved the focus back and stopped at the top")
    # Over the book it turns the book's page, which here has one, and leaves the focus alone.
    t.keys(b"\x1b[<65;10;%dM" % ladder)
    # End and Home, in the forms terminals send them.
    for end, home in ((b"\x1b[F", b"\x1b[H"), (b"\x1b[4~", b"\x1b[1~"), (b"\x1bOF", b"\x1bOH"),
                      (b"\x1b[1;1F", b"\x1b[7~")):
        t.keys(end)
        t.until(focused("coinbase"), f"End as {end!r}")
        t.keys(home)
        t.until(focused("kraken"), f"Home as {home!r}")
    # A terminal without the SGR form reports with three raw bytes, here the letters that would
    # quit and open the help. They are dropped.
    t.keys(b"\x1b[Mqhq")
    t.keys(b"h")
    t.until(lambda s: "READING IT" in s and "vs best" in s and "ORDER BOOK" not in s, "help screen")
    assert t.child.poll() is None, "a mouse report was read as keys"
    t.keys(b"\x1b[<0;10;5M\x1b[6~\x1b[5~")
    t.until(lambda s: "READING IT" in s, "a click and the paging keys leave the help open")
    t.keys(b"\x1b")
    t.until(lambda s: "ORDER BOOK" in s and "READING IT" not in s, "Escape closed the help")
    t.keys(b"?")
    t.until(lambda s: "READING IT" in s, "? opens the help where there is no chat")
    t.keys(b"?")
    t.until(lambda s: "ORDER BOOK" in s and focused("kraken")(s), "the same key closed the help")
    # m gives the mouse back to the terminal, and takes it again.
    t.keys(b"m")
    t.until(lambda s: t.output.count(b"\x1b[?1000l") == 1 and t.output.count(b"\x1b[?1006l") == 1,
            "mouse off")
    t.keys(b"m")
    t.until(lambda s: t.output.count(b"\x1b[?1000h") == 2 and t.output.count(b"\x1b[?1006h") == 2, "mouse on")


def exercise(binary):
    with Terminal(binary) as t:
        start(t)
        book(t, 77881)
        book(t, 77883, venue="coinbase")
        trades(t, "77882.55")
        t.until(lambda s: all(x in s for x in ("77,881", "77,883", "77,882.55")), "live prices and print")
        t.until(lambda s: all(x in s for x in ("ORDER BOOK  kraken BTC/USD", "spread 21,119 USD", "Bid USD",
                                               "last 77,882.55", "OPPORTUNITIES", "BUY")),
                "focused quotes, exact inside spread and individual print")
        # Coinbase bids 77883 against Kraken's 77881, which is 0.26 bps more; both ask the same.
        t.until(lambda s: re.search(r"(?m)^\s*>\s*kraken\s+BTC/USD\s+77,881\s+-0\.26\s+99,000\s+best\b", s)
                and re.search(r"(?m)^\s*coinbase\s+BTC-USD\s+77,883\s+best\s+99,000\s+best\b", s)
                and re.search(r"Top of book\s+USD\s+buy \S+\s+99,000\s+>\s+sell coinbase\s+77,883\s+-2133 bps", s),
                "each venue measured against the best bid and ask, and the gap between the two best")
        panels = lambda s: next(row for row in s.splitlines() if "ORDER BOOK" in row)
        assert "TRADE TAPE" in panels(t.screen)
        assert re.search(r"(?m)^\s*77,881\s+1\.25\s+[#█▐▌:]+[│|][#█▐▌:]+\s+2\.75\s+99,000\b",
                         t.screen), "both depth bars and their native prices and sizes must share the ladder"
        opened = t.output.count(b"\x1b]8;;https://")
        if os.environ.get("NO_COLOR"):
            assert not any(map(t.output.count, PALETTE_MARKERS)), "NO_COLOR emitted palette changes"
            assert not opened and not t.output.count(b"\x1b]8;;\x1b\\"), "NO_COLOR emitted a hyperlink"
        else:
            # A venue's name links to its documentation, and every link opened is closed. The
            # rows read above came through with their links, so a link does not hide its row.
            assert opened and t.output.count(b"\x1b]8;;\x1b\\") == opened, "venue links missing or left open"
            truecolor = os.environ.get("COLORTERM") in ("truecolor", "24bit")
            colors = TRUECOLOR_BID_ASK if truecolor else PALETTE_BID_ASK
            assert all(map(t.output.count, colors)), "bid and ask colors are missing"
        pointer(t)
        t.resize(24, 80)
        t.until(lambda s: "ORDER BOOK" in s and "TRADE TAPE" in s and "TRADE TAPE" not in panels(s)
                and "q quit" in s,
                "stacked laptop dashboard")
        t.keys(b"v")
        t.until(lambda s: "Recent trades" in s, "full numerical detail view")
        t.resize(38, 132)
        assert not termios.tcgetattr(t.slave)[3] & (termios.ICANON | termios.ECHO), "keyboard not in cbreak"
        t.keys(b"j")
        t.until(lambda s: re.search(r"(?im)^\s*>\s*coinbase\b", s), "focused Coinbase row")
        t.keys(b"\x1b[A")
        t.until(lambda s: re.search(r"(?im)^\s*>\s*kraken\b", s), "focused Kraken row")
        t.resize(6, 34)
        t.until(lambda s: "resize" in s.lower() and "77881" not in s, "cleared small-screen guidance")
        t.resize(38, 132)
        t.until(lambda s: "77881" in s and "resize" not in s.lower(), "repaint after resize")
        edge = {"buy_venue": "kraken", "sell_venue": "coinbase", "base": "BTC", "quote": "USD",
                "size": "0.01", "gross_quote": "0.17", "fee_adjusted_quote": "0.09",
                "gross_bps": "0.4", "classification": "positive_after_fees"}
        opened = now_ms()
        t.send("opportunity", state="open", as_of_ms=opened, opened_ms=opened, **edge)
        t.send("opportunity", state="closed", as_of_ms=opened + 1, opened_ms=opened, **edge)
        t.until(lambda s: re.search(r"CLOSED\s+(?:1ms\s+)?kraken>coinbase", s)
                and "net 0.09 USD" in s, "transient directed opportunity retained")
        t.send("gap", venue="kraken", product="BTC/USD", channel="book", epoch=1, gaps=1,
               state="gap", received_ms=now_ms(), reason="bad\x1b]52;c;YWJj\x07data", ready=False)
        t.until(lambda s: re.search(r">\s*kraken\s+BTC/USD\s+-\s+-\s+GAP\b", s)
                and "77881" not in s and "YWJj" in s,
                "invalidated depth and sanitized source reason after gap")
        assert not t.output.count(b"\x1b]52;"), "market field injected a terminal sequence"
        t.send("local_gap", scope="output", reason="queue_overflow", first_missing=t.seq + 1,
               last_missing=t.seq + 1, count=1, as_of_ms=now_ms())
        t.until(lambda s: "output 1" in s and "77883" not in s and "LOST" in s,
                "consumer loss invalidated previous depth")
        book(t, 77891, venue="coinbase")
        t.until(lambda s: "output 1" in s and "77891" in s and "77881" not in s,
                "independent venue recovery with retained local loss")
        t.keys(b"q")
        t.finish(0)
    with Terminal(binary, venues=14) as t:
        start(t, dense=True)
        t.keys(b"v")
        t.resize(10, 54)
        ts = now_ms()
        t.send("book", venue="bithumb", product="KRW-BTC", channel="book", base="BTC", quote="KRW",
               epoch=1, quality="usable", oldest_observation_ms=ts, as_of_ms=ts,
               bids=[[f"{97303123 - i}.00", "0.0102009"] for i in range(15)],
               asks=[[f"{97304000 + i}.00", "3.01020"] for i in range(15)])
        trade = {"venue": "bithumb", "product": "KRW-BTC", "channel": "trade", "base": "BTC", "quote": "KRW",
                 "epoch": 1, "time_ms": ts, "side": "buy", "price": "97303300.00", "amount": "0.01"}
        t.send("trade", **trade, id="native:a-7")
        t.send("trade", **trade, id=None)
        t.send("aggregate_trade", **trade, id="venue-aggregate")
        t.until(lambda s: "1-2/14" in s, "collapsed market grid")
        t.keys(b"k")
        t.until(lambda s: all(part in s for part in ("> bithumb", "13-14/14", "KRW-BTC   price KRW",
                                                    "97303123.00", "97303300.00", "q quit", "Skipped gopax")),
                "last market, quote, book, latest trade, omissions and controls at 54x10")
        t.keys(b"]" * 20)
        t.until(lambda s: "Depth 15/15" in s and "Bid 97303109.00" in s and "Ask 97304014.00" in s,
                "last native depth level at 54x10")
        t.keys(b".")
        t.until(lambda s: "Trades 2/2" in s and "#native:a-7" in s, "older native trade at 54x10")
        t.keys(b"o")
        t.until(lambda s: "gopax_feed_unavailable" in s and "lines 1-8/12" in s, "omission panel at 54x10")
        t.keys(b"]")
        t.until(lambda s: "omission5_feed_unavailable" in s and "lines 9-12/12" in s,
                "last skipped venue and reason at 54x10")
        t.keys(b"o")
        t.until(lambda s: "> bithumb" in s and "Depth 15/15" in s, "back to focused market and depth page")
        t.keys(b"[" * 20 + b",")
        t.until(lambda s: "Depth 1/15" in s and "Trades 1/2" in s, "return to latest depth and tape")
        t.resize(26, 86)
        t.until(lambda s: all(part in s for part in ("> bithumb", "price KRW", "#native:a-7", "Opportunity history"))
                and "venue-aggregate" not in s and "#null" not in s,
                "focused native trade identifier and filtered aggregates after resize")
        t.resize(38, 132)
        t.until(lambda s: "Depth 1-5/15" in s, "five levels per page in taller viewport")
        t.keys(b"\x1b[6~")
        t.until(lambda s: "Depth 6-10/15" in s, "second page in taller viewport, by Page Down")
        t.resize(18, 112)
        t.until(lambda s: "Depth 2/15" in s, "second page remains selected after resizing")
        t.keys(b"\x1b[5~")
        t.until(lambda s: "Depth 1/15" in s, "previous page after changing visible depth rows")
        t.keys(b"j")
        t.until(lambda s: "> kraken" in s and "q quit" in s, "focus wraps through the truncated grid")
        t.keys(b"q")
        t.finish(0)
    with Terminal(binary) as t:
        start(t)
        book(t, 76767)
        t.until(lambda s: "76767" in plain(s), "initial screen before suspend")
        t.child.send_signal(signal.SIGTSTP)
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            pid, status = os.waitpid(t.child.pid, os.WNOHANG | os.WUNTRACED)
            if pid:
                assert os.WIFSTOPPED(status), "process exited before suspend"
                break
            t.receive(0.02)
        else:
            raise AssertionError("TUI did not suspend")
        t.check_mode()
        t.child.send_signal(signal.SIGCONT)
        book(t, 76769)
        t.until(lambda s: "76769" in plain(s) and t.output.count(b"\x1b[?1049h") == 2, "screen repaint on resume")
        t.keys(b"q")
        t.finish(0)
    for sig in (signal.SIGINT, signal.SIGTERM):
        with Terminal(binary) as t:
            start(t)
            book(t, 78881)
            t.until(lambda s: "78881" in plain(s), "screen before signal")
            t.child.send_signal(sig)
            t.finish(128 + sig)
    # A crash gives the terminal back before the process dies: the screen, the cursor, the
    # keyboard mode, the mouse and the line discipline. Four ways to die: a fatal signal sent
    # from outside, twice, then a fault and an uncaught failure on the thread that feeds the
    # screen, which is not the thread that paints it.
    # The last two are repeated: once in thirty times the thread that paints is in the middle of a
    # frame, and the kernel refuses the reset until that write is done.
    for cause in (signal.SIGSEGV, signal.SIGABRT, *("fault", "terminate") * 3):
        with Terminal(binary) as t:
            start(t)
            book(t, 78883)
            t.until(lambda s: "78883" in plain(s), "screen before the crash")
            assert t.output.count(b"\x1b[?1000h") == 1, "the mouse was not on before the crash"
            if isinstance(cause, str):
                t.send("fixture_crash", how=cause)
            else:
                t.child.send_signal(cause)
            # What is asserted on the way out is the reset: the modes above, each switched off.
            t.finish(lambda code: code not in (None, 0))
    with Terminal(binary, fps=120) as t:
        start(t)
        book(t, 78882)
        t.until(lambda s: "78882" in plain(s), "screen before stalled reader")
        t.fill_output()
        for i in range(10):
            book(t, 80000 + i)
            trades(t, 80000 + i)
            time.sleep(0.009)
        t.keys(b"q")
        t.finish(0, drain=False)
    with Terminal(binary) as t:
        start(t)
        book(t, 76800)
        t.until(lambda s: "76800" in plain(s), "screen before finite completion")
        feeds = [{"venue": "kraken", "channel": "book", "product": "BTC/USD", "state": "unavailable",
                  "ready": False, "ever_ready": True, "epoch": 1, "gaps": 1, "worker_exit": 1}]
        t.send("summary", status="partial", reason="duration", feeds=feeds, book_events=1, trade_events=0,
               input_dropped=0, output_dropped=0)
        os.close(t.input_fd)
        t.input_fd = None
        t.finish(0)
        _, marker, footer_bytes = t.output.tail.rpartition(b"\x1b[?1049l")
        assert marker, "completion summary exceeded terminal diagnostic buffer"
        footer = footer_bytes.decode("utf-8")
        assert all(x in footer.lower() for x in ("partial", "duration", "kraken", "unavailable")), footer
    # A non-terminal invocation must fail before emitting any ANSI output.
    result = subprocess.run([binary, "0", "60"], input=b"", capture_output=True, timeout=2, check=False)
    assert result.returncode != 0 and b"\x1b" not in result.stdout, "invalid non-TTY invocation"
    print("PTY focus, depth/tape/omission paging, large market grid, resize, gap, history, output stall, suspend/resume, "
          "SIGINT/SIGTERM, crash recovery, completion summary and terminal restoration passed.")


def route_panel(screen, target):
    title = screen.split("\n", 1)[0].strip()
    headings = {"list": ("ROUTES ", "ROUTE RESEARCH "), "detail": ("ROUTE DETAIL ", "ROUTE RESEARCH "),
                "capacity": ("CAPACITY ", "ROUTE CAPACITY ")}
    return title.startswith(headings[target])


def find_route_page(t, predicate, description, *, capacity=False):
    def page(screen):
        footer = screen.rsplit("\n", 1)[-1]
        key = "b routes" if capacity else "v list"
        return re.search(r"(\d+)-(\d+)\s*/\s*(\d+)$", footer) if key in footer.lower() else None

    t.until(lambda s: page(s) or (capacity and "exact allocation" in s),
            "completed route evidence view")
    if not page(t.screen) and not predicate(t.screen):
        t.keys(b"]")
        t.until(page, "opened exact allocation evidence")
    while not predicate(t.screen):
        first, last, total = map(int, page(t.screen).groups())
        if last == total:
            raise AssertionError(f"Missing {description} in route evidence\n{t.screen}")
        t.keys(b"]")
        t.until(lambda s: (next_page := page(s)) and int(next_page[1]) > first, "next page of route evidence")


def capacity_frame(t, max_age_ms):
    t.until(lambda s: (route_panel(s, "capacity")
                       and s.rsplit("\n", 1)[-1].lstrip().lower().startswith("b routes")
                       and t.output.frame_complete),
            "completed capacity frame")
    find_route_page(t, lambda s: f"max book age {max_age_ms} ms" in s,
                    f"capacity snapshot with a {max_age_ms} ms maximum book age", capacity=True)
    t.until(lambda s: t.output.frame_complete, "flushed capacity snapshot")


def exercise_workspace(binary):
    subprocess.run([binary, "--verify-route-refresh"], check=True, timeout=2)
    with tempfile.TemporaryDirectory(prefix="arb-workspace-pty-") as folder:
        config, state = Path(folder) / "config", Path(folder) / "state"
        env = {"XDG_CONFIG_HOME": str(config), "XDG_STATE_HOME": str(state)}
        workspace_file = config / "arbchk/workspace.json"
        with Terminal(binary, fixture_mode="workspace", env=env) as t:
            t.until(lambda s: "w workspace" in s and "BTC/USD" in s, "workspace controls and initial market")
            assert t.output.count(b"\x1b[?2004h") and "? chat" not in t.screen
            book(t, 77880)
            t.until(lambda s: "77880" in plain(s), "market before reconfiguration")
            assert t.output.count(b"\x1b[?1000h") == 1 and not t.output.count(b"\x1b[?1000l")
            t.keys(b"/xeth")
            t.until(lambda s: re.search(r"(?m)^\s*›\s+ETH\s+1 venue\b.*XETHZUSD", s),
                    "symbol by native product search")
            # Where text is typed the terminal keeps the mouse, and a report already sent is not typed.
            t.until(lambda s: t.output.count(b"\x1b[?1000l") == 1, "the editor gave the mouse back")
            t.keys(b"\x1b[<0;10;5M\x1b[<64;10;5M")
            t.until(lambda s: re.search(r"(?m)^\s*›\s+ETH\s+1 venue\b.*XETHZUSD", s) and "<0;10" not in s,
                    "mouse reports are not typed into the search")
            t.keys(b"\x01\r\x15euronly")
            t.until(lambda s: "No matches at selected quotes" in s and re.search(r"Live venues\s+2\b", s),
                    "complete search excludes a product in the wrong quote")
            t.keys(b"\tupbit\r")
            t.until(lambda s: re.search(r"\[x\] upbit\s+KRW · live\b", s), "filtered Korean live venue selection")
            t.keys(b"\x15bitflyer\r")
            t.until(lambda s: re.search(r"\[x\] bitflyer\s+JPY · snapshot only\b", s),
                    "filtered Japanese REST-only venue selection")
            t.keys(b"\x15binance\r\x1b[Z\x15asdqq")
            t.until(lambda s: "1 failed" in s and "Use ASDQQ and check live discovery" in s,
                    "failed catalog remains distinct from a confirmed empty search")
            t.keys(b"\t\x15binance\r\t\x1b[B\x15usd\t\x15" + b"0")
            t.keys(b"\x13")
            t.until(lambda s: "Enter a positive base order size" in s and "WORKSPACE / Size" in s,
                    "invalid size leaves the draft open")
            t.keys(b".25\x1b[B0\x13")
            t.until(lambda s: "Enter a positive route target in USD" in s and re.search(r"Target \(USD\)\s+0▏", s),
                    "invalid route target leaves the base size and draft open")
            t.keys(b"\x155007.8028\x13")
            t.until(lambda s: all(x in s for x in ("Workspace saved", "KRW-ETH", "ETH/USD", "0.25"))
                    and "77880" not in plain(s) and "bitflyer" not in s,
                    "switch clears old depth and starts the chosen live markets")
            saved = json.loads(workspace_file.read_text())
            assert saved["asset"] == "ETH" and saved["size"] == "0.25" and saved["report_quote"] == "USD", saved
            assert saved["budget"] == "5007.8028", saved
            assert saved["watchlist"] == ["ETH"] and saved["venue_quotes"] == {"upbit": "KRW"}, saved
            assert saved["route_venues"] == {"bitflyer": "JPY"} and saved["venues"] == ["kraken", "coinbase", "upbit"]
            assert workspace_file.stat().st_mode & 0o777 == 0o600
            assert list(workspace_file.parent.iterdir()) == [workspace_file], "temporary file leaked"
            t.keys(b"r")
            t.until(lambda s: route_panel(s, "list") and "ETH" in s.split("\n", 1)[0],
                    "open the route research view")
            t.send("fixture_snapshot")
            t.until(lambda s: all(x in s for x in ("upbit KRW-ETH (KRW)", "After fees  +", "Rebalance unavailable",
                                                   "Target 5007.8028 USD / joint full")),
                    "cross-quote base-size prices and the separate USD route target")
            t.keys(b"b")
            t.until(lambda s: route_panel(s, "capacity"), "open the capacity view")
            missing = {"JOINT NATIVE + FX", "At target / full", "Native tranches 1 / FX tranches 1",
                       "Closed cycle", "upbit KRW-USD", "Fee", "Profitable depth", "After trading"}

            def allocation_evidence(s):
                missing.difference_update(item for item in tuple(missing) if item in s)
                return not missing

            find_route_page(t, allocation_evidence, "allocation, economics, closure and FX evidence", capacity=True)
            t.keys(b"b")
            t.keys(b"\r")
            t.until(lambda s: "CAPTURED EVIDENCE" in s and "BUY kraken" in s, "route execution drilldown")
            find_route_page(t, lambda s: "base transfer unconfirmed" in s, "missing transfer drilldown")
            find_route_page(t, lambda s: "Snapshot file /" in s and "Missing evidence file /" in s,
                            "route archive drilldown")
            archived = list(state.glob("arbchk/research/run-*/snapshot.json"))
            assert len(archived) == 1 and archived[0].is_file(), archived
            assert (archived[0].parent / "missing.ndjson").is_file()
            plan = json.loads(archived[0].read_text())["route_research"]["mixed_capacity"]["allocation_at_target"]
            assert sorted(row["requires_fx"] for row in plan["routes"]) == [False, True], plan
            assert plan["closure"]["status"] != "priced", plan
            t.keys(b"q")
            t.finish(0)
            assert t.output.count(b"\x1b[?2004l")
        with Terminal(binary, fixture_mode="workspace", env=env) as t:
            t.until(lambda s: "ETH/USD" in s, "market before key entry")
            t.keys(b"w")
            t.until(lambda s: "WORKSPACE" in s, "workspace for key entry")
            t.keys(b"\t" * 5)
            t.until(lambda s: "Read-only keys" in s and "Venue" in s and "Save key" in s, "keys page")
            t.keys(b"testvenue")
            t.keys(b"\x1b[B")
            t.keys(b"abcd1234secret")
            t.keys(b"\x1b[B")
            t.keys(b"shhsecret")
            t.keys(b"\x1b[B\x1b[B")
            t.keys(b"\r")
            t.until(lambda s: "Saved testvenue" in s, "key saved from the TUI")
            keys_file = config / "arbchk/keys.json"
            assert keys_file.is_file() and (keys_file.stat().st_mode & 0o777) == 0o600, keys_file
            assert "abcd1234secret" not in t.screen and "shhsecret" not in t.screen, "the key was displayed"
            assert json.loads(keys_file.read_text())["testvenue"]["api_key"] == "abcd1234secret"
            t.keys(b"\x1b")
            t.keys(b"q")
            t.finish(0)
        with Terminal(binary, fixture_mode="workspace", env=env) as t:
            t.until(lambda s: "ETH/USD" in s and "KRW-ETH" in s, "restored selected markets")
            t.send("fixture_feed_ended")
            t.until(lambda s: "Live feeds ended" in s, "workspace remains open after unavailable feeds end")
            t.keys(b"w")
            t.until(lambda s: "WORKSPACE / Watchlist" in s and re.search(r"ETH\s+Active\b", s),
                    "restored saved symbol")
            t.keys(b"\x1b[Z\x1b[Z")
            t.until(lambda s: re.search(r"Base size \(ETH\)\s+0\.25\b", s)
                    and re.search(r"Target \(USD\)\s+5007\.8028\b", s),
                    "restored independent base size and report-currency target")
            t.resize(24, 72)
            t.keys(b"\x1b[B\x15123456789123456789")
            t.until(lambda s: "123456789123456789▏" in s and "Full draft" in s,
                    "all digits in a long budget remain visible at narrow widths")
            t.keys(b"\x155007.8028\x1b[A")
            t.resize(38, 132)
            t.keys(b"\t\t\t\tbitflyer")
            t.until(lambda s: re.search(r"\[x\] bitflyer\s+JPY · snapshot only\b", s),
                    "restored snapshot-only venue")
            t.keys(b"\r\x1b")
            t.until(lambda s: "ETH/USD" in s and "WORKSPACE" not in s, "escape discards unsaved edit")
            assert json.loads(workspace_file.read_text()) == saved
            t.keys(b"w\x1b[Z\x1b[Z\x1b[B\x1b[B\r")
            t.until(lambda s: re.search(r"Capacity scope\s+Korea ↔ overseas", s), "regional capacity scope control")
            t.keys(b"\x13")
            t.until(lambda s: ("Workspace saved" in s or "Live feeds ended" in s) and "WORKSPACE" not in s,
                    "saving regional route scope")
            t.keys(b"q")
            t.finish(0)
            assert json.loads(workspace_file.read_text()) == {**saved, "korea_overseas": True}
        with Terminal(binary, fixture_mode="workspace", env=env) as t:
            t.until(lambda s: "ETH/USD" in s, "market with saved route target")
            t.keys(b"r")
            t.send("fixture_snapshot")
            t.until(lambda s: "Target 5007.8028 USD / Korea-overseas" in s, "restored regional route capture scope")
            t.keys(b"r")
            book(t, 77881, asset="ETH")
            t.until(lambda s: "77881" in plain(s), "book before clearing the target")
            t.keys(b"w\x1b[Z\x1b[Z\x1b[B\x15\x13")
            t.until(lambda s: "Workspace saved" in s and "77881" in plain(s) and "WORKSPACE / Size" not in s,
                    "clearing only the target preserves the live market")
            assert "budget" not in json.loads(workspace_file.read_text())
            t.keys(b"rb")
            t.until(lambda s: "Set the buy budget in Workspace > Size (w)." in s, "unset route target guidance")
            t.keys(b"q")
            t.finish(0)
    print("PTY catalog and venue search, incomplete coverage, watchlist, saved settings, feed switch, "
          "snapshot-only venues, route capacity, archive drilldown and restore passed.")


def exercise_kitty_keys(binary):
    """The keys as a terminal that honoured the keyboard-mode request sends them."""
    with tempfile.TemporaryDirectory(prefix="arb-kitty-pty-") as folder:
        env = {"XDG_CONFIG_HOME": f"{folder}/config", "XDG_STATE_HOME": f"{folder}/state"}
        with Terminal(binary, fixture_mode="workspace", env=env) as t:
            t.until(lambda s: "w workspace" in s and "BTC/USD" in s, "workspace controls and initial market")
            t.keys(b"/xeth")
            t.until(lambda s: re.search(r"(?m)^\s*›\s+ETH\s+1 venue\b.*XETHZUSD", s), "symbol search")
            # Ctrl+A, then Ctrl+U with Num Lock held (its bit must not hide the Ctrl).
            t.keys(b"\x1b[97;5u\r\x1b[117;133u" + b"euronly")
            t.until(lambda s: "No matches at selected quotes" in s and "EURONLY" in s,
                    "Ctrl+A and Ctrl+U as CSI u sequences")
            # Alt+U and a key release are not Ctrl+U; neither may clear the search.
            t.keys(b"\x1b[117;3u\x1b[117;5:3u" + b"x")
            t.until(lambda s: "EURONLYX" in s, "modifiers other than Ctrl do not act as Ctrl")
            # Escape arrives whole, so it acts at once: a bare ESC byte has to wait
            # 40 ms to learn that no sequence follows.
            sent = time.monotonic()
            t.keys(b"\x1b[27u")
            t.until(lambda s: "WORKSPACE" not in s and "VENUES" in s, "Escape as a CSI u sequence")
            assert time.monotonic() - sent < 2, "Escape took as long as a timeout"
            # Ctrl+Z no longer reaches the tty as a signal; the program suspends itself.
            t.keys(b"\x1b[122;5u")
            deadline = time.monotonic() + 3
            while time.monotonic() < deadline:
                pid, status = os.waitpid(t.child.pid, os.WNOHANG | os.WUNTRACED)
                if pid:
                    assert os.WIFSTOPPED(status), "process exited instead of suspending"
                    break
                t.receive(0.02)
            else:
                raise AssertionError("Ctrl+Z as a CSI u sequence did not suspend")
            t.check_mode()
            while t.receive(0.05):  # what the program wrote before it stopped
                pass
            assert t.output.count(b"\x1b[<u") == 1, "the keyboard mode was not popped before suspending"
            t.child.send_signal(signal.SIGCONT)
            t.until(lambda s: t.output.count(b"\x1b[>1u") == 2 and "VENUES" in s, "keyboard mode after resume")
            # Ctrl+C likewise: the same exit as the signal it used to raise.
            t.keys(b"\x1b[99;5u")
            t.finish(128 + signal.SIGINT)


def exercise_chat(binary):
    with tempfile.TemporaryDirectory(prefix="arb-chat-pty-") as folder:
        config = Path(folder) / "config"
        state = Path(folder) / "private-chat-archive"
        workspace_file = config / "arbchk/workspace.json"
        workspace_file.parent.mkdir(parents=True)
        workspace_file.write_text(json.dumps({
            "version": 1, "asset": "ETH", "quote": "USD", "size": "0.25", "report_quote": "USD",
            "budget": "5007.8028", "venues": ["kraken", "coinbase", "upbit"],
            "venue_quotes": {"upbit": "KRW"},
        }))
        workspace_file.chmod(0o600)
        provider = Path(folder) / "claude"
        provider.write_text('''#!/bin/sh
set -eu
count=0
[ ! -f "$0.count" ] || read -r count < "$0.count"
count=$((count + 1))
printf '%s\\n' "$count" > "$0.count"
/bin/cat > "$0.payload.tmp"
/bin/mv "$0.payload.tmp" "$0.payload"
while [ -f "$0.hold" ]; do /bin/sleep 0.02; done
printf 'Mock answer %s\\n' "$count"
''')
        provider.chmod(0o700)
        transcript = Path(folder) / "claude.payload"
        env = {"XDG_CONFIG_HOME": str(config), "XDG_STATE_HOME": str(state), "PATH": f"{folder}:/usr/bin:/bin"}
        calls = 0

        def review(t, question, *, type_question=True):
            t.keys((question.encode() if type_question else b"") + b"\r")
            t.until(lambda s: "REVIEW BEFORE SENDING" in s and "Ctrl+S send to Claude" in s,
                    "complete request review")
            # Extract the JSON shown on the terminal. Normal fixture questions fit
            # each field on one line.
            rendered = t.screen.split("\n  {\n", 1)[1].split("\n  }", 1)[0]
            return json.loads("{\n" + rendered + "\n}")

        def send(t, reviewed, *, wait=True):
            nonlocal calls
            calls += 1
            t.keys(b"\x13")
            t.until(lambda s: transcript.exists() and json.loads(transcript.read_text()) == reviewed
                    and (not wait or f"Mock answer {calls}" in s), "confirmed fixture provider request")
            assert int((Path(folder) / "claude.count").read_text()) == calls

        def ask(t, question, screen, **kwargs):
            expected = {"asset": "ETH", "question": question, "screen": screen}
            reviewed = review(t, question, **kwargs)
            assert reviewed == expected, reviewed
            send(t, reviewed)
            return reviewed

        with Terminal(binary, fixture_mode="workspace-claude", env=env) as t:
            t.until(lambda s: "? chat" in s and "ETH/USD" in s, "chat toggle in the market tab")
            t.keys(b"?")
            t.until(lambda s: "LOCAL CONTEXT" in s and "ETH  /  Markets" in s and "kraken" in s
                    and "How do I judge usable depth?" in s and "COMPOSER" in s,
                    "market chat shows local context and question starters")
            assert not (Path(folder) / "claude.count").exists(), "opening chat launched a provider request"
            t.keys(b"Discard this draft\r\r\x13")
            t.until(lambda s: "REVIEW BEFORE SENDING" in s and "Discard this draft" in s
                    and "Anthropic may retain your request." in s and "Claude CLI sign-in" in s,
                    "review and disclosure after repeated Enter and premature confirmation")
            t.keys(b"\x1b[200~\x13\r\x1b[201~")
            t.receive(0.05)
            assert not (Path(folder) / "claude.count").exists(), "unpainted or pasted confirmation launched Claude"
            t.keys(b"\x1b")
            t.until(lambda s: "COMPOSER" in s and "Discard this draft" in s and "REVIEW BEFORE SENDING" not in s,
                    "Esc returned to the draft")
            t.keys(b"\r")
            t.until(lambda s: "REVIEW BEFORE SENDING" in s, "reopened review")
            t.keys(b"\x18")
            t.until(lambda s: "COMPOSER" in s and "Discard this draft" in s, "Ctrl+X returned to draft")
            assert not (Path(folder) / "claude.count").exists(), "cancelled preview launched a provider"
            t.keys(b"\x15")
            unicode_question = "Which market is on screen? 확인 \u200b"
            reviewed = review(t, unicode_question)
            assert reviewed == {"asset": "ETH", "question": unicode_question, "screen": "markets"}, reviewed
            assert r"\ud655\uc778 \u200b" in t.screen, "review hid outbound Unicode escapes"
            send(t, reviewed)

            # A narrow terminal must reveal all request rows before confirmation.
            t.resize(10, 40)
            t.until(lambda s: "COMPOSER" in s, "compact composer")
            long_question = "x" * 370 + " END"
            t.keys(long_question.encode() + b"\r")
            scroll = re.compile(r"↓ scroll\s+(\d+)–(\d+) / (\d+)")
            t.until(lambda s: scroll.search(s), "long request scroll gate")
            t.keys(b"\x13")
            t.receive(0.06)
            assert int((Path(folder) / "claude.count").read_text()) == calls, "partially reviewed request was sent"
            t.keys(b"\x1b[B" * 32 + b"\x13")
            t.until(lambda s: (pos := scroll.search(s)) and pos[1] != "1", "first scrolled review page")
            assert "Ctrl+S send to Claude" not in t.screen, "batched arrows skipped unpainted request pages"
            assert int((Path(folder) / "claude.count").read_text()) == calls, "batched arrows and send launched Claude"

            def scroll_to_end():
                while "Ctrl+S send to Claude" not in t.screen:
                    previous = scroll.search(t.screen)[0]
                    t.keys(b"\x1b[B" * 3)
                    t.until(lambda s: "Ctrl+S send to Claude" in s or (pos := scroll.search(s)) and pos[0] != previous,
                            "next visible review page")
                assert " END" in t.screen, f"final lines of the request are invisible\n{t.screen}"

            scroll_to_end()
            t.resize(10, 44)
            t.keys(b"\x13")
            t.until(lambda s: (pos := scroll.search(s)) and pos[1] == "1", "reflow reset the review")
            assert int((Path(folder) / "claude.count").read_text()) == calls, "resized review sent without repainting"
            scroll_to_end()
            send(t, {"asset": "ETH", "question": long_question, "screen": "markets"})
            t.resize(38, 132)

            hold = Path(folder) / "claude.hold"
            hold.touch()
            reviewed = review(t, "Wait for the market switch")
            send(t, reviewed, wait=False)
            t.until(lambda s: "Waiting for the reply" in s, "held provider request")
            t.keys(b"\x1b")
            t.until(lambda s: "ORDER BOOK" in s and "AGENT CHAT" not in s, "leave pending question")
            t.keys(b"jv")
            t.until(lambda s: "Recent trades" in s and "coinbase ETH/USD" in s,
                    "focus Coinbase detail during request")
            t.keys(b"?")
            t.until(lambda s: "EARLIER REQUEST" in s and "kraken" in s, "view earlier pending context")
            hold.unlink()
            t.until(lambda s: f"Mock answer {calls}" in s and "Esc then ? for a new question" in s,
                    "read-only prior reply after changing venue")
            t.keys(b"Which venue is selected now?\r")
            t.until(lambda s: "Which venue is selected now?" in s and "Draft not sent" in s,
                    "earlier answer cannot review a draft with stale context")
            t.keys(b"\x1b")
            t.until(lambda s: "Recent trades" in s and "AGENT CHAT" not in s, "return to selected venue")
            t.keys(b"?")
            t.until(lambda s: "Depth & tape" in s and "coinbase" in s, "recapture selected venue")
            ask(t, "Which venue is selected now?", "markets", type_question=False)
            t.keys(b"\x1b")
            t.until(lambda s: "ETH/USD" in s and "AGENT CHAT" not in s, "return to market")
            t.keys(b"kv")
            t.until(lambda s: "ORDER BOOK" in s and "kraken" in s, "restore market overview")

            t.keys(b"r")
            t.send("fixture_snapshot")
            t.until(lambda s: "DIRECTED ROUTES" in s and "After fees  +" in s, "route list for chat")
            t.keys(b"j\r")
            t.until(lambda s: "CAPTURED EVIDENCE" in s, "selected route detail")
            find_route_page(t, lambda s: "Snapshot file /" in s and "private-chat-archive" in s,
                            "visible private archive rows")
            t.keys(b"?")
            t.until(lambda s: "LOCAL CONTEXT" in s and "ETH  /  Route detail" in s and "Snapshot" in s,
                    "local route detail context")
            ask(t, "What is a priced route?", "routes")
            t.keys(b"\x1b")
            t.until(lambda s: route_panel(s, "detail") and "AGENT CHAT" not in s, "return to route detail")
            t.keys(b"b")
            capacity_frame(t, 15000)
            t.keys(b"?")
            t.until(lambda s: "LOCAL CONTEXT" in s and "ETH  /  Capacity" in s, "local capacity context")
            previous = ask(t, "What is a capacity estimate?", "routes")

            reviewed = review(t, "Which replacement is current?")
            assert reviewed["question"] != previous["question"]
            t.send("fixture_snapshot", max_age_ms=2400)
            deadline = time.monotonic() + 3
            while len(list(state.glob("arbchk/research/run-*/snapshot.json"))) < 2 and time.monotonic() < deadline:
                t.receive(0.03)
            # The replay worker applies the replacement immediately after archiving it.
            t.receive(0.10)
            t.keys(b"\x13")
            t.until(lambda s: "Reopen context" in s and "Press Esc then ? to reopen" in s,
                    "replacement snapshot refused at confirmation")
            assert json.loads(transcript.read_text()) == previous, "stale review was sent"
            t.keys(b"\x1b")
            capacity_frame(t, 2400)
            t.keys(b"?")
            t.until(lambda s: "Which replacement is current?" in s, "preserved question draft")
            ask(t, "Which replacement is current?", "routes", type_question=False)
            t.keys(b"\x1b")
            t.until(lambda s: route_panel(s, "capacity") and "AGENT CHAT" not in s, "exit chat before quitting")
            t.keys(b"q")
            t.finish(0)
    print("PTY verified exact minimized payloads, review and cancel, and stale-context rejection.")


def exercise_local_only_chat(binary):
    with tempfile.TemporaryDirectory(prefix="arb-local-pty-") as folder:
        provider = Path(folder) / "claude"
        launched = Path(folder) / "launched"
        provider.write_text('#!/bin/sh\n: > "${0%/*}/launched"\n')
        provider.chmod(0o700)
        env = {"XDG_CONFIG_HOME": folder, "XDG_STATE_HOME": folder, "PATH": f"{folder}:/usr/bin:/bin"}
        with Terminal(binary, fixture_mode="workspace-claude", env=env) as t:
            assert t.child.wait(timeout=4) == 2
            while t.receive(0):
                pass
            assert t.output.count(b"External chat is disabled in this build") and not launched.exists()
            t.check_mode()
    print("PTY verified this build rejects external chat even when Claude is on PATH.")


def measure(binary, fps):
    total = 2000
    sent = []
    shown = {}
    base = 77000
    with Terminal(binary, fps=fps) as t:
        start(t)
        book(t, base)
        t.until(lambda s: str(base) in plain(s), "benchmark initial state")
        initial_bytes = t.output.byte_count
        def observe(line, arrived):
            bid = re.match(r"^\s*>?\s*kraken\s+BTC/USD\s+([\d,]+)\s+\S+\s+99,000\b.*\bLIVE\b", line)
            if not bid:
                return
            revision = int(bid[1].replace(",", "")) - base
            if 1 <= revision <= total:
                shown.setdefault(revision, arrived)

        t.output.observer = observe
        errors = []

        def writer():
            try:
                begin = time.monotonic()
                for i in range(total):
                    if i % 8 == 0:
                        time.sleep(max(0, begin + i / 2000 - time.monotonic()))
                    sent.append(time.monotonic_ns())
                    book(t, base + i + 1)
            except (OSError, AssertionError) as exc:
                errors.append(exc)

        worker = threading.Thread(target=writer, daemon=True)
        worker.start()
        t.until(lambda _: total in shown or errors, "delivery of final benchmark revision", 8)
        worker.join(timeout=2)
        if errors:
            raise errors[0]
        assert len(sent) == total
        latencies = []
        covered = 0
        for revision, arrival in sorted(shown.items()):
            while covered < revision:
                latencies.append((arrival - sent[covered]) / 1e6)
                covered += 1
        assert covered == total and min(latencies) >= 0
        latencies.sort()
        pty_bytes = t.output.byte_count - initial_bytes
        t.keys(b"q")
        t.finish(0)
        return {"fps": fps, "inputs": total, "distinct_grid_revisions": len(shown), "covered": covered,
                "pty_bytes": pty_bytes,
                "send_attempts_per_second": round((total - 1) * 1e9 / (sent[-1] - sent[0]), 1),
                "p50_ms": round(latencies[math.ceil(0.50 * total) - 1], 3),
                "p99_ms": round(latencies[math.ceil(0.99 * total) - 1], 3),
                "max_ms": round(latencies[-1], 3)}


def live(binary, group):
    groups = {
        "mixed": ("USD", {"kraken": "USD", "coinbase": "USD", "upbit": "KRW", "bithumb": "KRW"}),
        "korea": ("KRW", dict.fromkeys(("upbit", "bithumb", "coinone", "digitalx"), "KRW")),
        "global": ("USDT", dict.fromkeys(("binance", "okx", "bitget", "gate"), "USDT")),
    }
    default_quote, quotes = groups[group]
    args = ["tui", "BTC", "--quote", default_quote, "--venues", ",".join(quotes),
            "--size", "0.01", "--seconds", "90"]
    for venue, quote in quotes.items():
        if quote != default_quote:
            args.extend(["--venue-quote", f"{venue}={quote}"])
    exact_products = {"kraken": "BTC/USD", "coinbase": "BTC-USD", "upbit": "KRW-BTC", "bithumb": "KRW-BTC",
                      "coinone": "KRW/BTC", "digitalx": "btc_krw", "binance": "BTCUSDT", "okx": "BTC-USDT",
                      "bitget": "BTCUSDT", "gate": "BTC_USDT"}
    requires_trade = set(quotes) - {"gate"}
    decimal = r"[0-9]+(?:\.[0-9]+)?"
    market = re.compile(r"^(?P<focus>>?)\s*(?P<venue>[a-z0-9]+)\s+(?P<product>\S+)\s+"
                        fr"(?P<bid>{decimal})\s+(?P<ask>{decimal})\s+"
                        r"(?:LIVE|RESTRICTED|SIZE LIMIT)\s+\S+\s+\S+$")
    overview = re.compile(r"^>?\s*(?P<venue>[a-z0-9]+)\s+(?P<product>\S+)\s+(?P<bid>[0-9][0-9,.]*)\s+\S+\s+"
                          r"(?P<ask>[0-9][0-9,.]*)\s+\S+.*\s(?:LIVE|RESTRICTED|SIZE LIMIT)\b")
    individual = re.compile(r"^\s*\d\d:\d\d:\d\d UTC\s+(?:buy|sell|-)\s+"
                             fr"{decimal}\s+@\s+(?P<price>{decimal})(?:\s+#(?P<id>\S+))?\s*$")

    def live_rows(s, shape=market):
        matches = (shape.match(row.strip()) if shape is overview else shape.fullmatch(row.strip())
                   for row in s.splitlines())
        return {m["venue"]: m for m in matches if m and m["venue"] in quotes
                and m["product"] == exact_products[m["venue"]]
                and 0 < Decimal(m["bid"].replace(",", "")) < Decimal(m["ask"].replace(",", ""))}

    with Terminal(binary, live_args=args) as t:
        t.until(lambda s: "ORDER BOOK" in s and "TRADE TAPE" in s
                and live_rows(s, overview).keys() == quotes.keys(),
                f"{group} overview with live market quotes", timeout=30)
        # Venues that share a quote currency are measured against each other.
        assert re.search(r"\bbest\b", t.screen) and "Top of book" in t.screen, t.screen
        t.keys(b"v")
        t.until(lambda s: "Recent trades" in s, "numerical detail view")
        t.until(lambda s: live_rows(s).keys() == quotes.keys(),
                f"simultaneously fresh, uncrossed {group} BBOs", timeout=30)
        order = list(live_rows(t.screen))
        rows = [m[0] for m in live_rows(t.screen).values()]
        index = next(i for i, m in enumerate(live_rows(t.screen).values()) if m["focus"])
        clears = t.output.clears
        t.resize(18, 112)
        t.until(lambda s: t.output.clears > clears and live_rows(s).keys() == quotes.keys(), "repainted market grid")

        def focused(s, venue):
            # A PTY read can end between the new venue's heading and its first
            # trade. Only attribute rows once the draw's cursor-home arrives.
            if not t.output.frame_complete:
                return None
            m = live_rows(s).get(venue)
            if not m or not m["focus"]:
                return None
            product = re.escape(m["product"])
            quote = quotes[venue]
            if not re.search(fr"Depth\s+\S+\s+{venue} {product}[^\n]*\bprice {quote}\b", s):
                return None
            if not re.search(fr"(?m)^ Bid\s+{decimal}\s+x\s+{decimal}\s+Ask\s+{decimal}\s+x\s+{decimal}", s):
                return None
            if not re.search(fr"Recent trades\s+\S+\s+{venue} {product}\s+{quote}\b", s):
                return None
            if venue not in requires_trade:
                return True
            for row in s.splitlines():
                p = individual.fullmatch(row)
                if p and p["id"] and (Decimal(m["bid"]) * Decimal("0.95") < Decimal(p["price"])
                                     < Decimal(m["ask"]) * Decimal("1.05")):
                    return row
            return None

        prints = {}
        paged_depth = {}
        depth_title = re.compile(r"(?m)^Depth ([0-9]+)(?:-([0-9]+))?/([0-9]+)\s+\S+\s+\S+.*$")
        for venue in order:
            current = order.index(venue)
            steps = (current - index) % len(order)
            if steps:
                t.keys(b"j" * steps)
            t.until(lambda s: focused(s, venue), f"focused {venue} {quotes[venue]} native depth and tape",
                    timeout=35 if venue == "digitalx" else 16)
            result = focused(t.screen, venue)
            if isinstance(result, str):
                prints[venue] = result
            title = depth_title.search(t.screen)
            if title and (last := int(title[2] or title[1])) < int(title[3]):
                t.keys(b"]")
                t.until(lambda s: (page := depth_title.search(s)) and int(page[1]) > 1,
                        f"next {venue} native depth page")
                paged_depth[venue] = depth_title.search(t.screen)[0]
                t.keys(b"[")
                t.until(lambda s: (page := depth_title.search(s)) and int(page[1]) == 1,
                        f"first {venue} native depth page")
            index = current
        t.keys(b"q")
        t.finish(0, timeout=7)
        print(json.dumps({"group": group, "live_grid": rows, "focused_trades": prints, "paged_depth": paged_depth,
                          "tty_restored": True}, indent=2))


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    modes = cli.add_mutually_exclusive_group(required=True)
    modes.add_argument("--offline", action="store_true", help="use the fixture in the trusted build directory")
    modes.add_argument("--live", action="store_true")
    modes.add_argument("--measure", action="store_true")
    cli.add_argument("--live-group", choices=("mixed", "korea", "global"), default="mixed")
    cli.add_argument("binary", nargs="?", help="optional installed arb-check path assertion for --live")
    args = cli.parse_args()
    if args.live:
        live(str(live_test_binary(args.binary)), args.live_group)
    elif args.binary:
        cli.error("Run the offline fixture through CTest in a trusted build directory.")
    elif args.measure:
        results = []
        for trial in range(1, 4):
            for fps in ((60, 120) if trial % 2 else (120, 60)):
                results.append({"trial": trial, **measure("./arb-tui-fixture", fps)})
        print(json.dumps({"boundary": "fixture send attempt to completed same-or-newer grid row at PTY reader",
                          "synthetic_books_per_second": 2000, "burst_interval_ms": 4, "trials": results},
                         indent=2))
    else:
        exercise("./arb-tui-fixture")
        exercise_workspace("./arb-tui-fixture")
        exercise_kitty_keys("./arb-tui-fixture")
        if subprocess.check_output(["./arb-tui-fixture", "--chat-available"], text=True).strip() == "yes":
            exercise_chat("./arb-tui-fixture")
        else:
            exercise_local_only_chat("./arb-tui-fixture")
