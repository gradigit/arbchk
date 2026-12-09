import unittest
from unittest.mock import Mock, call

from arbitrage_checker.korean_markets import NATIVE_MARKET_ADAPTERS


def response(payload, headers=None):
    return Mock(headers=headers or {}, **{"json.return_value": payload})


class KoreanMarketAdapterTest(unittest.TestCase):
    def test_digital_x_normalizes_documented_market_data_and_taker_side(self):
        session = Mock()
        session.get.side_effect = [
            response({"success": True, "data": [
                {"symbol": "btc_krw", "baseCurrency": "btc", "quoteCurrency": "krw", "status": "launched"},
                {"symbol": "eth_krw", "baseCurrency": "eth", "quoteCurrency": "krw", "status": "stopped"},
            ]}),
            response({"success": True, "data": {
                "timestamp": 1708057740895,
                "bids": [{"price": "73303000", "qty": "0.00898326"}],
                "asks": [{"price": "73304000", "qty": "0.00985212"}],
            }}, headers={"Age": "1"}),
            response({"success": True, "data": [
                {"timestamp": 1708057271149, "tradeId": 1004, "price": "70507000",
                 "qty": "0.00981535", "isBuyerTaker": False},
                {"timestamp": 1708057271035, "tradeId": 1003, "price": "70508000",
                 "qty": "0.00682475", "isBuyerTaker": True},
            ]}),
        ]
        exchange = NATIVE_MARKET_ADAPTERS["korbit"](session, 3)
        markets = exchange.load_markets()
        self.assertEqual(markets["BTC/KRW"], {
            "id": "btc_krw", "symbol": "BTC/KRW", "type": "spot", "base": "BTC",
            "baseId": "btc", "quote": "KRW", "quoteId": "krw", "active": True,
        })
        self.assertIs(markets["ETH/KRW"]["active"], False)
        self.assertEqual(exchange.fetch_order_book("BTC/KRW"), {
            "timestamp": 1708057740895, "bids": [["73303000", "0.00898326"]],
            "asks": [["73304000", "0.00985212"]],
        })
        self.assertEqual(exchange.last_response_headers, {"Age": "1"})
        trades = exchange.fetch_trades("BTC/KRW", limit=2, params={})
        self.assertEqual(trades[0], {
            "id": "1004", "timestamp": 1708057271149, "price": "70507000",
            "amount": "0.00981535", "side": "sell",
        })
        self.assertEqual(trades[1]["side"], "buy")
        self.assertEqual(session.get.call_args_list, [
            call("https://api.digitalx.miraeasset.com/v2/currencyPairs", params=None, timeout=3),
            call("https://api.digitalx.miraeasset.com/v2/orderbook", params={"symbol": "btc_krw"}, timeout=3),
            call("https://api.digitalx.miraeasset.com/v2/trades", params={"symbol": "btc_krw", "limit": 2}, timeout=3),
        ])

    def test_gopax_preserves_trade_precision_and_avoids_level_clock_as_book_clock(self):
        session = Mock()
        session.get.side_effect = [
            response([{"id": 1, "name": "BTC-KRW", "baseAsset": "BTC", "quoteAsset": "KRW"}]),
            response({"sequence": 110815766,
                      "bid": [["108223577", 11870000, 0.72446, "1600956121521"]],
                      "ask": [["110815528", 12371000, 0.808, "1601030126425"]]}),
            response([{"time": "2020-09-25T11:10:29.125Z", "date": 1601032229,
                       "id": 21876490, "price": 12353000, "amount": 0.2951, "side": "sell"}]),
        ]
        exchange = NATIVE_MARKET_ADAPTERS["gopax"](session, 5)
        self.assertIsNone(exchange.load_markets()["BTC/KRW"]["active"])
        self.assertEqual(exchange.fetch_order_book("BTC/KRW"), {
            "timestamp": None, "bids": [[11870000, 0.72446]], "asks": [[12371000, 0.808]],
        })
        self.assertEqual(exchange.fetch_trades("BTC/KRW", limit=1), [{
            "id": "21876490", "timestamp": 1601032229125,
            "price": 12353000, "amount": 0.2951, "side": "sell",
        }])
        self.assertEqual(session.get.call_args_list, [
            call("https://api.gopax.co.kr/trading-pairs", params=None, timeout=5),
            call("https://api.gopax.co.kr/trading-pairs/BTC-KRW/book", params={"level": 2}, timeout=5),
            call("https://api.gopax.co.kr/trading-pairs/BTC-KRW/trades", params={"limit": 1}, timeout=5),
        ])

    def test_gopax_cannot_fetch_a_book_for_a_market_outside_its_empty_catalog(self):
        session = Mock(get=Mock(return_value=response([])))
        exchange = NATIVE_MARKET_ADAPTERS["gopax"](session, 5)
        self.assertEqual(exchange.load_markets(), {})
        with self.assertRaises(KeyError):
            exchange.fetch_order_book("BTC/KRW")
        session.get.assert_called_once()

    def test_digital_x_application_error_does_not_become_an_empty_catalog(self):
        session = Mock(get=Mock(return_value=response({"success": False, "data": []})))
        exchange = NATIVE_MARKET_ADAPTERS["korbit"](session, 5)
        with self.assertRaises(ValueError):
            exchange.load_markets()
