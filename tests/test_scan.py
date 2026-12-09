import json
import unittest
from contextlib import redirect_stderr, redirect_stdout
from decimal import Decimal
from io import StringIO
from unittest.mock import Mock, patch

import requests
import ccxt

from arbitrage_checker.catalog import ALL, KOREA, RANKED
from arbitrage_checker.cli import main
from arbitrage_checker.spreads import compare, filled_quote
from arbitrage_checker.venues import PublicSession, book_levels, collect_tape, funding, snapshot, transport_time


def venue(name, *, quote="USD", kind="spot", timestamp=9999, received=9999, bids=None, asks=None):
    return {
        "venue": name,
        "markets": [{
            "symbol": f"BTC/{quote}", "type": kind, "base": "BTC", "quote": quote,
            "book": {
                "bids": bids if bids is not None else [(90, 2)],
                "asks": asks if asks is not None else [(120, 2)],
                "received_at_ms": received,
                "exchange_time_ms": timestamp, "http_time_ms": None,
            },
        }],
    }


class SpreadsTest(unittest.TestCase):
    def test_preserves_distinct_decimal_ticks_and_fee_cashflows(self):
        ask = "99.000000000000000000000000000001"
        bid = "99.000000000000000000000000000002"
        self.assertEqual(book_levels([[bid, "1"], [ask, "1"]]), [(ask, "1"), (bid, "1")])
        buy = venue("kraken", asks=[(ask, "1")])
        sell = venue("bitstamp", bids=[(bid, "1")])
        rows, _ = compare([buy, sell], Decimal(1), Decimal("0"), 100, 20, 10000)
        row, = rows
        self.assertEqual(Decimal(row["gross_quote"]), Decimal("1e-30"))
        self.assertEqual(Decimal(row["fee_adjusted_quote"]), Decimal("1e-30"))
        json.dumps([buy, sell, rows], allow_nan=False)

    def test_rejects_malformed_levels_and_scopes_error_to_book(self):
        with self.assertRaises(ValueError):
            filled_quote(["12"], Decimal(1))
        for invalid in ("12", ["12"], [[]], [[True, 1]], [["NaN", 1]],
                        [["1e999999", 1]], [[1, -1]], [["1", 1], ["1.0", 2]]):
            with self.subTest(levels=invalid), self.assertRaises(ValueError):
                book_levels(invalid)
        bad = venue("kraken", asks=["12"])
        rows, counts = compare([bad, venue("bitstamp")], Decimal(1), None, 100, 20, 10000)
        self.assertEqual(bad["markets"][0]["book"]["quality"], "invalid_book")
        self.assertEqual((rows, counts["usable_spot_books"]), ([], 1))

    def test_walks_both_books_and_applies_fee_on_both_legs(self):
        buy = venue("kraken", asks=[(100, 0.25), (102, 1)])
        sell = venue("bitstamp", bids=[(110, 0.25), (108, 1)])
        rows, coverage = compare([buy, sell], Decimal(1), Decimal(10), 100, 20, 10000)
        row, = rows
        self.assertEqual((Decimal(row["buy_vwap"]), Decimal(row["sell_vwap"])), (101.5, 108.5))
        self.assertEqual(Decimal(row["gross_quote"]), 7)
        self.assertEqual(Decimal(row["fee_adjusted_quote"]), Decimal("6.79"))
        self.assertEqual(row["identity_basis"], "normalized_ticker")
        self.assertEqual(coverage["evaluated"], 2)
        self.assertIsNone(filled_quote([(100, 0.5)], Decimal(1)))

    def test_excludes_different_quotes_contracts_and_unsynchronized_books(self):
        buy = venue("kraken", asks=[(100, 2)])
        incompatible = [
            venue("bitstamp", quote="USDT", bids=[(110, 2)]),
            venue("bitstamp", kind="swap", bids=[(110, 2)]),
            venue("bitstamp", timestamp=9890, bids=[(110, 2)]),
            venue("bitstamp", timestamp=9950, bids=[(110, 2)]),
        ]
        for candidate in incompatible:
            with self.subTest(candidate=candidate):
                rows, coverage = compare([buy, candidate], Decimal(1), None, 100, 20, 10000)
                self.assertEqual(rows, [])
                self.assertEqual(coverage["evaluated"], 0)

    def test_checks_receive_skew_even_when_transport_timestamps_match(self):
        buy = venue("kraken", received=9000, timestamp=None, asks=[(100, 2)])
        sell = venue("bitstamp", timestamp=None, bids=[(110, 2)])
        for sample in buy, sell:
            sample["markets"][0]["book"]["http_time_ms"] = 9000
        rows, coverage = compare([buy, sell], Decimal(1), None, 1500, 500, 10000)
        self.assertEqual(rows, [])
        self.assertEqual(coverage["skipped_clock_skew"], 2)

    def test_checks_oldest_timestamp_even_when_only_one_venue_has_exchange_time(self):
        buy = venue("kraken", timestamp=9800, asks=[(100, 2)])
        sell = venue("bitstamp", timestamp=None, bids=[(110, 2)])
        rows, coverage = compare([buy, sell], Decimal(1), None, 300, 100, 10000)
        self.assertEqual(rows, [])
        self.assertEqual(coverage["skipped_clock_skew"], 2)

    def test_excludes_nontradable_books_and_future_clocks(self):
        sell = venue("bitstamp", bids=[(110, 2)])
        cases = (
            (venue("kraken", bids=[(105, 2)], asks=[(100, 2)]), "locked_or_crossed"),
            (venue("kraken", bids=[], asks=[(100, 2)]), "one_sided"),
            (venue("kraken", timestamp=15000, asks=[(100, 2)]), "clock_error"),
        )
        for buy, expected in cases:
            with self.subTest(quality=expected):
                rows, coverage = compare([buy, sell], Decimal(1), None, 100, 20, 10000)
                self.assertEqual(rows, [])
                self.assertEqual(coverage["usable_spot_books"], 1)
                self.assertEqual(buy["markets"][0]["book"]["quality"], expected)

    def test_extreme_finite_prices_are_json_serializable(self):
        buy = venue("kraken", bids=[(1e-310, 2)], asks=[(1e-308, 2)])
        sell = venue("bitstamp", bids=[(1e200, 2)], asks=[(2e200, 2)])
        rows, _ = compare([buy, sell], Decimal(1), None, 100, 20, 10000)
        self.assertTrue(Decimal(rows[0]["gross_bps"]).is_finite())
        json.dumps(rows, allow_nan=False)

    def test_no_positive_spread_still_counts_evaluated_directions(self):
        markets = [venue("kraken"), venue("bitstamp")]
        rows, coverage = compare(markets, Decimal(1), None, 100, 20, 10000)
        self.assertEqual(rows, [])
        self.assertEqual(coverage["evaluated"], 2)

    def test_auction_and_view_only_books_are_restricted(self):
        sell = venue("bitstamp", bids=[(110, 2)])
        for flag in ("auction_mode", "view_only", "limit_only", "market_orders_disabled", "trading_disabled", "is_disabled"):
            with self.subTest(flag=flag):
                buy = venue("coinbase", asks=[(100, 2)])
                buy["markets"][0]["order_flags"] = {flag: True}
                rows, coverage = compare([buy, sell], Decimal(1), None, 100, 20, 10000)
                self.assertEqual(rows, [])
                self.assertEqual(coverage["restricted_spot_books"], 1)

    def test_related_feeds_are_not_paired(self):
        buy = venue("bybit", asks=[(100, 2)])
        sell = venue("bybiteu", bids=[(110, 2)])
        buy["comparison_group"] = sell["comparison_group"] = "bybit"
        rows, coverage = compare([buy, sell], Decimal(1), None, 100, 20, 10000)
        self.assertEqual(rows, [])
        self.assertEqual(coverage["pairs_tested"], 0)


