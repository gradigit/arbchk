"""Offline rejection checks for the live-event verifier."""

import os
import shutil
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from live_binary import live_test_binary
from live_events import MARKETS, Check

NOW = 1796472000000
KRAKEN, COINBASE = MARKETS[:2]


def make_test_directory(path):
    """Create a directory tree that the live-test installation check accepts.

    mkdir() applies the caller's umask, and a permissive umask can make the
    intermediate directories group-writable. The check correctly rejects those,
    so the fixtures set explicit modes instead of inheriting one.
    """
    missing = []
    while not path.exists():
        missing.append(path)
        path = path.parent
    for directory in reversed(missing):
        directory.mkdir()
        directory.chmod(0o755)


def descriptor(market):
    return {
        "venue": market.venue,
        "channel": "book",
        "product": market.product,
        "quote": market.quote,
        "depth_limit": market.depth,
        "depth_mode": "replacement",
    }


def accept(checker, event, **fields):
    checker.accept(
        {"event": event, "seq": checker.last_seq + 1, "schema_version": 1, "emitted_ms": NOW, **fields},
        NOW,
    )


def book(checker, market, bid, ask, *, ready=True, settlement=None):
    observed = NOW if ready else NOW - 20000
    fields = descriptor(market)
    fields.update(
        base="BTC",
        state="synchronized",
        quality="usable" if ready else "stale",
        ready=ready,
        synchronized=True,
        epoch=1,
        updates=1,
        bids=[[bid, "1"]],
        asks=[[ask, "1"]],
        native_market_id=market.product,
        oldest_observation_ms=observed,
        exchange_ms=observed,
        as_of_ms=NOW,
        received_ms=NOW,
        source_sequence=None,
        spot_spreads=[],
        spot_comparison_coverage={
            "evaluated": 0,
            "evaluated_with_assumed_fees": 0,
            "positive_gross": 0,
            "positive_after_assumed_fees": 0,
        },
    )
    if settlement is not None:
        fields["quote_settlement"] = settlement
    accept(checker, "book", **fields)


def opening(checker, sell_liquidity_source):
    accept(
        checker,
        "opportunity",
        state="open",
        base="BTC",
        quote="USD",
        size="0.01",
        as_of_ms=NOW,
        opened_ms=NOW,
        buy_venue="kraken",
        sell_venue="coinbase",
        buy_liquidity_source="kraken",
        sell_liquidity_source=sell_liquidity_source,
        buy_market=KRAKEN.product,
        sell_market=COINBASE.product,
        buy_epoch=1,
        sell_epoch=1,
        buy_updates=1,
        sell_updates=1,
        buy_oldest_observation_ms=NOW,
        sell_oldest_observation_ms=NOW,
        snapshot_skew_ms=0,
        buy_cost_quote="1",
        sell_proceeds_quote="1.01",
        gross_quote="0.01",
        fee_adjusted_quote="0.00799",
        buy_fee_bps="10",
        sell_fee_bps="10",
        classification="positive_after_fees",
    )


class VerifierTest(unittest.TestCase):
    def test_stale_book_cannot_claim_a_clean_ready_summary(self):
        checker = Check(markets=(KRAKEN,), channels=("book",))
        feed = descriptor(KRAKEN)
        accept(checker, "start", feeds=[feed])
        book(checker, KRAKEN, "99", "100", ready=False)
        self.assertEqual(checker.two_sided_books["kraken"], 1)
        self.assertEqual(checker.ready_two_sided_books["kraken"], 0)
        feed.update(ready=True, ever_ready=True, state="usable", epoch=1, gaps=0, worker_exit=0)
        accept(
            checker,
            "summary",
            status="complete",
            reason="duration",
            feeds=[feed],
            trade_events=0,
            book_events=1,
            input_dropped=0,
            output_dropped=0,
        )
        with self.assertRaisesRegex(ValueError, "final readiness or state"):
            checker.finish(0)

    def test_input_gap_resets_ending_readiness(self):
        checker = Check(markets=(KRAKEN,), channels=("book",))
        feed = descriptor(KRAKEN)
        accept(checker, "start", feeds=[feed])
        book(checker, KRAKEN, "99", "100")
        accept(checker, "local_gap", scope="input", first_missing=2, last_missing=2, count=1)
        feed.update(
            ready=False, ever_ready=True, state="unknown_after_local_gap", epoch=1, gaps=0, worker_exit=0
        )
        accept(
            checker,
            "summary",
            status="partial",
            reason="duration",
            feeds=[feed],
            trade_events=0,
            book_events=1,
            input_dropped=1,
            output_dropped=0,
        )
        self.assertEqual(checker.finish(1)["summary"]["status"], "partial")

    def test_output_gap_can_hide_readiness(self):
        checker = Check(markets=(KRAKEN,), channels=("book",))
        feed = descriptor(KRAKEN)
        accept(checker, "start", feeds=[feed])
        accept(checker, "local_gap", scope="output", first_missing=2, last_missing=2, count=1)
        feed.update(ready=True, ever_ready=True, state="usable", epoch=1, gaps=0, worker_exit=0)
        accept(
            checker,
            "summary",
            status="partial",
            reason="duration",
            feeds=[feed],
            trade_events=0,
            book_events=1,
            input_dropped=0,
            output_dropped=1,
        )
        self.assertEqual(checker.finish(1)["lanes"][0]["ready_two_sided_books"], 0)

    def test_book_candidate_can_end_unresolved(self):
        checker = Check(markets=(KRAKEN,), channels=("book",))
        feed = descriptor(KRAKEN)
        candidate = dict(feed, product_resolution="syntactic_candidate")
        accept(checker, "start", feeds=[candidate])
        feed.update(
            product="",
            product_resolution="catalog_pending",
            ready=False,
            ever_ready=False,
            state="starting",
            epoch=0,
            gaps=0,
            worker_exit=0,
        )
        accept(
            checker,
            "summary",
            status="unavailable",
            reason="duration",
            feeds=[feed],
            trade_events=0,
            book_events=0,
            input_dropped=0,
            output_dropped=0,
        )
        self.assertEqual(checker.finish(1)["summary"]["status"], "unavailable")

    def test_pending_tape_cannot_emit_a_print_without_a_product(self):
        checker = Check(markets=(KRAKEN,), channels=("trade",))
        feed = {
            "venue": "kraken",
            "channel": "trade",
            "product": "",
            "product_resolution": "catalog_pending",
            "quote": "USD",
        }
        accept(checker, "start", feeds=[feed])
        with self.assertRaisesRegex(ValueError, "incorrect asset, quote or native product"):
            accept(checker, "trade", base="BTC", epoch=1, **feed)

    def test_shared_liquidity_source_cannot_be_priced(self):
        checker = Check(markets=(KRAKEN, COINBASE), channels=("book",))
        accept(checker, "start", feeds=[descriptor(KRAKEN), descriptor(COINBASE)])
        book(checker, KRAKEN, "99", "100")
        book(checker, COINBASE, "101", "102")
        with self.assertRaisesRegex(ValueError, "shared liquidity source"):
            opening(checker, "kraken")

    def test_same_ticker_with_incompatible_quote_settlement_cannot_be_priced(self):
        checker = Check(markets=(KRAKEN, COINBASE), channels=("book",))
        accept(checker, "start", feeds=[descriptor(KRAKEN), descriptor(COINBASE)])
        book(checker, KRAKEN, "99", "100")
        book(checker, COINBASE, "101", "102", settlement="USD_BUNDLE")
        with self.assertRaisesRegex(ValueError, "incompatible quote settlements"):
            opening(checker, "coinbase")

    def test_independent_books_with_compatible_settlement_are_priced(self):
        checker = Check(markets=(KRAKEN, COINBASE), channels=("book",))
        accept(checker, "start", feeds=[descriptor(KRAKEN), descriptor(COINBASE)])
        book(checker, KRAKEN, "99", "100")
        book(checker, COINBASE, "101", "102")
        opening(checker, "coinbase")
        self.assertEqual(checker.priced, 1)


