"""CLI for read-only cross-exchange market checks."""

import argparse
import json
import re
from concurrent.futures import ThreadPoolExecutor
from decimal import Decimal, InvalidOperation

try:
    from .spreads import compare
    from .venues import ALL, DEFAULT, now_ms, scan_venue, utc
except ModuleNotFoundError as error:
    if error.name not in {"ccxt", "requests"} or __name__ != "__main__":
        raise
    raise SystemExit(
        "the legacy Python CLI requires optional dependencies; "
        "install them with: pip install 'arbitrage-checker[legacy]'"
    ) from None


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
    venues = tuple(dict.fromkeys(item.strip().lower() for item in value.split(",")))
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
    venues = args.venues or (ALL if args.preset == "all" else DEFAULT)
    started = now_ms()
    with ThreadPoolExecutor(max_workers=len(venues)) as pool:
        jobs = [
            pool.submit(scan_venue, venue, args.asset, args.quote, args.tape, args.max_markets, args.timeout)
            for venue in venues
        ]
        results = [job.result() for job in jobs]

    as_of = now_ms()
    spreads, coverage = compare(
        results, args.size, args.fee_bps, args.max_age * 1000, args.max_skew * 1000, as_of
    )
    return {
        "schema_version": "legacy-1.1", "asset": args.asset, "quote_filter": args.quote,
        "market_number_encoding": "decimal strings from CCXT normalized inputs; upstream floats may have lost wire precision",
        "started_at": utc(started), "as_of": utc(as_of), "size": str(args.size),
        "fee_bps_per_leg": str(args.fee_bps) if args.fee_bps is not None else None,
        "max_age_seconds": args.max_age, "max_skew_seconds": args.max_skew,
        "venues": results, "spot_spreads": spreads, "spot_comparison_coverage": coverage,
    }


def show(report):
    def line(text):
        print(terminal_text(text))

    line(f"{report['asset']} market snapshot | {report['as_of']}")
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
        for market in venue["markets"]:
            book = market["book"]
            if book:
                bid = book["bids"][0][0] if book["bids"] else None
                ask = book["asks"][0][0] if book["asks"] else None
                stamp = (
                    f"{book['age_ms'] / 1000:.1f}s old" if book["quality"] == "usable"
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
            for row in funding["networks"]:
                directions = f"deposit={row['deposit']} withdrawal={row['withdrawal']}"
                label = row["network"] or row.get("component_name") or "Unspecified network"
                line(f"  {label}  {row.get('component_status', directions)}")
            if not funding["networks"]:
                print("  Transfer networks unknown")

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
    commands.add_parser("venues", help="show supported venue IDs and presets")
    args_parser = commands.add_parser("scan", help="fetch a live snapshot for one asset")
    args_parser.add_argument("asset", type=currency)
    args_parser.add_argument("--quote", type=currency, help="limit books and tape to this quote")
    selection = args_parser.add_mutually_exclusive_group()
    selection.add_argument("--preset", choices=("default", "all"), default="default")
    selection.add_argument("--venues", type=venue_list, help="comma-separated venue IDs")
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
        print("default: " + ", ".join(DEFAULT))
        print("all: " + ", ".join(ALL))
        return 0
    report = scan(args)
    if args.json:
        print(json.dumps(report, allow_nan=False, indent=2))
    else:
        show(report)
    return 0 if any(row["listed"] is not None for row in report["venues"]) else 1


if __name__ == "__main__":
    raise SystemExit(main())