class TapeTest(unittest.TestCase):
    def test_invalid_trade_isolated_from_good_book(self):
        exchange = Mock(id="bitstamp", last_response_headers={})
        exchange.fetch_order_book.return_value = {"asks": [["10", "1"]], "bids": [["9", "1"]]}
        market = {"symbol": "BTC/USD", "type": "spot"}
        for invalid in ({"price": "NaN"}, {"amount": 0}, {"amount": False}, {"side": "bad"}):
            with self.subTest(invalid=invalid):
                exchange.fetch_trades.return_value = [{"price": "10", "amount": "1", "side": "buy"} | invalid]
                result = snapshot(exchange, market, book_supported=True)
                collect_tape(exchange, result, 1)
                self.assertIsNotNone(result["book"])
                self.assertEqual(result["tape"], [])
                self.assertEqual(result["errors"][0]["step"], "tape")


class FundingTest(unittest.TestCase):
    def test_ranked_networks_preserve_direction_and_native_chain_ids(self):
        cases = (
            ("bitget", {"code": "00000", "data": [{"coin": "BTC", "chains": [{
                "chain": "LIGHTNING", "rechargeable": "false", "withdrawable": "true",
            }]}]}, "LIGHTNING"),
            ("kucoin", {"code": "200000", "data": {"currency": "BTC", "chains": [{
                "chainId": "btcln", "isDepositEnabled": False, "isWithdrawEnabled": True,
            }]}}, "btcln"),
        )
        for venue, payload, chain in cases:
            with self.subTest(venue=venue):
                exchange = Mock(id=venue, timeout=1000, currencies={"BTC": {"id": "BTC"}})
                response = exchange.session.get.return_value
                response.headers = {}
                response.json.return_value = payload
                result = funding(exchange, "BTC")
                network, = result["networks"]
                self.assertEqual(network["network"], chain)
                self.assertIs(network["deposit"], False)
                self.assertIs(network["withdrawal"], True)
                self.assertIsNone(result["deposit"])

    def test_kraken_unsuffixed_component_has_no_inferred_network(self):
        exchange = Mock(id="kraken", timeout=1000)
        response = exchange.session.get.return_value
        response.headers = {}
        response.json.return_value = {"components": [{
            "id": "sol", "name": "Solana (SOL)",
            "group_id": "8nh7rvvs6mjh", "status": "degraded_performance",
        }]}
        component, = funding(exchange, "SOL")["networks"]
        self.assertEqual(component["component_name"], "Solana (SOL)")
        self.assertEqual(component["component_id"], "sol")
        self.assertIsNone(component["network"])

    def test_kraken_operational_status_does_not_imply_direction_availability(self):
        exchange = Mock(id="kraken", timeout=1000)
        exchange.session.get.return_value.json.return_value = {
            "components": [
                {"name": "Bitcoin (BTC) - Bitcoin", "group_id": "8nh7rvvs6mjh", "status": "operational"},
                {"name": "Bitcoin (kBTC) - Ink", "group_id": "8nh7rvvs6mjh", "status": "operational"},
            ]
        }
        network, = funding(exchange, "BTC")["networks"]
        self.assertEqual(network["component_status"], "operational")
        self.assertIsNone(network["deposit"])
        self.assertIsNone(network["withdrawal"])

    def test_bitstamp_preserves_independent_directions_and_unknown_values(self):
        exchange = Mock(id="bitstamp", timeout=1000)
        exchange.session.get.return_value.json.return_value = [{
            "currency": "BTC", "deposit": "Enabled", "withdrawal": "Disabled",
            "networks": [{"network": "bitcoin", "deposit": "Disabled", "withdrawal": "Maintenance"}],
        }]
        result = funding(exchange, "BTC")
        self.assertIs(result["deposit"], True)
        self.assertIs(result["withdrawal"], False)
        self.assertIs(result["networks"][0]["deposit"], False)
        self.assertIsNone(result["networks"][0]["withdrawal"])