class LiveTestBinaryTest(unittest.TestCase):
    def setUp(self):
        # Exercise the fixture modes under a permissive umask as well: GitHub
        # runners use 022, where the old mkdir(parents=True) happened to work.
        self.previous_umask = os.umask(0o002)

    def tearDown(self):
        os.umask(self.previous_umask)

    @patch.dict("os.environ", {}, clear=True)
    def test_missing_permission_stops_before_binary_selection(self):
        with self.assertRaisesRegex(SystemExit, "ARBCHK_MARKET_DATA"):
            live_test_binary("/nonexistent/arb-check")

    @patch.dict("os.environ", {"ARBCHK_MARKET_DATA": "1"})
    def test_machine_pin_is_used_and_scratch_copy_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            home = Path(directory)
            installed = home / ".local/bin/arb-check"
            make_test_directory(installed.parent)
            installed.touch(mode=0o700)
            config = home / ".config/arbchk/live-test-binary"
            make_test_directory(config.parent)
            config.write_text(f"{installed}\n")
            alias = home / "project-cli"
            alias.symlink_to(installed)
            scratch = home / "check"
            shutil.copy2(installed, scratch)
            with patch("live_binary.account_home", return_value=home):
                self.assertEqual(live_test_binary(), installed)
                self.assertEqual(live_test_binary(alias), installed)
                with self.assertRaisesRegex(SystemExit, "Local live tests require"):
                    live_test_binary(scratch)
                installed.unlink()
                with self.assertRaisesRegex(SystemExit, "Missing executable"):
                    live_test_binary()

    @patch.dict("os.environ", {"ARBCHK_MARKET_DATA": "1"})
    def test_no_config_cannot_select_an_executable_from_arguments_home_or_path(self):
        with tempfile.TemporaryDirectory() as directory:
            home = Path(directory)
            installed = home / ".local/bin/arb-check"
            make_test_directory(installed.parent)
            installed.touch(mode=0o700)
            other = home / "arb-check"
            other.touch(mode=0o700)
            with patch("live_binary.account_home", return_value=home), patch.dict(
                "os.environ", {"HOME": str(home / "other"), "PATH": str(home)}
            ):
                self.assertEqual(live_test_binary("arb-check"), installed)
                with self.assertRaisesRegex(SystemExit, "Local live tests require"):
                    live_test_binary(other)
                config = home / ".config/arbchk/live-test-binary"
                make_test_directory(config.parent)
                config.write_text(f"{other}\n")
                with self.assertRaisesRegex(SystemExit, "Local live tests require"):
                    live_test_binary()
                config.unlink()
                os.mkfifo(config)
                with self.assertRaisesRegex(SystemExit, "Local live tests require"):
                    live_test_binary()
                config.unlink()
                config.write_text(f"{installed}\n")
                installed.chmod(0o777)
                with self.assertRaisesRegex(SystemExit, "Unsafe"):
                    live_test_binary()
                installed.unlink()
                installed.symlink_to(other)
                with self.assertRaisesRegex(SystemExit, "Unsafe"):
                    live_test_binary()


if __name__ == "__main__":
    unittest.main()
