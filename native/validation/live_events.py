#!/usr/bin/env python3
"""Check a bounded public live session. Exit 0 for complete observed coverage,
1 for missing observations or degraded continuity, and 2 for a checker/contract failure.
"""

import argparse
import json
import math
import os
import subprocess
import tempfile
import threading
import time
from collections import Counter, defaultdict, deque
from dataclasses import dataclass, replace
from datetime import UTC, datetime
from decimal import Decimal
from fractions import Fraction
from pathlib import Path

from live_binary import live_test_binary


@dataclass(frozen=True)
class Market:
    venue: str
    product: str
    quote: str
    depth: int


@dataclass(frozen=True)
class Book:
    bids: list
    asks: list
    revision: tuple
    quality: str
    native_id: str
    oldest: int | None
    settlement: str


MARKETS = (
    Market("kraken", "BTC/USD", "USD", 10),
    Market("coinbase", "BTC-USD", "USD", 50),
    Market("upbit", "KRW-BTC", "KRW", 30),
)
CHANNELS = ("book", "trade")
SIZE = Fraction("0.01")
FEE_BPS = Fraction(10)
MAX_AGE_MS = 15000
MAX_SKEW_MS = 2000
UNIX_EPOCH = datetime(1970, 1, 1, tzinfo=UTC)
EARLIEST_BTC_MS = 1230940800000  # 2009-01-03 00:00:00 UTC
LEGACY_TAPES = {"kraken", "coinbase", "upbit"}
EXCHANGE_DIRECTION = {"bitget", "bithumb", "bitstamp", "lbank", "okx", "upbit"}
READY_BOOK_QUALITIES = {"usable", "restricted", "size_constraint"}


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def number(value):
    require(isinstance(value, str), f"decimal must be a string: {value!r}")
    decimal = Decimal(value)
    require(decimal.is_finite(), f"non-finite decimal: {value!r}")
    return Fraction(decimal)


def integer(value, minimum=0):
    require(type(value) is int and value >= minimum, f"invalid integer: {value!r}")
    return value


def quote_total(levels, size):
    remaining = size
    total = Fraction()
    for price, quantity in levels:
        taken = min(quantity, remaining)
        total += taken * price
        remaining -= taken
        if not remaining:
            return total
    raise ValueError("opportunity exceeds visible book depth")


def levels(rows, bids, limit):
    require(isinstance(rows, list) and len(rows) <= limit, "invalid depth")
    parsed = []
    for row in rows:
        require(isinstance(row, list) and len(row) == 2, "invalid level")
        price, amount = map(number, row)
        require(price > 0 and amount > 0, "non-positive level")
        if parsed:
            require(
                price < parsed[-1][0] if bids else price > parsed[-1][0],
                "unordered levels",
            )
        parsed.append((price, amount))
    return parsed