class CliTest(unittest.TestCase):
    @patch("arbitrage_checker.cli.scan")
    def test_plaintext_sanitizes_catalog_and_funding_labels_but_json_preserves_them(self, scan):
        controls = "\x1b\r\n\x7f\u009b\u202e"
        market = {"symbol": "계약" + controls, "type": "spot"}
        network = {"network": None, "component_name": "네트워크" + controls,
                   "component_status": "operational" + controls, "deposit": True, "withdrawal": True}
        scan.return_value = {
            "asset": "BTC", "as_of": "sample", "size": "1", "discovery_only": False,
            "venues": [{"venue": "kraken", "listed": True, "listings": [market], "errors": [],
                        "markets": [market | {"book": {"bids": [["1", "1"]], "asks": [["2", "1"]],
                                                       "quality": "usable", "age_ms": 0},
                                               "tape": [], "errors": []}],
                        "funding": {"networks": [network], "deposit": None, "withdrawal": None},
                        "capabilities": {}}],
            "spot_spreads": [], "spot_comparison_coverage": {"evaluated": 0},
        }
        text = StringIO()
        with redirect_stdout(text):
            self.assertEqual(main(["scan", "BTC"]), 0)
        displayed = text.getvalue()
        self.assertIn("Listings: 계약?????? (spot)", displayed)
        self.assertIn("계약??????  bid 1 / ask 2", displayed)
        self.assertIn("네트워크??????  operational??????", displayed)
        for control in controls.replace("\n", ""):
            self.assertNotIn(control, displayed)

        output = StringIO()
        with redirect_stdout(output):
            self.assertEqual(main(["scan", "BTC", "--json"]), 0)
        self.assertEqual(json.loads(output.getvalue()), scan.return_value)

    def test_argument_errors_sanitize_values_and_unknown_options(self):
        controls = "\x1b\r\n\x7f\u009b"
        for arguments in (["--venues", "unknown" + controls], ["--option" + controls]):
            with self.subTest(arguments=arguments):
                output = StringIO()
                with redirect_stderr(output), self.assertRaises(SystemExit) as error:
                    main(["scan", "BTC", *arguments])
                self.assertEqual(error.exception.code, 2)
                message = output.getvalue().split("error: ", 1)[1]
                self.assertTrue(message.endswith("?????\n"))
                self.assertTrue(all(char.isprintable() for char in message[:-1]))

    @patch("arbitrage_checker.venues.funding", return_value=None)
    @patch("arbitrage_checker.venues.ccxt.kraken")
    def test_all_venue_failures_keep_json_and_unknown_listing_state(self, kraken, funding_mock):
        kraken.return_value.load_markets.side_effect = ccxt.NetworkError()
        output = StringIO()
        with redirect_stdout(output):
            status = main(["scan", "btc", "--venues", "kraken", "--json"])
        self.assertEqual(status, 1)
        self.assertIsNone(json.loads(output.getvalue())["venues"][0]["listed"])
        funding_mock.assert_called_once()

    @patch("arbitrage_checker.venues.funding")
    @patch("arbitrage_checker.venues.ccxt.upbit")
    def test_discovery_only_skips_all_sampling(self, upbit, funding_mock):
        upbit.return_value.markets = {
            "BTC/KRW": {"id": "KRW-BTC", "symbol": "BTC/KRW", "base": "BTC", "quote": "KRW", "type": "spot"}
        }
        output = StringIO()
        with redirect_stdout(output):
            status = main(["scan", "btc", "--venues", "upbit", "--discovery-only", "--json"])
        self.assertEqual(status, 0)
        result, = json.loads(output.getvalue())["venues"]
        self.assertEqual(result["listings"][0]["id"], "KRW-BTC")
        self.assertFalse(result["markets"])
        funding_mock.assert_not_called()
        upbit.return_value.fetch_order_book.assert_not_called()

    def test_catalog_presets_are_deduplicated_and_korean_alias_resolves(self):
        output = StringIO()
        with redirect_stdout(output):
            self.assertEqual(main(["venues", "--json"]), 0)
        catalog = json.loads(output.getvalue())
        self.assertEqual(tuple(catalog["presets"]["ranked"]), RANKED)
        self.assertEqual(tuple(catalog["presets"]["korea"]), KOREA)
        self.assertEqual(len(ALL), len(set(ALL)))
        self.assertEqual(catalog["aliases"]["digitalx"], "korbit")

    @patch("arbitrage_checker.venues.funding", return_value=None)
    @patch("arbitrage_checker.venues.ccxt.bitstamp")
    @patch("arbitrage_checker.venues.ccxt.kraken")
    def test_malformed_catalog_and_book_are_isolated(self, kraken, bitstamp, funding_mock):
        market = {"id": "BTCUSD", "symbol": "BTC/USD", "base": "BTC", "quote": "USD", "type": "spot"}
        kraken.return_value.markets = {"broken": None, "BTC/USD": market}
        kraken.return_value.fetch_order_book.return_value = None
        bitstamp.return_value.id = "bitstamp"
        bitstamp.return_value.markets = {"BTC/USD": market | {
            "contractSize": float("nan"), "info": {"instant_and_market_orders": []},
        }}
        bitstamp.return_value.last_response_headers = {}
        bitstamp.return_value.fetch_order_book.return_value = {"asks": [[110, 2]], "bids": [[100, 2]]}
        output = StringIO()
        with redirect_stdout(output):
            status = main(["scan", "BTC", "--venues", "kraken,bitstamp", "--json"])
        self.assertEqual(status, 0)
        broken, healthy = json.loads(output.getvalue())["venues"]
        self.assertEqual(broken["errors"][0]["kind"], "InvalidMarket")
        self.assertEqual(broken["markets"][0]["errors"][0]["step"], "book")
        self.assertEqual(healthy["markets"][0]["book"]["quality"], "usable")
        self.assertIsNone(healthy["markets"][0]["contractSize"])
        self.assertEqual(funding_mock.call_count, 2)

    @patch("arbitrage_checker.venues.ccxt.upbit")
    @patch("arbitrage_checker.venues.ccxt.bitflyer")
    def test_adapter_parse_error_preserves_healthy_venue(self, bitflyer, upbit):
        bitflyer.return_value.load_markets.side_effect = AttributeError("malformed upstream market")
        upbit.return_value.markets = {
            "BTC/KRW": {"id": "KRW-BTC", "symbol": "BTC/KRW", "base": "BTC", "quote": "KRW", "type": "spot"},
        }
        output = StringIO()
        with redirect_stdout(output):
            status = main(["scan", "BTC", "--venues", "bitflyer,upbit", "--discovery-only", "--json"])
        self.assertEqual(status, 0)
        broken, healthy = json.loads(output.getvalue())["venues"]
        self.assertIsNone(broken["listed"])
        self.assertEqual(broken["errors"][0]["kind"], "AttributeError")
        self.assertIs(healthy["listed"], True)


