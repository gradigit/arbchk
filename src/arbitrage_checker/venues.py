"""Public exchange snapshots and funding metadata."""

import os
import re
import time
from datetime import datetime, timezone
from decimal import Decimal, InvalidOperation
from email.utils import parsedate_to_datetime
from math import isfinite

import ccxt
import requests

DEFAULT = ("kraken", "bitstamp", "bitflyer", "krakenfutures", "coinbase")
ALL = (*DEFAULT, "mexc", "htx")
BOOK_LEVELS = 50
BITSTAMP_CURRENCIES = "https://www.bitstamp.net/api/v2/currencies/"
KRAKEN_COMPONENTS = "https://status.kraken.com/api/v2/components.json"
KRAKEN_FUNDING_GROUP = "8nh7rvvs6mjh"
HTX_CURRENCIES = "https://api.huobi.pro/v2/reference/currencies"
PAYLOAD_ERRORS = (ValueError, KeyError, TypeError, OverflowError, IndexError, AttributeError)
MARKET_TEXT_KEYS = ("id", "symbol", "type", "base", "baseId", "quote", "quoteId", "settle")


class PublicSession(requests.Session):
    """Honor proxy and TLS configuration without loading origin auth from netrc."""

    def send(self, request, **kwargs):
        if os.environ.get("ARBCHK_MARKET_DATA") != "1":
            raise requests.RequestException("market data access disabled, check venue terms before opting in")
        return super().send(request, **kwargs)

    def __init__(self):
        super().__init__()
        self.auth = self._without_authorization

    @staticmethod
    def _without_authorization(request):
        request.headers.pop("Authorization", None)
        return request

    def rebuild_auth(self, prepared_request, response):
        self._without_authorization(prepared_request)


def now_ms():
    return time.time_ns() // 1_000_000


def utc(ms):
    return datetime.fromtimestamp(ms / 1000, timezone.utc).isoformat() if ms is not None else None


def number(value):
    """Parse finite values suitable for JSON."""
    if isinstance(value, bool):
        return None
    try:
        value = float(value)
    except (ValueError, TypeError, OverflowError):
        return None
    return value if isfinite(value) else None


def text_field(value):
    return value if isinstance(value, str) else None


def market_decimal(value):
    """Keep the exact decimal supplied by CCXT. Upstream floats have already lost wire precision."""
    if isinstance(value, bool) or not isinstance(value, (str, int, float, Decimal)):
        raise ValueError("invalid market number")
    text = str(value)
    if len(text) > 192 or not re.fullmatch(r"[+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?", text):
        raise ValueError("invalid market number")
    try:
        parsed = Decimal(text)
    except InvalidOperation:
        raise ValueError("invalid market number") from None
    if abs(parsed.as_tuple().exponent) > 512 or abs(parsed.adjusted()) > 512:
        raise ValueError("market number outside supported range")
    return parsed


def flag_field(value):
    return value if isinstance(value, bool) else None


def minimum_text(value):
    amount = number(value)
    return str(value) if amount is not None and amount >= 0 else None


def market_metadata(market):
    metadata = {key: text_field(market.get(key)) for key in MARKET_TEXT_KEYS}
    metadata["active"] = flag_field(market.get("active"))
    return metadata


def transport_time(headers, received):
    if not headers:
        return None
    try:
        date = int(parsedate_to_datetime(headers["Date"]).timestamp() * 1000)
    except (*PAYLOAD_ERRORS, AttributeError):
        date = None
    try:
        age = max(0, int(headers.get("Age", "0"))) * 1000
    except PAYLOAD_ERRORS:
        age = 0
    if not age:
        return date
    return min(date, received - age) if date is not None else received - age


def exchange_timestamp(value):
    if value is None:
        return None
    if isinstance(value, bool) or not isinstance(value, int) or value <= 0:
        raise ValueError("invalid exchange timestamp")
    return value


def network_flag(value):
    return {"Enabled": True, "Disabled": False}.get(text_field(value))


