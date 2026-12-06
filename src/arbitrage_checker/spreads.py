"""Compare same-ticker spot books at a common base size."""

from collections import defaultdict
from decimal import Decimal, localcontext
from fractions import Fraction
from itertools import permutations

from .venues import book_levels, market_decimal, utc

# HTTP Date is normally rounded to whole seconds. Allow modest clock drift.
CLOCK_TOLERANCE_MS = 2000
BOOK_CLOCKS = ("requested_at_ms", "received_at_ms", "exchange_time_ms", "http_time_ms")


def _decimal_result(value):
    """Represent terminating cash flows exactly. Round repeating ratios for display."""
    denominator = value.denominator
    for factor in (2, 5):
        while denominator % factor == 0:
            denominator //= factor
    with localcontext() as ctx:
        # Inputs are bounded by market_decimal. A finite decimal can need up
        # to log2(denominator) fractional places (e.g. denominator = 2**n).
        ctx.prec = (len(str(abs(value.numerator))) + value.denominator.bit_length()
                    if denominator == 1 else 34)
        return Decimal(value.numerator) / Decimal(value.denominator)


def _fill(levels, size):
    remaining = Fraction(size)
    total = Fraction()
    for price, amount in levels:
        fill = min(remaining, Fraction(market_decimal(amount)))
        total += fill * Fraction(market_decimal(price))
        remaining -= fill
        if not remaining:
            return total
    return None


def filled_quote(levels, size):
    # Callers supply asks or bids already ordered for the requested side.
    # Preserve their ordering while validating each row before walking it.
    book_levels(levels)
    size = market_decimal(size)
    if size <= 0:
        raise ValueError("invalid fill size")
    total = _fill((row[:2] for row in levels), size)
    return _decimal_result(total) if total is not None else None


def mark_quality(book, as_of, max_age):
    times = [book[key] for key in BOOK_CLOCKS if book.get(key) is not None]
    received = book.get("received_at_ms")
    if received is None or any(type(t) is not int or t <= 0 for t in times):
        book.update(quality="clock_error", age_ms=None, stale=True)
        return
    future_timestamp = (max(times) > received + CLOCK_TOLERANCE_MS or received > as_of
                        or (book.get("requested_at_ms") or 0) > received)
    book["age_ms"] = as_of - min(times)
    if future_timestamp:
        book["quality"] = "clock_error"
    elif book["age_ms"] > max_age:
        book["quality"] = "stale"
    else:
        try:
            bids = book_levels(book["bids"], descending=True)
            asks = book_levels(book["asks"])
            book.update(bids=bids, asks=asks)
            if not asks or not bids:
                book["quality"] = "one_sided"
            elif Decimal(bids[0][0]) >= Decimal(asks[0][0]):
                book["quality"] = "locked_or_crossed"
            else:
                book["quality"] = "usable"
        except (KeyError, ValueError):
            book["quality"] = "invalid_book"
    book["stale"] = book["age_ms"] > max_age


def clock_skews(buy_book, sell_book):
    return {
        key.removesuffix("_ms"): abs(buy_book[key] - sell_book[key])
        for key in BOOK_CLOCKS
        if buy_book.get(key) is not None and sell_book.get(key) is not None
    }


def compare(results, size, fee_bps, max_age_ms, max_skew_ms, as_of):
    size = market_decimal(size)
    if size <= 0:
        raise ValueError("invalid comparison size")
    fee = Fraction(market_decimal(fee_bps)) / 10_000 if fee_bps is not None else None
    if fee is not None and not 0 <= fee <= 1:
        raise ValueError("invalid fee")
    by_pair = defaultdict(list)
    coverage = dict.fromkeys((
        "usable_spot_books", "restricted_spot_books", "pairs_tested", "skipped_clock_skew",
        "skipped_insufficient_depth", "evaluated", "positive_gross",
    ), 0)
    for result in results:
        for market in result["markets"]:
            book = market["book"]
            if book is None:
                continue
            mark_quality(book, as_of, max_age_ms)
            if market["type"] != "spot" or book["quality"] != "usable":
                continue
            flags = market.get("order_flags", {})
            if market.get("active") is False or any(flags.get(flag) for flag in (
                "post_only", "cancel_only", "auction_mode", "view_only", "market_orders_disabled",
                "limit_only", "trading_disabled", "is_disabled",
            )):
                coverage["restricted_spot_books"] += 1
                continue
            by_pair[(market["base"], market["quote"])].append((
                result["venue"], market, _fill(book["asks"], size), _fill(book["bids"], size),
            ))
            coverage["usable_spot_books"] += 1

    spreads = []
    for (base, quote), markets in by_pair.items():
        for (buy_venue, buy, buy_cost, _), (sell_venue, sell, _, sell_value) in permutations(markets, 2):
            if buy_venue == sell_venue:
                continue
            coverage["pairs_tested"] += 1
            buy_book, sell_book = buy["book"], sell["book"]
            skews = clock_skews(buy_book, sell_book)
            age_basis_skew = abs(buy_book["age_ms"] - sell_book["age_ms"])
            skew = max(age_basis_skew, *skews.values())
            if skew > max_skew_ms:
                coverage["skipped_clock_skew"] += 1
                continue
            if buy_cost is None or sell_value is None:
                coverage["skipped_insufficient_depth"] += 1
                continue
            coverage["evaluated"] += 1
            gross = sell_value - buy_cost
            if gross <= 0:
                continue
            gross_bps = gross * 10_000 / buy_cost
            net = sell_value * (1 - fee) - buy_cost * (1 + fee) if fee is not None else None
            spreads.append((gross_bps, {
                "base": base, "quote": quote, "size": str(size),
                "buy_venue": buy_venue, "buy_symbol": buy["symbol"],
                "sell_venue": sell_venue, "sell_symbol": sell["symbol"],
                "buy_vwap": str(_decimal_result(buy_cost / Fraction(size))),
                "sell_vwap": str(_decimal_result(sell_value / Fraction(size))),
                "gross_quote": str(_decimal_result(gross)), "gross_bps": str(_decimal_result(gross_bps)),
                "fee_adjusted_quote": str(_decimal_result(net)) if net is not None else None,
                "buy_age_basis_at": utc(as_of - buy_book["age_ms"]),
                "sell_age_basis_at": utc(as_of - sell_book["age_ms"]),
                "snapshot_skew_ms": skew, "clock_skews_ms": skews,
                "age_basis_skew_ms": age_basis_skew,
                "identity_basis": "normalized_ticker",
            }))
    coverage["positive_gross"] = len(spreads)
    return [row for _, row in sorted(spreads, key=lambda record: record[0], reverse=True)], coverage
