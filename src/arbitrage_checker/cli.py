"""CLI for read-only cross-exchange market checks."""

import argparse
import json
import re
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from decimal import Decimal, InvalidOperation

from .catalog import ALIASES, ALL, PRESETS, venue_metadata
from .spreads import compare
from .venues import (
    discovery, market_order_flags, now_ms, open_exchange, restricted_orders, sample_books, supplemental, utc,
)


def terminal_text(text):
    return "".join(char if char.isprintable() else "?" for char in text)


class ArgumentParser(argparse.ArgumentParser):
    def error(self, message):
        super().error(terminal_text(message))


def currency(value):
    value = value.strip().upper()
    if not re.fullmatch(r"[A-Z0-9][A-Z0-9._-]{0,29}", value):
        raise argparse.ArgumentTypeError("expected an asset or quote ticker, such as BTC or USD")
    return value


def venue_list(value):
    names = (item.strip().lower() for item in value.split(","))
    venues = tuple(dict.fromkeys(ALIASES.get(name, name) for name in names))
    unknown = set(venues).difference(ALL)
    if unknown:
        raise argparse.ArgumentTypeError(f"unknown venue(s): {', '.join(sorted(unknown))}")
    return venues


def bounded_int(low, high):
    def parse(value):
        try:
            parsed = int(value)
        except ValueError:
            parsed = low - 1
        if not low <= parsed <= high:
            raise argparse.ArgumentTypeError(f"expected an integer from {low} to {high}")
        return parsed
    return parse


def decimal_value(low, high):
    def parse(value):
        try:
            parsed = Decimal(value)
        except InvalidOperation:
            raise argparse.ArgumentTypeError("expected a finite number") from None
        if not parsed.is_finite() or not Decimal(low) <= parsed <= Decimal(high):
            raise argparse.ArgumentTypeError(f"expected a number from {low} to {high}")
        return parsed
    return parse


def scan(args):
    venues = args.venues or PRESETS[args.preset]
    started = now_ms()
    with ExitStack() as stack, ThreadPoolExecutor(max_workers=min(args.workers, len(venues))) as pool:
        exchanges = [open_exchange(stack, venue, args.timeout) for venue in venues]
        catalogs = list(pool.map(lambda item: discovery(*item, args.asset), zip(exchanges, venues)))
        results = [result for result, _ in catalogs]

        if not args.discovery_only:
            quote_groups = {
                (result["comparison_group"], market["quote"])
                for result, markets in catalogs for market in markets
                if result["capabilities"]["book"] and market["type"] == "spot"
                and market.get("active") is not False
                and not restricted_orders(market_order_flags(result["venue"], market))
            }
            overlap = Counter(quote for _, quote in quote_groups)
            list(pool.map(
                lambda item: sample_books(item[0], *item[1], args.quote, args.max_markets, overlap),
                zip(exchanges, catalogs),
            ))

        book_as_of = now_ms()
        spreads, coverage = compare(
            results, args.size, args.fee_bps, args.max_age * 1000, args.max_skew * 1000, book_as_of
        )
        if not args.discovery_only:
            list(pool.map(lambda item: supplemental(*item, args.asset, args.tape), zip(exchanges, results)))
    return {
        "schema_version": "legacy-1.1", "asset": args.asset, "quote_filter": args.quote,
        "market_number_encoding": "decimal strings from CCXT normalized inputs; upstream floats may have lost wire precision",
        "started_at": utc(started), "as_of": utc(book_as_of), "completed_at": utc(now_ms()),
        "discovery_only": args.discovery_only, "size": str(args.size),
        "fee_bps_per_leg": str(args.fee_bps) if args.fee_bps is not None else None,
        "max_age_seconds": args.max_age, "max_skew_seconds": args.max_skew,
        "venues": results, "spot_spreads": spreads, "spot_comparison_coverage": coverage,
    }