def funding(exchange, asset):
    """Use only documented public fields. Unknown directions stay null."""
    deposit = withdrawal = response = None
    networks = []

    if exchange.id == "bitstamp":
        response = exchange.session.get(BITSTAMP_CURRENCIES, timeout=exchange.timeout / 1000)
        response.raise_for_status()
        currency = next((row for row in response.json() if row["currency"] == asset), {})
        deposit = network_flag(currency.get("deposit"))
        withdrawal = network_flag(currency.get("withdrawal"))
        networks = [
            {
                "network": text_field(row["network"]),
                "deposit": network_flag(row.get("deposit")),
                "withdrawal": network_flag(row.get("withdrawal")),
                "withdrawal_minimum": minimum_text(row.get("withdrawal_minimum_amount")),
            }
            for row in currency.get("networks", [])
        ]
    elif exchange.id == "kraken":
        response = exchange.session.get(KRAKEN_COMPONENTS, timeout=exchange.timeout / 1000)
        response.raise_for_status()
        pattern = re.compile(rf".+ \({re.escape(asset)}\)(?: - (.+))?")
        for row in response.json()["components"]:
            match = pattern.fullmatch(row["name"])
            if row.get("group_id") == KRAKEN_FUNDING_GROUP and match:
                networks.append({
                    "network": match[1], "component_status": text_field(row["status"]),
                    "component_id": text_field(row.get("id")), "component_name": row["name"],
                    "deposit": None, "withdrawal": None,
                })
    elif exchange.id == "htx":
        currency_id = exchange.currencies.get(asset, {}).get("id") or asset.lower()
        response = exchange.session.get(
            HTX_CURRENCIES, params={"currency": currency_id}, timeout=exchange.timeout / 1000
        )
        response.raise_for_status()
        currency = next(
            (row for row in response.json()["data"] if row["currency"] == currency_id), {}
        )
        flags = {"allowed": True, "prohibited": False}
        networks = [
            {
                "network": text_field(row["chain"]), "display_name": text_field(row.get("displayName")),
                "deposit": flags.get(text_field(row.get("depositStatus"))),
                "withdrawal": flags.get(text_field(row.get("withdrawStatus"))),
                "withdrawal_minimum": minimum_text(row.get("minWithdrawAmt")),
            }
            for row in currency.get("chains", [])
        ]

    checked = now_ms()
    return {
        "deposit": deposit, "withdrawal": withdrawal, "networks": networks,
        "source": response.url if response is not None else None,
        "checked_at": utc(checked) if response is not None else None,
        "source_response_at": utc(transport_time(response.headers, checked)) if response is not None else None,
    }


def book_levels(rows, *, descending=False):
    if not isinstance(rows, (list, tuple)):
        raise ValueError("invalid book side")
    levels = {}
    for row in rows:
        if not isinstance(row, (list, tuple)) or len(row) < 2:
            raise ValueError("invalid price level")
        price, amount = map(market_decimal, row[:2])
        if price <= 0 or amount < 0:
            raise ValueError("invalid price level")
        if amount == 0:
            continue
        if price in levels:
            raise ValueError("duplicate price level")
        levels[price] = amount
    return [(str(price), str(levels[price])) for price in sorted(levels, reverse=descending)[:BOOK_LEVELS]]


def trade_row(row):
    price, amount = market_decimal(row.get("price")), market_decimal(row.get("amount"))
    side = row.get("side")
    if price <= 0 or amount <= 0 or side not in ("buy", "sell", None):
        raise ValueError("invalid trade")
    return {
        "id": text_field(row.get("id")), "time": utc(exchange_timestamp(row.get("timestamp"))),
        "side": side, "price": str(price), "amount": str(amount),
    }


