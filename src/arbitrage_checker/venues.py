"""Public exchange snapshots and funding metadata."""

import os
import re
import time
from datetime import datetime, timezone
from decimal import Decimal, InvalidOperation
from email.utils import parsedate_to_datetime
from math import isfinite
from urllib.parse import quote, urlsplit

import ccxt
import requests

from .catalog import MARKET_TYPES, READ_POSTS, RESTRICTED_FEATURES, venue_metadata
from .korean import KOREAN_FUNDING_VENUES, fetch_korean_funding
from .korean_markets import NATIVE_MARKET_ADAPTERS

BOOK_LEVELS = 50
# These adapters stamp books with a local clock where the payload has no source time.
LOCAL_BOOK_CLOCKS = frozenset(("apex", "bitfinex", "extended", "hibachi", "lbank"))
BITSTAMP_CURRENCIES = "https://www.bitstamp.net/api/v2/currencies/"
KRAKEN_COMPONENTS = "https://status.kraken.com/api/v2/components.json"
KRAKEN_FUNDING_GROUP = "8nh7rvvs6mjh"
HTX_CURRENCIES = "https://api.huobi.pro/v2/reference/currencies"
BITGET_CURRENCIES = "https://api.bitget.com/api/v2/spot/public/coins"
KUCOIN_CURRENCY = "https://api.kucoin.com/api/v3/currencies/"
PAYLOAD_ERRORS = (ValueError, KeyError, TypeError, OverflowError, IndexError, AttributeError)
MARKET_TEXT_KEYS = ("id", "symbol", "type", "base", "baseId", "quote", "quoteId", "settle")


class PublicSession(requests.Session):
    """Honor proxy and TLS configuration without loading origin auth from netrc."""

    def __init__(self, read_posts=()):
        super().__init__()
        self.auth = self._without_authorization
        self.read_posts = frozenset(read_posts)

    @staticmethod
    def _without_authorization(request):
        request.headers.pop("Authorization", None)
        return request

    def rebuild_auth(self, prepared_request, response):
        self._without_authorization(prepared_request)

    def send(self, request, **kwargs):
        if os.environ.get("ARBCHK_MARKET_DATA") != "1":
            raise requests.RequestException("market data access disabled, check venue terms before opting in")
        if request.method not in ("GET", "HEAD"):
            url = urlsplit(request.url)
            if request.method != "POST" or url.scheme != "https" or (
                url.hostname, url.path
            ) not in self.read_posts:
                raise ccxt.NotSupported("Only public market-data requests are enabled")
        return super().send(request, **kwargs)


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
    except PAYLOAD_ERRORS:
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


def ranked_funding(exchange, asset):
    """Read public per-chain flags from Bitget or KuCoin."""
    currency = (exchange.currencies or {}).get(asset, {})
    asset_id = text_field(currency.get("id")) or asset
    timeout = exchange.timeout / 1000
    if exchange.id == "bitget":
        response = exchange.session.get(BITGET_CURRENCIES, params={"coin": asset_id}, timeout=timeout)
        response.raise_for_status()
        payload = response.json()
        if payload.get("code") != "00000":
            raise ValueError("Bitget currency request failed")
        currency = next((row for row in payload["data"] if row["coin"] == asset_id), {})
        flags = {"true": True, "false": False}
        networks = [
            {
                "network": text_field(row["chain"]),
                "deposit": flags.get(text_field(row.get("rechargeable"))),
                "withdrawal": flags.get(text_field(row.get("withdrawable"))),
                "withdrawal_minimum": minimum_text(row.get("minWithdrawAmount")),
                "contract_address": text_field(row.get("contractAddress")) or None,
            }
            for row in currency.get("chains", [])
        ]
    else:
        response = exchange.session.get(KUCOIN_CURRENCY + quote(asset_id, safe=""), timeout=timeout)
        response.raise_for_status()
        payload = response.json()
        if payload.get("code") != "200000":
            raise ValueError("KuCoin currency request failed")
        currency = payload["data"] or {}
        networks = [
            {
                "network": text_field(row["chainId"]), "display_name": text_field(row.get("chainName")),
                "deposit": flag_field(row.get("isDepositEnabled")),
                "withdrawal": flag_field(row.get("isWithdrawEnabled")),
                "withdrawal_minimum": minimum_text(row.get("withdrawalMinSize")),
                "contract_address": text_field(row.get("contractAddress")) or None,
            }
            for row in currency.get("chains", []) if currency.get("currency") == asset_id
        ]
    return response, networks