def sample(binary, command, seconds, spool):
    # Timestamp lines before parsing or walking any depth. Keep verifier CPU work
    # out of the reported local socket-callback to stdout-reader interval.
    with (
        tempfile.TemporaryFile() as errors,
        subprocess.Popen(command, executable=binary, stdout=subprocess.PIPE, stderr=errors) as process,
    ):
        watchdog = threading.Timer(seconds + 20, process.kill)
        watchdog.start()
        try:
            for line in process.stdout:
                spool.write(str(time.time_ns() // 1_000_000).encode() + b"\t" + line)
            status = process.wait()
        finally:
            watchdog.cancel()
            process.stdout.close()
        errors.seek(0)
        return status, errors.read(4096).decode(errors="replace")


def broken_pipe(binary):
    # Closing the only reader before exec makes EPIPE independent of venue traffic.
    with tempfile.TemporaryFile() as errors:
        read_fd, write_fd = os.pipe()
        os.close(read_fd)
        with os.fdopen(write_fd, "wb") as output:
            result = subprocess.run(
                [
                    str(binary),
                    "live",
                    "BTC",
                    "--venues",
                    "kraken",
                    "--seconds",
                    "1",
                    "--timeout",
                    "1",
                ],
                stdout=output,
                stderr=errors,
                timeout=10,
                check=False,
            )
        errors.seek(0)
        message = errors.read(4096).decode(errors="replace").strip()
        require(
            result.returncode == 1 and "output" in message.lower(),
            f"closed pipe exit {result.returncode}: {message}",
        )
        return {"exit": result.returncode, "diagnostic": message}


def percentiles(values):
    values = sorted(values)
    return {f"p{q}": values[math.ceil(q * len(values) / 100) - 1] for q in (50, 99)}


def native_clock_ms(raw):
    require(isinstance(raw, str) and bool(raw), "missing native trade clock")
    whole, point, fraction = raw.partition(".")
    if whole.isascii() and whole.isdecimal() and (not point or fraction.isdecimal()):
        scale = {10: 1000, 13: 1, 16: Fraction(1, 1000), 19: Fraction(1, 1000000)}
        require(len(whole) in scale, "unrecognized native Unix timestamp unit")
        return int(Fraction(raw) * scale[len(whole)])
    stamp = datetime.fromisoformat(raw)
    require(stamp.tzinfo is not None, "native trade clock has no timezone")
    delta = stamp - UNIX_EPOCH
    return (delta.days * 86400 + delta.seconds) * 1000 + delta.microseconds // 1000


class Check:
    def __init__(self, base="BTC", markets=MARKETS, channels=CHANNELS):
        self.base = base
        self.markets = {market.venue: market for market in markets}
        self.lanes = {(market.venue, channel) for market in markets for channel in channels}
        self.book_venues = {venue for venue, channel in self.lanes if channel == "book"}
        self.routes = {
            (buy, sell)
            for buy in self.book_venues
            for sell in self.book_venues
            if buy != sell and self.markets[buy].quote == self.markets[sell].quote
        }
        self.events = Counter()
        self.counts = Counter()
        self.delay = defaultdict(list)
        self.trade_age = defaultdict(list)
        self.trade_ids = defaultdict(set)
        self.trade_id_order = defaultdict(deque)
        self.trade_sides = defaultdict(Counter)
        self.side_bases = defaultdict(set)
        self.first_trade = {}
        self.states = dict.fromkeys(self.lanes, "starting")
        self.ready = dict.fromkeys(self.lanes, False)
        self.ready_seen = set()
        self.epochs = {}
        self.books = {}
        self.revisions = {}
        self.unknown_books = {}
        self.pending_products = set()
        self.max_depth = {}
        self.two_sided_books = Counter()
        self.ready_two_sided_books = Counter()
        self.book_quality = defaultdict(Counter)
        self.book_age = defaultdict(list)
        self.book_processing = defaultdict(list)
        self.first_book = {}
        self.active = {}
        self.last_seq = 0
        self.summary = None
        self.priced = 0
        self.evaluated = 0
        self.snapshots_priced = 0
        self.classifications = Counter()
        self.gap_count = Counter()
        self.reasons = Counter()
        self.lane_gaps = Counter()

    def feeds(self, rows, starting=False):
        lanes = [(feed["venue"], feed["channel"]) for feed in rows]
        require(
            set(lanes) == self.lanes and len(lanes) == len(self.lanes),
            "unexpected subscriptions",
        )
        for feed in rows:
            lane = venue, channel = feed["venue"], feed["channel"]
            market = self.markets[venue]
            resolution = feed.get("product_resolution")
            require(
                resolution in (None, "catalog_pending", "syntactic_candidate"),
                "unknown product resolution",
            )
            unresolved = resolution == "catalog_pending"
            if resolution == "syntactic_candidate":
                require(starting and channel == "book", "syntactic product advertised as resolved")
                self.pending_products.add(lane)
            if unresolved:
                require(feed["product"] in ("", None), "pending descriptor includes a product")
                if starting:
                    require(channel == "trade" or venue == "bitfinex", "unexpected unresolved book")
                    self.pending_products.add(lane)
                else:
                    require(
                        lane in self.pending_products and feed["ever_ready"] is False,
                        "resolved or previously ready feed ended without a product",
                    )
            require(
                (unresolved or feed["product"] == market.product) and feed["quote"] == market.quote,
                "incorrect native product or quote in feed descriptor",
            )
            if feed["channel"] == "book":
                require(
                    feed["depth_limit"] == market.depth and feed["depth_mode"] == "replacement",
                    "incorrect book depth descriptor",
                )

    def book(self, row):
        venue = row["venue"]
        limit = self.markets[venue].depth
        bids = levels(row["bids"], True, limit)
        asks = levels(row["asks"], False, limit)
        require(
            row["depth_limit"] == limit and isinstance(row["quality"], str),
            "invalid depth metadata",
        )
        revision = (row["epoch"], integer(row["updates"], 1))
        require(
            revision > self.revisions.get(venue, (0, 0)),
            "book revision repeated or regressed",
        )
        self.revisions[venue] = revision
        if bids and asks:
            require(bids[0][0] < asks[0][0], "locked or crossed book")
            self.two_sided_books[venue] += 1
            if row["ready"]:
                self.ready_two_sided_books[venue] += 1
        old_bid_max, old_ask_max = self.max_depth.get(venue, (0, 0))
        self.max_depth[venue] = (
            max(old_bid_max, len(bids)),
            max(old_ask_max, len(asks)),
        )
        self.book_quality[venue][row["quality"]] += 1
        native_id = row["native_market_id"]
        require(isinstance(native_id, str) and native_id, "missing native market identifier")
        oldest = row["oldest_observation_ms"]
        if oldest is not None:
            require(
                integer(oldest, 1) <= integer(row["as_of_ms"], 1),
                "book observation clock after pricing clock",
            )
        if row["exchange_ms"] is not None:
            self.book_age[venue].append(
                row["received_ms"] - integer(row["exchange_ms"], EARLIEST_BTC_MS)
            )
        if "callback_to_processing_us" in row:
            self.book_processing[venue].append(integer(row["callback_to_processing_us"]))
        if row["source_sequence"] is not None:
            integer(row["source_sequence"])
        if bids and asks:
            self.first_book.setdefault(
                venue,
                {
                    "bid": row["bids"][0],
                    "ask": row["asks"][0],
                    "exchange_ms": row["exchange_ms"],
                    "received_ms": row["received_ms"],
                    "source_sequence": row["source_sequence"],
                },
            )
        self.books[venue] = Book(
            bids, asks, revision, row["quality"], native_id, oldest, self.quote_settlement(row)
        )
        self.unknown_books.pop(venue, None)

    def quote_settlement(self, row):
        settlement = row.get("quote_settlement", self.markets[row["venue"]].quote)
        require(isinstance(settlement, str) and bool(settlement), "invalid book quote settlement")
        return settlement

    def lane_health(self, row, lane):
        state = row.get("quality", row["state"])
        if lane[1] == "book":
            is_revision = row["event"] == "book" or row["state"] == "metadata"
            ready = row["ready"]
            require(type(ready) is bool, "invalid book readiness")
            require(
                ready
                == (is_revision and row.get("synchronized") is True and state in READY_BOOK_QUALITIES),
                "book readiness conflicts with synchronization and quality",
            )
            if ready:
                age = integer(row["as_of_ms"], 1) - integer(row["oldest_observation_ms"], 1)
                require(0 <= age <= MAX_AGE_MS, "ready book exceeds age budget")
        else:
            ready = state == "subscribed"
            require(
                row["event"] not in ("trade", "aggregate_trade") or ready, "print from an unready tape"
            )
        self.states[lane] = state
        self.ready[lane] = ready
        if ready:
            self.ready_seen.add(lane)

    def trade(self, row):
        venue = row["venue"]
        require(number(row["amount"]) > 0 and number(row["price"]) > 0, "invalid trade")
        side, basis, trade_id = row["side"], row["side_basis"], row["id"]
        if venue == "bingx":
            require(side is None and basis == "unknown", "BingX tape claims an unverified side")
            require(type(row["bingx_m"]) is bool, "BingX tape lost its original maker flag")
        else:
            require(side in ("buy", "sell"), "invalid trade side")
            expected = "exchange_trade_direction" if venue in EXCHANGE_DIRECTION else "taker"
            require(basis == expected, f"invalid side basis on {venue}: {basis}")
        require(
            isinstance(trade_id, str) and bool(trade_id.strip()),
            "invalid native trade ID",
        )
        order, seen = self.trade_id_order[venue], self.trade_ids[venue]
        require(trade_id not in seen, f"repeated recent trade ID on {venue}: {trade_id}")
        if len(order) == 4096:
            seen.remove(order.popleft())
        seen.add(trade_id)
        order.append(trade_id)
        trade_ms = integer(row["time_ms"], EARLIEST_BTC_MS)
        require(
            trade_ms - row["received_ms"] < 86400000,
            "trade clock more than a day in the future",
        )
        if venue in LEGACY_TAPES or "exchange_time" in row:
            require(
                native_clock_ms(row["exchange_time"]) == trade_ms,
                "native trade clock mismatch",
            )
        if row["event"] == "aggregate_trade":
            require(
                venue == "gate" and row["tape_kind"] == "aggregate",
                "unexpected aggregate tape event",
            )
            first, last = map(int, row["trade_range"].split("-"))
            require(0 < first < last, "aggregate tape event lacks a multi-fill range")
            return
        require(
            row.get("tape_kind") != "aggregate",
            "aggregate emitted as an individual trade",
        )
        self.trade_age[venue].append(row["received_ms"] - trade_ms)
        self.trade_sides[venue][side or "unknown"] += 1
        self.side_bases[venue].add(basis)
        self.first_trade.setdefault(
            venue,
            {
                field: row.get(field)
                for field in (
                    "id",
                    "time_ms",
                    "exchange_time",
                    "side",
                    "price",
                    "amount",
                )
            },
        )

    def book_status(self, row):
        venue, state = row["venue"], row["state"]
        metadata = state == "metadata" and row.get("synchronized", False)
        if metadata or state in (
            "stale",
            "catalog_expired",
            "clock_error",
            "invalid_clock",
        ):
            # Catalog/clock updates alter the eligibility of an existing depth
            # revision. Refreshing the catalog in place sends no replacement ladder.
            if venue in self.books:
                book = self.books[venue]
                require(
                    book.revision == (row["epoch"], row["updates"]),
                    "status refers to different depth",
                )
                self.books[venue] = replace(
                    book,
                    quality=row["quality"] if metadata else state,
                    settlement=self.quote_settlement(row) if metadata else book.settlement,
                )
            else:
                require(
                    venue in self.unknown_books,
                    "book qualification without a visible revision",
                )
                self.unknown_books[venue] = metadata and row["quality"] == "usable"
        else:
            self.books.pop(venue, None)
            self.unknown_books.pop(venue, None)

    def opportunity(self, row):
        state = row["state"]
        require(
            state in ("open", "update", "closed"),
            f"unexpected opportunity state {state}",
        )
        buy, sell = row["buy_venue"], row["sell_venue"]
        key = buy, sell
        self.spread_market(row)
        old = self.active.get(key, False)
        opened = integer(row["opened_ms"], 1)
        if state == "open":
            require(old is None or old is False, "already-open route reopened")
        else:
            require(old is None or old == opened, f"{state} without matching open")
        self.active[key] = False if state == "closed" else opened
        if state == "closed":
            return
        self.classifications[row["classification"]] += 1
        self.priced += self.spread(row, integer(row["as_of_ms"], 1))

    def spread_market(self, row):
        buy, sell = row["buy_venue"], row["sell_venue"]
        require(
            (buy, sell) in self.routes,
            "opportunity outside requested same-quote book routes",
        )
        require(
            row["base"] == self.base
            and row["quote"] == self.markets[buy].quote
            and number(row["size"]) == SIZE,
            "unexpected opportunity market or size",
        )

    def spread(self, row, as_of_ms):
        sources = [row[f"{side}_liquidity_source"] for side in ("buy", "sell")]
        require(
            all(isinstance(source, str) and source for source in sources), "invalid liquidity source"
        )
        require(sources[0] != sources[1], "shared liquidity source priced as separate venues")
        cost, proceeds = (
            number(row["buy_cost_quote"]),
            number(row["sell_proceeds_quote"]),
        )
        require(cost > 0 and proceeds > cost, "opportunity requires positive gross proceeds")
        require(number(row["gross_quote"]) == proceeds - cost, "gross cash flow mismatch")
        net = proceeds - cost - (cost + proceeds) * FEE_BPS / 10000
        require(number(row["fee_adjusted_quote"]) == net, "fee-adjusted cash flow mismatch")
        require(
            row["classification"] == ("positive_after_fees" if net > 0 else "nonpositive_after_fees"),
            "fee-adjusted classification mismatch",
        )
        require(
            number(row["buy_fee_bps"]) == number(row["sell_fee_bps"]) == FEE_BPS,
            "unexpected fee assumptions",
        )
        skew = integer(row["snapshot_skew_ms"])
        require(skew <= MAX_SKEW_MS, "priced legs exceed clock-skew budget")
        oldest_times = []
        settlements = set()
        independently_priced = True
        # Following an output gap, the stream may have already priced a book
        # the reader missed. Only certify independent depth where both legs are visible.
        for side in ("buy", "sell"):
            venue = row[f"{side}_venue"]
            oldest = integer(row[f"{side}_oldest_observation_ms"], 1)
            oldest_times.append(oldest)
            require(
                0 <= as_of_ms - oldest <= MAX_AGE_MS,
                f"priced {side} exceeds age budget",
            )
            if venue in self.unknown_books:
                require(
                    self.unknown_books[venue] is not False,
                    f"explicitly excluded {side} priced",
                )
                independently_priced = False
                continue
            book = self.books.get(venue)
            require(
                book is not None and book.quality == "usable",
                f"unavailable {side} priced",
            )
            require(
                book.revision == (row[f"{side}_epoch"], row[f"{side}_updates"]),
                "opportunity references a different book revision",
            )
            require(
                book.native_id == row[f"{side}_market"] and book.oldest == oldest,
                "opportunity book metadata differs",
            )
            settlements.add(book.settlement)
            value, ladder = (cost, book.asks) if side == "buy" else (proceeds, book.bids)
            require(value == quote_total(ladder, SIZE), f"{side} depth cash flow mismatch")
        require(
            abs(oldest_times[0] - oldest_times[1]) <= skew,
            "reported clock skew too small",
        )
        require(len(settlements) <= 1, "incompatible quote settlements priced")
        return independently_priced

    def book_pricing(self, row):
        cover = row["spot_comparison_coverage"]
        evaluated = integer(cover["evaluated"])
        spreads = row["spot_spreads"]
        require(
            len(spreads) == integer(cover["positive_gross"]) <= evaluated <= len(self.routes),
            "comparison coverage disagrees with requested same-quote directions",
        )
        require(
            integer(cover["evaluated_with_assumed_fees"]) == evaluated,
            "missing assumed fee coverage",
        )
        after_fees = sum(spread["classification"] == "positive_after_fees" for spread in spreads)
        require(
            integer(cover["positive_after_assumed_fees"]) == after_fees,
            "positive fee count mismatch",
        )
        self.evaluated = max(self.evaluated, evaluated)
        as_of_ms = integer(row["as_of_ms"], 1)
        for spread in spreads:
            self.spread_market(spread)
            self.snapshots_priced += self.spread(spread, as_of_ms)

    def accept(self, row, read_ms):
        event = row["event"]
        require(self.summary is None, "extra record after summary")
        require(integer(row["schema_version"], 1) == 1, "unknown NDJSON schema")
        seq = integer(row["seq"], 1)
        require(seq > self.last_seq, "non-increasing session sequence")
        require(self.last_seq or event == "start", "first record must be start")
        integer(row["emitted_ms"], 1)
        if event == "local_gap" and row["scope"] == "output":
            require(
                row["first_missing"] == self.last_seq + 1 and row["last_missing"] == seq,
                "output gap does not account for missing sequences",
            )
        else:
            require(seq == self.last_seq + 1, "unexplained sequence hole")
        self.last_seq = seq
        self.events[event] += 1
        if event == "start":
            require(self.events["start"] == 1, "repeated start record")
            self.feeds(row["feeds"], starting=True)
        elif event == "summary":
            self.summary = row
        elif event == "local_gap":
            start, end = (
                integer(row["first_missing"], 1),
                integer(row["last_missing"], 1),
            )
            require(
                end >= start and integer(row["count"], 1) == end - start + 1,
                "invalid gap range",
            )
            require(row["scope"] in ("input", "output"), "invalid gap scope")
            self.gap_count[row["scope"]] += row["count"]
            self.books.clear()
            self.active.clear()
            self.unknown_books.clear()
            if row["scope"] == "output":
                self.ready.clear()
                self.states.clear()
                self.unknown_books.update(dict.fromkeys(self.book_venues))
                self.active.update(dict.fromkeys(self.routes))
            else:
                self.ready.update(dict.fromkeys(self.lanes, False))
                self.states.update(dict.fromkeys(self.lanes, "unknown_after_local_gap"))
        elif event == "opportunity":
            self.opportunity(row)
        elif event in ("book", "trade", "aggregate_trade", "gap", "status"):
            lane = venue, channel = row["venue"], row["channel"]
            require(lane in self.lanes, f"unexpected lane {lane}")
            epoch = integer(row["epoch"])
            require(epoch >= self.epochs.get(lane, 0), f"regressed epoch on {lane}")
            self.epochs[lane] = epoch
            market = self.markets[venue]
            unresolved = (
                lane in self.pending_products
                and event in ("gap", "status")
                and (channel == "book" or epoch == 0)
                and row["product"] in ("", None)
            )
            require(
                (unresolved or row["product"] == market.product)
                and row["base"] == self.base
                and row["quote"] == market.quote,
                "incorrect asset, quote or native product",
            )
            require(
                row.get("product_resolution") in (None, "catalog_pending")
                and (row.get("product_resolution") != "catalog_pending" or unresolved),
                "data record advertises an unresolved product",
            )
            if not unresolved:
                self.pending_products.discard(lane)
            self.lane_health(row, lane)
            if event in ("book", "trade", "aggregate_trade"):
                require(
                    channel == ("book" if event == "book" else "trade") and epoch > 0,
                    "wrong channel or epoch",
                )
                received_ms = integer(row["received_ms"], 1)
                if event != "aggregate_trade":
                    self.delay[lane].append(read_ms - received_ms)
                    self.counts[lane] += 1
                if event == "book":
                    self.book(row)
                else:
                    self.trade(row)
            else:
                if event == "gap":
                    reason = row["reason"]
                    require(
                        isinstance(reason, str) and bool(reason),
                        "missing upstream gap reason",
                    )
                    code = integer(row.get("status_code") or 0)
                    self.reasons[(venue, channel, reason, code)] += 1
                    self.lane_gaps[lane] += 1
                if channel == "book":
                    self.book_status(row)
            if channel == "book":
                self.book_pricing(row)
        else:
            raise ValueError(f"unexpected schema-1 event: {event}")

    def finish(self, rc):
        require(self.summary is not None, "no final summary")
        status = self.summary["status"]
        require(status in ("complete", "partial", "unavailable"), "unknown session status")
        require(
            self.summary["reason"] in ("duration", "sources_ended"),
            "unexpected session termination",
        )
        require(rc == (0 if status == "complete" else 1), "exit differs from summary status")
        feeds = self.summary["feeds"]
        self.feeds(feeds)
        for feed in feeds:
            lane = feed["venue"], feed["channel"]
            require(
                type(feed["ready"]) is bool and type(feed["ever_ready"]) is bool,
                f"malformed readiness for {lane}",
            )
            require(
                not feed["ready"] or feed["ever_ready"],
                f"ready lane was never ready: {lane}",
            )
            if lane in self.ready:
                require(
                    (feed["ready"], feed["state"]) == (self.ready[lane], self.states[lane]),
                    f"final readiness or state differs from last observed event for {lane}",
                )
            if lane in self.ready_seen or not self.gap_count.total():
                require(
                    feed["ever_ready"] == (lane in self.ready_seen),
                    f"ever-ready differs from observed readiness for {lane}",
                )
            require(
                integer(feed["gaps"]) >= self.lane_gaps[lane],
                f"lost upstream gap count for {lane}",
            )
            require(
                integer(feed["epoch"]) >= self.epochs.get(lane, 0),
                f"regressed final epoch for {lane}",
            )
            integer(feed["worker_exit"])
        healthy = (
            all(f["ready"] and f["worker_exit"] == 0 and f["gaps"] == 0 for f in feeds)
            and integer(self.summary["input_dropped"]) == 0
            and integer(self.summary["output_dropped"]) == 0
        )
        any_ready = any(feed["ever_ready"] for feed in feeds)
        expected_status = "complete" if healthy else "partial" if any_ready else "unavailable"
        require(
            status == expected_status,
            "session status differs from feed health and local losses",
        )
        require(
            self.summary["output_dropped"] == self.gap_count["output"],
            "undisclosed output loss",
        )
        # An output gap can itself hide input gap records.
        if not self.gap_count["output"]:
            require(
                self.summary["input_dropped"] == self.gap_count["input"],
                "undisclosed input loss",
            )
            for event in ("trade", "book", "aggregate_trade"):
                require(
                    self.summary.get(f"{event}_events", 0) == self.events[event],
                    f"{event} total mismatch",
                )
        return {
            "exit": rc,
            "events": dict(self.events),
            "summary": self.summary,
            "lanes": [self.lane_result(venue, channel) for venue, channel in sorted(self.lanes)],
            "local_missing_records": dict(self.gap_count),
            "upstream_gaps": [
                {
                    "venue": v,
                    "channel": c,
                    "reason": r,
                    "status_code": code or None,
                    "reports": count,
                }
                for (v, c, r, code), count in sorted(self.reasons.items())
            ],
            "max_same_quote_directions_evaluated": self.evaluated,
            "opportunities_depth_recalculated": self.priced,
            "opportunity_valuations_by_classification": dict(self.classifications),
            "book_and_status_snapshot_valuations_recalculated": self.snapshots_priced,
        }

    def lane_result(self, venue, channel):
        lane = venue, channel
        delays = self.delay[lane]
        row = {
            "venue": venue,
            "channel": channel,
            "observed": self.counts[lane],
            "last_observed_state": self.states.get(lane),
            "callback_to_stdout_reader_ms": percentiles(delays) if delays else None,
        }
        if channel == "book":
            ages = self.book_age[venue]
            processing = self.book_processing[venue]
            max_bids, max_asks = self.max_depth.get(venue, (0, 0))
            row.update(
                max_bids=max_bids,
                max_asks=max_asks,
                two_sided_books=self.two_sided_books[venue],
                ready_two_sided_books=self.ready_two_sided_books[venue],
                quality=dict(self.book_quality[venue]),
                callback_to_processing_us=percentiles(processing) if processing else None,
                exchange_clock_to_callback_ms=percentiles(ages) if ages else None,
                first_book=self.first_book.get(venue),
            )
        else:
            ages = self.trade_age[venue]
            row.update(
                sides=dict(self.trade_sides[venue]),
                side_bases=sorted(self.side_bases[venue]),
                exchange_clock_to_callback_ms=percentiles(ages) if ages else None,
                first_trade=self.first_trade.get(venue),
            )
        return row


def market_spec(raw):
    try:
        venue, product, quote, depth = raw.split(",")
        limit = int(depth)
        require(
            venue and product and quote and limit > 0,
            "empty field or nonpositive depth",
        )
    except ValueError as error:
        raise argparse.ArgumentTypeError(f"expected VENUE,PRODUCT,QUOTE,DEPTH: {raw}") from error
    return Market(venue, product, quote.upper(), limit)


def live_command(binary, base, markets, channels, seconds, legacy_alias):
    quote = markets[0].quote
    command = [
        str(binary),
        "live",
        base,
        "--quote",
        quote,
        "--venues",
        ",".join(market.venue for market in markets),
        "--channels",
        ",".join(channels),
        "--size",
        "0.01",
        "--fee-bps",
        str(FEE_BPS),
        "--max-age-ms",
        str(MAX_AGE_MS),
        "--max-skew-ms",
        str(MAX_SKEW_MS),
        "--timeout",
        "5",
        "--seconds",
        str(seconds),
    ]
    for market in markets:
        if market.quote == quote:
            continue
        if legacy_alias and market.venue == "upbit":
            command.extend(("--upbit-quote", market.quote))
        else:
            command.extend(("--venue-quote", f"{market.venue}={market.quote}"))
    return command


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path, nargs="?", help="defaults to the installed live-test executable")
    parser.add_argument("--seconds", type=int, default=15, choices=range(1, 121), metavar="[1..120]")
    parser.add_argument(
        "--market",
        action="append",
        type=market_spec,
        metavar="VENUE,PRODUCT,QUOTE,DEPTH",
        help="repeat for each expected market (defaults to Kraken, Coinbase and Upbit BTC books and tapes)",
    )
    parser.add_argument("--base", default="BTC")
    parser.add_argument("--channels", choices=("book", "trade", "book,trade"), default="book,trade")
    parser.add_argument(
        "--capture",
        type=Path,
        help="save each raw NDJSON line with its local reader timestamp in a new file",
    )
    args = parser.parse_args()
    base = args.base.upper()
    if args.market is None and base != "BTC":
        parser.error("--base requires explicit --market expectations")
    markets = args.market or MARKETS
    if len({market.venue for market in markets}) != len(markets):
        parser.error("repeat --market with a distinct venue")
    channels = args.channels.split(",")
    binary = live_test_binary(args.binary)
    command = live_command(binary, base, markets, channels, args.seconds, args.market is None)
    checked = Check(base, markets, channels)
    output = {"started_utc": datetime.now(UTC).isoformat(), "command": command}
    try:
        with args.capture.open("x+b") if args.capture else tempfile.TemporaryFile() as capture:
            rc, stderr = sample(binary, command, args.seconds, capture)
            output.update(stderr=stderr, sampled_utc=datetime.now(UTC).isoformat())
            capture.seek(0)
            for i, record in enumerate(capture, start=1):
                read_ms, line = record.split(b"\t", 1)
                try:
                    require(line.endswith(b"\n"), "truncated NDJSON")
                    checked.accept(json.loads(line), int(read_ms))
                except (ValueError, KeyError, TypeError, ArithmeticError) as error:
                    raise ValueError(f"record {i}: {error}") from error
        output.update(checked.finish(rc), closed_pipe=broken_pipe(binary), correctness="passed")
        complete = all(
            checked.ready_two_sided_books[venue] if channel == "book" else checked.counts[venue, channel]
            for venue, channel in checked.lanes
        )
        output["coverage"] = "qualifying data on every lane" if complete else "partial or unavailable"
        status = 0 if complete and rc == 0 else 1
    except (
        ValueError,
        OSError,
        KeyError,
        TypeError,
        ArithmeticError,
        subprocess.TimeoutExpired,
    ) as error:
        output.update(correctness="failed", error=str(error))
        status = 2
    print(json.dumps(output, ensure_ascii=False, indent=2))
    return status


if __name__ == "__main__":
    raise SystemExit(main())