class TransportTest(unittest.TestCase):
    @patch.dict("os.environ", {}, clear=True)
    @patch("requests.Session.send")
    def test_market_requests_are_opt_in(self, send):
        with PublicSession() as session:
            with self.assertRaisesRegex(requests.RequestException, "market data access disabled"):
                session.get("https://example.com")
            send.assert_not_called()
            with patch.dict("os.environ", {"ARBCHK_MARKET_DATA": "1"}):
                session.get("https://example.com")
            send.assert_called_once()

    def test_age_without_a_valid_date(self):
        self.assertEqual(transport_time({"Date": "invalid", "Age": "120"}, 180000), 60000)

    @patch.dict("os.environ", {"ARBCHK_MARKET_DATA": "1"})
    @patch("requests.Session.send")
    def test_only_reviewed_read_post_routes_are_permitted(self, send):
        with PublicSession([("market-data.example", "/info")]) as session:
            session.post("https://market-data.example/info", json={"type": "book"})
            for method, url in (
                ("POST", "https://market-data.example/order"),
                ("POST", "https://different.example/info"),
                ("POST", "http://market-data.example/info"),
                ("DELETE", "https://market-data.example/info"),
            ):
                with self.subTest(method=method, url=url), self.assertRaises(ccxt.NotSupported):
                    session.request(method, url)
        send.assert_called_once()

    @patch("requests.sessions.get_netrc_auth")
    def test_disables_ambient_origin_credentials_initially_and_on_redirect(self, netrc):
        with PublicSession() as session:
            prepared = session.prepare_request(requests.Request("GET", "https://example.com"))
            self.assertNotIn("Authorization", prepared.headers)
            prepared.headers["Authorization"] = "Basic fake"
            session.rebuild_auth(prepared, Mock())
            self.assertNotIn("Authorization", prepared.headers)
        netrc.assert_not_called()
