"""Public spot market adapters for Digital X and GOPAX."""

from datetime import datetime, timedelta, timezone
from urllib.parse import quote


class PublicSpotAdapter:
    has = {"fetchMarkets": True, "fetchOrderBook": True, "fetchTrades": True}

    def __init__(self, session, timeout_seconds):
        self.session = session
        self.timeout = timeout_seconds * 1000
        self.markets = {}
        self.currencies = {}
        self.last_response_headers = None

    def get(self, path, params=None):
        response = self.session.get(
            self.base_url + path, params=params, timeout=self.timeout / 1000
        )
        self.last_response_headers = response.headers
        response.raise_for_status()
        return response.json()

    def set_markets(self, rows):
        markets = {}
        for row in rows:
            symbol = row["symbol"]
            if symbol in markets:
                raise ValueError("duplicate market symbol")
            markets[symbol] = row
        self.markets = markets
        return self.markets


def market_metadata(native_id, base_id, quote_id, active):
    for code in (native_id, base_id, quote_id):
        if not isinstance(code, str) or not code or code.strip() != code:
            raise ValueError("invalid market identifier")
    base = base_id.upper()
    quote_code = quote_id.upper()
    return {
        "id": native_id, "symbol": f"{base}/{quote_code}", "type": "spot",
        "base": base, "baseId": base_id, "quote": quote_code, "quoteId": quote_id,
        "active": active,
    }


def object_rows(payload):
    if not isinstance(payload, list) or any(not isinstance(row, dict) for row in payload):
        raise ValueError("expected an array of objects")
    return payload


def timestamp_ms(value):
    if type(value) is not int or value <= 0:
        raise ValueError("invalid timestamp")
    return value


def trade_id(value):
    if type(value) is not int or value < 0:
        raise ValueError("invalid trade ID")
    return str(value)


class DigitalX(PublicSpotAdapter):
    id = "korbit"
    base_url = "https://api.digitalx.miraeasset.com"

    def get(self, path, params=None):
        payload = super().get(path, params)
        if not isinstance(payload, dict) or payload.get("success") is not True:
            raise ValueError("Digital X did not return a successful response")
        return payload["data"]

    def load_markets(self):
        statuses = {"launched": True, "stopped": False}
        rows = object_rows(self.get("/v2/currencyPairs"))
        return self.set_markets(
            market_metadata(
                row["symbol"], row["baseCurrency"], row["quoteCurrency"],
                statuses.get(row.get("status")),
            )
            for row in rows
        )

    def fetch_order_book(self, symbol):
        payload = self.get("/v2/orderbook", {"symbol": self.markets[symbol]["id"]})
        return {
            "timestamp": timestamp_ms(payload["timestamp"]),
            "bids": [[row["price"], row["qty"]] for row in object_rows(payload["bids"])],
            "asks": [[row["price"], row["qty"]] for row in object_rows(payload["asks"])],
        }

    def fetch_trades(self, symbol, limit=None, params=None):
        rows = object_rows(self.get("/v2/trades", {
            "symbol": self.markets[symbol]["id"], "limit": 100 if limit is None else limit,
        }))
        trades = []
        for row in rows:
            buyer_is_taker = row["isBuyerTaker"]
            if not isinstance(buyer_is_taker, bool):
                raise ValueError("invalid Digital X taker side")
            trades.append({
                "id": trade_id(row["tradeId"]), "timestamp": timestamp_ms(row["timestamp"]),
                "price": row["price"], "amount": row["qty"],
                "side": "buy" if buyer_is_taker else "sell",
            })
        return trades


def gopax_trade_time(row):
    value = row.get("time")
    if value is None:
        return timestamp_ms(row["date"]) * 1000
    time = datetime.fromisoformat(value)
    if time.tzinfo is None:
        raise ValueError("GOPAX trade time has no offset")
    elapsed = time - datetime(1970, 1, 1, tzinfo=timezone.utc)
    return timestamp_ms(elapsed // timedelta(milliseconds=1))


def gopax_book_side(rows):
    if not isinstance(rows, list) or any(not isinstance(row, list) or len(row) < 3 for row in rows):
        raise ValueError("invalid GOPAX order book levels")
    return [[row[1], row[2]] for row in rows]


class Gopax(PublicSpotAdapter):
    id = "gopax"
    base_url = "https://api.gopax.co.kr"

    def load_markets(self):
        rows = object_rows(self.get("/trading-pairs"))
        return self.set_markets(
            market_metadata(row["name"], row["baseAsset"], row["quoteAsset"], None)
            for row in rows
        )

    def pair_path(self, symbol):
        return "/trading-pairs/" + quote(self.markets[symbol]["id"], safe="")

    def fetch_order_book(self, symbol):
        payload = self.get(self.pair_path(symbol) + "/book", {"level": 2})
        # GOPAX reports each price level's last update, not a clock for the whole snapshot.
        return {
            "timestamp": None,
            "bids": gopax_book_side(payload["bid"]),
            "asks": gopax_book_side(payload["ask"]),
        }

    def fetch_trades(self, symbol, limit=None, params=None):
        rows = object_rows(self.get(
            self.pair_path(symbol) + "/trades", {"limit": 100 if limit is None else limit}
        ))
        trades = []
        for row in rows:
            side = row["side"]
            if side not in ("buy", "sell"):
                raise ValueError("invalid GOPAX trade side")
            trades.append({
                "id": trade_id(row["id"]), "timestamp": gopax_trade_time(row),
                "price": row["price"], "amount": row["amount"], "side": side,
            })
        return trades


NATIVE_MARKET_ADAPTERS = {adapter.id: adapter for adapter in (DigitalX, Gopax)}
