"""Reviewed public venue adapters and named coverage presets."""

from types import MappingProxyType

DEFAULT = ("kraken", "bitstamp", "bitflyer", "krakenfutures", "coinbase")
KOREA = ("upbit", "bithumb", "coinone", "korbit", "gopax")
JAPAN = ("bitflyer", "bitbank", "bittrade", "btcbox", "coincheck", "zaif")

# Union of the CMC spot and derivatives top ten reviewed on 2026-12-05.
# Binance and KuCoin expose their spot and futures catalogs through unified adapters.
RANKED = (
    "binance", "coinbase", "upbit", "okx", "bybit", "bitget", "gate",
    "kucoin", "mexc", "htx", "bingx", "xt",
)
MORE_CENTRALIZED = (
    "backpack", "binanceus", "bit2me", "bitfinex", "bitrue", "bitso", "bitteam",
    "bitvavo", "btcmarkets", "btcturk", "btse", "bullish", "bybiteu", "bybitid",
    "cex", "coinmate", "coinsph", "cryptocom", "deepcoin", "delta", "deribit",
    "foxbit", "gateeu", "gemini", "hashkey", "hollaex", "independentreserve",
    "indodax", "latoken", "lbank", "luno", "ndax", "okxus", "paymium", "phemex",
    "poloniex", "revolutx", "tokocrypto", "toobit", "weex", "whitebit", "woo",
)
ORDERBOOK_DEX = (
    "apex", "aster", "dydx", "extended", "grvt", "hibachi", "hyperliquid", "lighter",
    "nado", "pacifica", "paradex",
)
PARTIAL = (
    "bit2c", "blockchaincom", "coinbaseinternational", "coinspot", "cryptomus", "onetrading",
)
CONDITIONAL = (
    "bequant", "bigone", "bitbns", "bitopro", "blofin", "digifinex", "fmfwio",
    "hitbtc", "mercado", "p2b", "zebpay",
)
ALL = tuple(dict.fromkeys((*RANKED, *DEFAULT, *KOREA, *JAPAN, *MORE_CENTRALIZED, *ORDERBOOK_DEX, *PARTIAL, *CONDITIONAL)))
PRESETS = MappingProxyType({
    "default": DEFAULT, "ranked": RANKED, "korea": KOREA, "japan": JAPAN,
    "orderbook-dex": ORDERBOOK_DEX, "all": ALL,
})

# Related regional/product feeds may overlap. Keep them individually visible and
# suppress signals between members of the same group.
RELATED = {
    "binanceus": "binance", "bybiteu": "bybit", "bybitid": "bybit",
    "coinbaseinternational": "coinbase", "gateeu": "gate", "okxus": "okx",
    "krakenfutures": "kraken", "bequant": "hitbtc", "fmfwio": "hitbtc",
}
ALIASES = {"digitalx": "korbit"}
RESTRICTED_FEATURES = {
    "bit2c": ("book", "tape"),
    "coinspot": ("book", "tape"),
    "cryptomus": ("book", "tape"),
    "hyperliquid": ("tape",),
}
MARKET_TYPES = {
    "bybit": ("spot", "linear", "inverse"),
    "gate": ("spot", "swap", "future"),
    "okx": ("spot", "swap", "future"),
}
READ_POSTS = {
    "cex": (
        ("trade.cex.io", "/api/spot/rest-public/get_currencies_info"),
        ("trade.cex.io", "/api/spot/rest-public/get_order_book"),
        ("trade.cex.io", "/api/spot/rest-public/get_pairs_info"),
        ("trade.cex.io", "/api/spot/rest-public/get_processing_info"),
        ("trade.cex.io", "/api/spot/rest-public/get_trade_history"),
    ),
    "grvt": (
        ("market-data.grvt.io", "/full/v1/all_instruments"),
        ("market-data.grvt.io", "/full/v1/book"),
        ("market-data.grvt.io", "/full/v1/currency"),
        ("market-data.grvt.io", "/full/v1/trade_history"),
    ),
    "hyperliquid": (("api.hyperliquid.xyz", "/info"),),
}


def venue_metadata(venue):
    if venue in CONDITIONAL or venue == "gopax":
        validation = "unavailable_from_test_environment"
    elif venue in PARTIAL or venue in ("bullish", "hyperliquid"):
        validation = "partial"
    else:
        validation = "sampled"
    return {
        "venue": venue,
        "venue_type": "orderbook_dex" if venue in ORDERBOOK_DEX else "centralized",
        "comparison_group": RELATED.get(venue, venue),
        "validation": validation,
    }