def snapshot(exchange, market, tape):
    result = market_metadata(market) | {
        "contractSize": number(market.get("contractSize")),
        "linear": flag_field(market.get("linear")), "inverse": flag_field(market.get("inverse")),
        "book": None, "tape": [], "errors": [],
    }
    info = market.get("info")
    if isinstance(info, dict) and exchange.id == "coinbase":
        result["order_flags"] = {
            key: info[key] is not False
            for key in ("limit_only", "post_only", "cancel_only", "auction_mode", "view_only", "trading_disabled", "is_disabled")
            if key in info
        }
    elif isinstance(info, dict) and exchange.id == "bitstamp":
        allowed = network_flag(info.get("instant_and_market_orders"))
        if "instant_and_market_orders" in info:
            result["order_flags"] = {"market_orders_disabled": allowed is not True}
    elif isinstance(info, dict) and exchange.id == "kraken":
        status = info.get("status")
        if status is not None and status != "online":
            result["order_flags"] = {"market_orders_disabled": True}
    if market.get("active") is False:
        return result

    try:
        requested = now_ms()
        book = exchange.fetch_order_book(market["symbol"])
        received = now_ms()
        if not isinstance(book, dict):
            raise ValueError("invalid book payload")
        exchange_time = exchange_timestamp(book.get("timestamp"))
        http_time = transport_time(exchange.last_response_headers, received)
        result["book"] = {
            "requested_at_ms": requested, "requested_at": utc(requested),
            "received_at_ms": received, "received_at": utc(received),
            "exchange_time_ms": exchange_time, "exchange_time": utc(exchange_time),
            "http_time_ms": http_time, "http_time": utc(http_time),
            "asks": book_levels(book["asks"]),
            "bids": book_levels(book["bids"], descending=True),
        }
    except (ccxt.BaseError, *PAYLOAD_ERRORS) as exc:
        result["errors"].append(error("book", exc))

    if tape:
        try:
            params = {"method": "spotPublicGetTrades"} if exchange.id == "mexc" and market["type"] == "spot" else {}
            trades = exchange.fetch_trades(market["symbol"], limit=tape, params=params)
            if not isinstance(trades, list) or any(not isinstance(row, dict) for row in trades):
                raise ValueError("invalid trades payload")
            trades.sort(key=lambda row: exchange_timestamp(row.get("timestamp")) or 0, reverse=True)
            result["tape"] = [trade_row(row) for row in trades[:tape]]
        except (ccxt.BaseError, *PAYLOAD_ERRORS) as exc:
            result["errors"].append(error("tape", exc))
    return result


def error(step, exc):
    # Class names preserve the failure category without returning upstream bodies.
    return {"step": step, "kind": type(exc).__name__}


def discover(exchange, asset, result):
    try:
        exchange.load_markets()
    except (ccxt.BaseError, *PAYLOAD_ERRORS) as exc:
        result["errors"].append(error("listings", exc))
        return []

    if not isinstance(exchange.markets, dict) or not exchange.markets:
        result["errors"].append({"step": "listings", "kind": "InvalidMarketCatalog"})
        return []
    markets = []
    malformed = 0
    for row in exchange.markets.values():
        if not isinstance(row, dict) or not all(
            isinstance(row.get(key), str) and row[key] for key in ("base", "quote", "symbol", "type")
        ):
            malformed += 1
        elif row["base"] == asset and row["type"] in ("spot", "swap", "future"):
            markets.append(row)
    if malformed:
        result["errors"].append({"step": "listings", "kind": "InvalidMarket", "count": malformed})
    result["listed"] = True if markets else (None if malformed else False)
    result["listings"] = [
        market_metadata(row)
        for row in sorted(markets, key=lambda row: row["symbol"])
    ]
    return markets


def scan_venue(venue, asset, quote, tape, max_markets, timeout):
    result = {
        "venue": venue, "markets": [], "errors": [], "funding": None, "listed": None,
        "listings": [], "markets_omitted": 0,
    }
    with PublicSession() as session:
        exchange = getattr(ccxt, venue)({
            "timeout": timeout * 1000, "enableRateLimit": True, "session": session,
        })
        markets = discover(exchange, asset, result)
        selected = [row for row in markets if not quote or row["quote"] == quote]
        selected.sort(key=lambda row: (
            row.get("active") is False, row["type"] != "spot",
            row["quote"] not in ("USD", "USDT", "USDC"), row["symbol"],
        ))
        result["markets_omitted"] = max(0, len(selected) - max_markets)
        for row in selected[:max_markets]:
            result["markets"].append(snapshot(exchange, row, tape))

        try:
            result["funding"] = funding(exchange, asset)
        except (requests.RequestException, *PAYLOAD_ERRORS) as exc:
            result["errors"].append(error("funding", exc))
    return result