def show(report):
    def line(text):
        print(terminal_text(text))

    phase = "market listings" if report["discovery_only"] else "market snapshot"
    line(f"{report['asset']} {phase} | {report['as_of']}")
    for venue in report["venues"]:
        print()
        line(venue["venue"])
        for item in venue["errors"]:
            line(f"  {item['step']}: {item['kind']}")
        if venue["listed"] is False:
            print("  No matching spot, perpetual or futures listings")
        elif venue["listed"]:
            line("  Listings: " + ", ".join(
                f"{market['symbol']} ({market['type']})" for market in venue["listings"]
            ))
        if venue.get("markets_omitted"):
            line(f"  {venue['markets_omitted']} books omitted by --max-markets")
        if not report["discovery_only"]:
            for feature, supported in venue["capabilities"].items():
                if not supported:
                    line(f"  Public {feature} coverage unavailable")
        for market in venue["markets"]:
            book = market["book"]
            if book:
                bid = book["bids"][0][0] if book["bids"] else None
                ask = book["asks"][0][0] if book["asks"] else None
                stamp = (
                    f"{book['age_ms'] / 1000:.1f}s old at snapshot" if book["quality"] == "usable"
                    else book["quality"].replace("_", " ")
                )
                line(f"  {market['symbol']}  bid {bid} / ask {ask}  ({stamp})")
            flags = [flag for flag, enabled in market.get("order_flags", {}).items() if enabled]
            if flags:
                line(f"  {market['symbol']}  {', '.join(flags).replace('_', ' ')}")
            for row in market["tape"]:
                line(f"    {row['time']}  {row['side']} {row['amount']} @ {row['price']}")
            for item in market["errors"]:
                line(f"  {market['symbol']} {item['step']}: {item['kind']}")
        funding = venue["funding"]
        if funding:
            if funding["deposit"] is not None or funding["withdrawal"] is not None:
                line(f"  Asset-level funding  deposit={funding['deposit']} withdrawal={funding['withdrawal']}")
            for row in funding["networks"]:
                directions = f"deposit={row['deposit']} withdrawal={row['withdrawal']}"
                label = row["network"] or row.get("component_name") or "Unspecified network"
                line(f"  {label}  {row.get('component_status', directions)}")
            if not funding["networks"]:
                print("  Transfer networks unknown")

    if report["discovery_only"]:
        return
    print()
    line(f"Indicative spot spreads at size {report['size']} (matched by ticker)")
    for row in report["spot_spreads"]:
        net = row["fee_adjusted_quote"]
        adjustment = (
            f" | with assumed trading fees {Decimal(net):.8g} {row['quote']}" if net is not None else ""
        )
        line(f"  {row['buy_venue']} → {row['sell_venue']}  {row['quote']}  "
             f"{Decimal(row['gross_bps']):.2f} bps{adjustment}")
    if not report["spot_spreads"]:
        evaluated = report["spot_comparison_coverage"]["evaluated"]
        if evaluated:
            line(f"  No positive gross spread across {evaluated} evaluated directions")
        else:
            print("  No comparable cross-venue books at the requested size and freshness")


def main(argv=None):
    parser = ArgumentParser(prog="arb-check", description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    venues_parser = commands.add_parser("venues", help="show venue IDs and presets")
    venues_parser.add_argument("--json", action="store_true", help="include aliases and validation status")
    args_parser = commands.add_parser("scan", help="fetch a live snapshot for one asset")
    args_parser.add_argument("asset", type=currency)
    args_parser.add_argument("--quote", type=currency, help="limit books and tape to this quote")
    selection = args_parser.add_mutually_exclusive_group()
    selection.add_argument("--preset", choices=tuple(PRESETS), default="default")
    selection.add_argument("--venues", type=venue_list, help="comma-separated venue IDs")
    args_parser.add_argument("--discovery-only", action="store_true",
                             help="list venues and markets without depth, tape or funding requests")
    args_parser.add_argument("--workers", type=bounded_int(1, 24), default=12,
                             help="maximum concurrent venues per phase (default: 12)")
    args_parser.add_argument("--size", type=decimal_value("0.00000001", "1000000000000"),
                             default=Decimal(1), help="base units per leg (default: 1)")
    args_parser.add_argument("--fee-bps", type=decimal_value("0", "10000"),
                             help="assumed taker fee per leg, in basis points")
    args_parser.add_argument("--tape", type=bounded_int(0, 30), default=0,
                             help="recent prints per sampled market (default: 0)")
    args_parser.add_argument("--max-markets", type=bounded_int(1, 30), default=6,
                             help="maximum books per venue (default: 6)")
    args_parser.add_argument("--max-age", type=bounded_int(1, 300), default=30,
                             help="maximum book age in seconds for spread calculation (default: 30)")
    args_parser.add_argument("--max-skew", type=bounded_int(1, 60), default=10,
                             help="maximum time between paired books in seconds (default: 10)")
    args_parser.add_argument("--timeout", type=bounded_int(1, 30), default=8,
                             help="HTTP timeout in seconds per request (default: 8)")
    args_parser.add_argument("--json", action="store_true", help="emit a machine-readable report")

    args = parser.parse_args(argv)
    if args.command == "venues":
        if args.json:
            print(json.dumps({
                "presets": dict(PRESETS), "aliases": ALIASES,
                "venues": [venue_metadata(venue) for venue in ALL],
            }, indent=2))
        else:
            for preset, venues in PRESETS.items():
                print(f"{preset}: " + ", ".join(venues))
        return 0
    report = scan(args)
    if args.json:
        print(json.dumps(report, allow_nan=False, indent=2))
    else:
        show(report)
    return 0 if any(row["listed"] is not None for row in report["venues"]) else 1


if __name__ == "__main__":
    raise SystemExit(main())