def funding(exchange, asset):
    """Use only documented public fields. Unknown directions stay null."""
    deposit = withdrawal = response = None
    networks = []
    extra_fields = {}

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
    elif exchange.id in KOREAN_FUNDING_VENUES:
        response, extra_fields = fetch_korean_funding(exchange, asset)
    elif exchange.id in ("bitget", "kucoin"):
        response, networks = ranked_funding(exchange, asset)

    checked = now_ms()
    return {
        "deposit": deposit, "withdrawal": withdrawal, "networks": networks,
        "source": response.url if response is not None else None,
        "checked_at": utc(checked) if response is not None else None,
        "source_response_at": utc(transport_time(response.headers, checked)) if response is not None else None,
        **extra_fields,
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


def market_order_flags(venue, market):
    info = market.get("info")
    if not isinstance(info, dict):
        return {}
    if venue == "coinbase":
        return {
            key: info[key] is not False
            for key in ("limit_only", "post_only", "cancel_only", "auction_mode", "view_only", "trading_disabled", "is_disabled")
            if key in info
        }
    if venue == "bitstamp":
        allowed = network_flag(info.get("instant_and_market_orders"))
        if "instant_and_market_orders" in info:
            return {"market_orders_disabled": allowed is not True}
    if venue == "kraken":
        status = info.get("status")
        if status is not None and status != "online":
            return {"market_orders_disabled": True}
    return {}


def restricted_orders(flags):
    return any(flags.get(flag) for flag in (
        "post_only", "cancel_only", "auction_mode", "view_only", "market_orders_disabled",
        "limit_only", "trading_disabled", "is_disabled",
    ))


def snapshot(exchange, market, book_supported):
    result = market_metadata(market) | {
        "contractSize": number(market.get("contractSize")),
        "linear": flag_field(market.get("linear")), "inverse": flag_field(market.get("inverse")),
        "order_flags": market_order_flags(exchange.id, market),
        "book": None, "tape": [], "errors": [],
    }
    if market.get("active") is False or not book_supported:
        return result

    try:
        requested = now_ms()
        options = {"limit": BOOK_LEVELS} if exchange.id == "luno" else {}
        book = exchange.fetch_order_book(market["symbol"], **options)
        received = now_ms()
        if not isinstance(book, dict):
            raise ValueError("invalid book payload")
        exchange_time = None if exchange.id in LOCAL_BOOK_CLOCKS else exchange_timestamp(book.get("timestamp"))
        http_time = transport_time(exchange.last_response_headers, received)
        result["book"] = {
            "requested_at_ms": requested, "requested_at": utc(requested),
            "received_at_ms": received, "received_at": utc(received),
            "exchange_time_ms": exchange_time, "exchange_time": utc(exchange_time),
            "http_time_ms": http_time, "http_time": utc(http_time),
            "asks": book_levels(book["asks"]),
            "bids": book_levels(book["bids"], descending=True),
        }
    except (ccxt.BaseError, requests.RequestException, *PAYLOAD_ERRORS) as exc:
        result["errors"].append(error("book", exc))
    return result


def collect_tape(exchange, market, tape):
    params = {}
    if exchange.id == "mexc" and market["type"] == "spot":
        params["method"] = "spotPublicGetTrades"
    # Coinone accepts 10–200 server-side. The report still respects --tape.
    limit = max(10, tape) if exchange.id == "coinone" else tape
    try:
        trades = exchange.fetch_trades(market["symbol"], limit=limit, params=params)
        if not isinstance(trades, list) or any(not isinstance(row, dict) for row in trades):
            raise ValueError("invalid trades payload")
        trades.sort(key=lambda row: exchange_timestamp(row.get("timestamp")) or 0, reverse=True)
        market["tape"] = [trade_row(row) for row in trades[:tape]]
    except (ccxt.BaseError, requests.RequestException, *PAYLOAD_ERRORS) as exc:
        market["errors"].append(error("tape", exc))


def error(step, exc):
    # Class names preserve the failure category without returning upstream bodies.
    return {"step": step, "kind": type(exc).__name__}


def discover(exchange, asset, result):
    try:
        exchange.load_markets()
    except (ccxt.BaseError, requests.RequestException, *PAYLOAD_ERRORS) as exc:
        result["errors"].append(error("listings", exc))
        return []

    if not isinstance(exchange.markets, dict):
        result["errors"].append({"step": "listings", "kind": "InvalidMarketCatalog"})
        return []
    if not exchange.markets:
        result["errors"].append({"step": "listings", "kind": "EmptyMarketCatalog"})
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


def open_exchange(stack, venue, timeout):
    session = stack.enter_context(PublicSession(READ_POSTS.get(venue, ())))
    if venue in NATIVE_MARKET_ADAPTERS:
        return NATIVE_MARKET_ADAPTERS[venue](session, timeout)
    config = {
        "timeout": timeout * 1000, "enableRateLimit": True, "session": session,
    }
    if venue in MARKET_TYPES:
        config["options"] = {"fetchMarkets": {"types": list(MARKET_TYPES[venue])}}
    if venue == "bitfinex":
        config["options"] = {"fetchOrderBook": {"precision": "P0"}}
    return getattr(ccxt, venue)(config)


def discovery(exchange, venue, asset):
    restrictions = RESTRICTED_FEATURES.get(venue, ())
    result = venue_metadata(venue) | {
        "markets": [], "errors": [], "funding": None, "listed": None,
        "listings": [], "markets_omitted": 0,
        "capabilities": {
            "book": "book" not in restrictions and exchange.has.get("fetchOrderBook") is not False,
            "tape": "tape" not in restrictions and exchange.has.get("fetchTrades") is not False,
        },
    }
    return result, discover(exchange, asset, result)


def sample_books(exchange, result, markets, quote, max_markets, quote_overlap):
    selected = [row for row in markets if not quote or row["quote"] == quote]
    selected.sort(key=lambda row: (
        row.get("active") is False, row["type"] != "spot",
        restricted_orders(market_order_flags(exchange.id, row)),
        -quote_overlap.get(row["quote"], 0),
        row["quote"] not in ("USD", "USDT", "USDC"), row["symbol"],
    ))
    result["markets_omitted"] = max(0, len(selected) - max_markets)
    for row in selected[:max_markets]:
        result["markets"].append(snapshot(exchange, row, result["capabilities"]["book"]))


def supplemental(exchange, result, asset, tape):
    if tape and result["capabilities"]["tape"]:
        for market in result["markets"]:
            if market["active"] is not False:
                collect_tape(exchange, market, tape)
    try:
        result["funding"] = funding(exchange, asset)
    except (ccxt.BaseError, requests.RequestException, *PAYLOAD_ERRORS) as exc:
        result["errors"].append(error("funding", exc))
