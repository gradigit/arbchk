#!/usr/bin/env python3
"""Verify native live selection before any exchange connection is established."""

import json
import os
import socket
import subprocess
import sys
import tempfile
from pathlib import Path


def exercise(env, allowlist):
    def run(*args):
        return subprocess.run(["./arb-check", *args], capture_output=True, env=env, text=True, timeout=8)

    def reject(expected, *args):
        result = run(*args)
        assert result.returncode == 2 and not result.stdout, result
        assert expected in result.stderr, result.stderr

    def start(*args, asset="BTC"):
        # Books require a REST catalog before opening a socket. The proxy
        # below rejects those requests locally, regardless of host DNS.
        result = run("live", asset, "--channels", "book", "--seconds", "1", *args)
        assert result.returncode == 1 and result.stdout, result
        lines = result.stdout.splitlines()
        record = json.loads(lines[0])
        assert record["event"] == "start" and record["schema_version"] == 1, record
        assert all(feed["channel"] == "book" for feed in record["feeds"]), record
        for feed in record["feeds"]:
            assert feed["product_resolution"] == ("syntactic_candidate" if feed["product"] else "catalog_pending")
        summary = json.loads(lines[-1])
        assert summary["event"] == "summary" and all(
            feed["product"] == "" and feed["product_resolution"] == "catalog_pending"
            for feed in summary["feeds"]
        ), summary
        return record

    def quotes(record):
        return {feed["venue"]: feed["quote"] for feed in record["feeds"]}

    def omissions(record):
        return {row["venue"]: row for row in record["omitted_venues"]}

    venues = {row["id"]: row for row in json.loads(run("venues", "--json").stdout)["venues"]}
    coverage = json.loads(run("coverage", "--json").stdout)
    assert {s["id"] for v in coverage["venues"] for s in v["native_surfaces"]} == set(venues)
    for entity in coverage["venues"]:
        for surface in entity["native_surfaces"]:
            venue = venues[surface["id"]]
            for field in ("live_book", "live_tape", "live_depth_limit", "live_unavailable_reason"):
                assert venue[field] == surface[field], (venue, surface)
    for venue, cap in (("kraken", 10), ("coinbase", 50), ("upbit", 30)):
        row = venues[venue]
        assert row["live_book"] and row["live_tape"] and row["live_depth_limit"] == cap, row
        assert row["live_unavailable_reason"] is None, row
    gopax = venues["gopax"]
    assert gopax["live_book"] is False and gopax["live_tape"] is False, gopax
    assert gopax["live_depth_limit"] is None and "GOPAX" in gopax["live_unavailable_reason"], gopax

    env.pop("ARBCHK_MARKET_DATA", None)
    for command in (("live", "BTC"), ("stream", "kraken", "BTC/USD"), ("tui", "BTC"), ("scan", "BTC")):
        reject("market data access disabled", *command)
    reject("unexpected option", "tui", "BTC", "--agent", "claude")
    env["ARBCHK_MARKET_DATA"] = "1"
    default = start()
    assert quotes(default) == {"kraken": "USD", "coinbase": "USD"}, default
    assert not omissions(default), default

    explicit = start("--venues", "binance,okx,kraken,upbit")
    assert quotes(explicit) == {"binance": "USDT", "okx": "USDT", "kraken": "USD", "upbit": "KRW"}, explicit
    common = start("--venues", "binance,okx", "--quote", "USDC", "--venue-quote", "okx=USDT")
    assert quotes(common) == {"binance": "USDC", "okx": "USDT"}, common
    stable = start("--venues", "binance,kraken", "--venue-fee", "binance=10", asset="USDT")
    assert quotes(stable) == {"kraken": "USD"} and "binance" in omissions(stable), stable

    overridden = start("--venues", "kraken", "--venue-quote", "kraken=eur", asset="USD")
    assert quotes(overridden) == {"kraken": "EUR"}, overridden

    korea = start("--preset", "korea")
    assert quotes(korea) == {venue: "KRW" for venue in ("upbit", "bithumb", "coinone", "digitalx")}, korea
    assert omissions(korea) == {
        "gopax": {
            "venue": "gopax",
            "channels": ["book"],
            "reason": gopax["live_unavailable_reason"],
        },
    }, korea

    full_feed = start("--preset", "live", "--venue-quote", "kraken=eur", "--venue-quote", "coinbase=usdc")
    full_feed_quotes = quotes(full_feed)
    native_quotes = {
        "coinbase": "USDC", "kraken": "EUR", "upbit": "KRW", "bitfinex": "USD",
        "binancetr": "TRY", "bitstamp": "USD", "bithumb": "KRW", "tokocrypto": "IDR", "coinone": "KRW", "digitalx": "KRW",
    }
    full_feed_ids = [key for key, row in venues.items() if row["live_book"] and row["live_tape"]]
    assert set(full_feed_quotes) == set(full_feed_ids), full_feed
    assert {row["id"] for row in json.loads(run("venues", "--preset", "live", "--json").stdout)["venues"]} == set(full_feed_ids)
    assert full_feed_quotes == {venue: native_quotes.get(venue, "USDT") for venue in full_feed_ids}, full_feed
    assert not omissions(full_feed), full_feed

    stablecoin = start("--preset", "live", asset="USDT")
    stablecoin_quotes = quotes(stablecoin)
    assert stablecoin_quotes["kraken"] == "USD" and stablecoin_quotes["upbit"] == "KRW", stablecoin
    assert set(omissions(stablecoin)) == set(full_feed_ids) - set(stablecoin_quotes), stablecoin
    assert all(row["quote"] == "USDT" and row["reason"] == "base equals implicit quote USDT"
               for row in omissions(stablecoin).values()), stablecoin
    won = start("--preset", "live", asset="KRW")
    assert set(omissions(won)) == {"upbit", "bithumb", "coinone", "digitalx"} and quotes(won)["binance"] == "USDT", won
    assert all(row["quote"] == "KRW" for row in omissions(won).values()), won

    allowlist.write_text(json.dumps(["coinbase", "upbit", "krakenfutures"]), encoding="utf-8")
    filtered = start("--preset", "live", "--allowlist", str(allowlist), "--quote", "USDT",
                     "--upbit-quote", "KRW")
    assert quotes(filtered) == {"coinbase": "USDT", "upbit": "KRW"}, filtered
    assert set(omissions(filtered)) == set(full_feed_ids) - {"coinbase", "upbit"}, filtered
    assert all(row["reason"] == "venue outside allowlist" for row in omissions(filtered).values()), filtered

    allowlist.write_text(json.dumps(["coinbase", "upbit", "coinone", "krakenfutures", "gopax"]), encoding="utf-8")
    all_spot = start("--preset", "all", "--allowlist", str(allowlist))
    assert quotes(all_spot) == {"coinbase": "USD", "upbit": "KRW", "coinone": "KRW"}, all_spot
    assert set(omissions(all_spot)) == {
        venue for venue, row in venues.items()
        if row["live_book"] and venue not in {"coinbase", "upbit", "coinone"}
    }, all_spot

    gold = start("--venues", "mexc", "--quote", "USDT", asset="GOLD(XAUT)")
    assert gold["feeds"][0]["product"] == "GOLD(XAUT)USDT", gold
    gold_preset = start("--preset", "live", asset="GOLD(XAUT)")
    assert quotes(gold_preset) == {"bitfinex": "USD", "mexc": "USDT"}, gold_preset
    assert all("invalid base or quote ticker" in row["reason"] for row in omissions(gold_preset).values())

    identity = ("live", "BTC")
    reject("unselected adapter", *identity, "--venues", "binance,kraken", "--venue-fee", "okx=10")
    reject("choose one of --venues and --preset", *identity, "--venues", "upbit", "--preset", "korea")
    reject("unknown live preset", *identity, "--preset", "derivatives")
    reject("duplicate live venue", *identity, "--venues", "upbit,UPBIT")
    reject("duplicate quote override", *identity, "--venue-quote", "kraken=USD", "--venue-quote", "KRAKEN=EUR")
    reject("expected --venue-quote ID=QUOTE", *identity, "--venue-quote", "kraken=")
    reject("unselected live venue", *identity, "--venue-quote", "upbit=KRW")
    reject("identical live base and quote", *identity, "--venues", "kraken", "--venue-quote", "kraken=BTC")
    reject("identical live base and quote", "live", "USDT", "--preset", "live", "--quote", "USDT")
    reject("GOPAX public live market subscriptions unavailable", *identity, "--venues", "gopax")
    reject("unsupported live venue krakenfutures", *identity, "--venues", "krakenfutures")
    reject("invalid parenthetical asset alias", "live", "GOLD(XAUT)&symbol=BTCUSDT", "--venues", "mexc")
    reject("invalid base or quote ticker for kraken", "live", "GOLD(XAUT)", "--venues", "kraken")
    reject("venue outside allowlist", *identity, "--venues", "kraken", "--allowlist", str(allowlist))
    reject("choose one of --upbit-quote and --venue-quote", "tui", "BTC", "--preset", "korea",
           "--upbit-quote", "KRW", "--venue-quote", "upbit=USDT")
    regional = ("routes", "BTC", "--korea-overseas")
    reject("require --budget", *regional)
    reject("requires both Korean and overseas venues", *regional, "--budget", "1000000",
           "--venues", "coinone,bithumb")
    reject("requires both Korean and overseas venues", *regional, "--budget", "1000000",
           "--venues", "gate,kucoin")
    reject("requires spot venues", *regional, "--budget", "1000000", "--venues", "coinone,bybitlinear")
    allowlist.write_text(json.dumps(["coinone", "bybitlinear"]), encoding="utf-8")
    reject("requires both Korean and overseas venues", *regional, "--budget", "1000000",
           "--allowlist", str(allowlist))
    reject("unselected venue", *regional, "--budget", "1000000", "--venues", "coinone,gate",
           "--venue-quote", "kraken=USD")

    reject("requires --budget", "screen", "BTC,ETH")
    reject("duplicate screen asset", "screen", "btc,BTC", "--budget", "100")
    reject("1 to 8", "screen", "A,B,C,D,E,F,G,H,I", "--budget", "100")
    reject("reporting currency", "screen", "BTC,USDT", "--budget", "100")
    screen = ("screen", "BTC,ETH", "--budget", "1000", "--no-transfers", "--timeout", "1")
    reject("requires trade sort", *screen, "--full-only", "--sort", "cycle")
    reject("requires trade sort", *screen, "--full-only", "--sort", "depth")
    reject("requires spot venues", *screen, "--venues", "binance,bybitlinear")
    reject("two spot venues", *screen, "--venues", "binance")
    reject("outside allowlist", *screen, "--venues", "binance,okx", "--allowlist", str(allowlist))
    result = run(*screen, "--limit", "1", "--fee-bps", "10")
    assert result.returncode == 1, result
    receipt = json.loads(result.stdout)
    assert set(receipt["venues"]) == {"binance", "okx", "bybit", "coinbase", "kraken", "bitstamp"}, receipt
    assert receipt["requested"] == receipt["archived"] == receipt["limited"] == 2, receipt
    assert receipt["current_priced"] == receipt["with_books"] == 0 and receipt["returned"] == 1, receipt
    row = receipt["rows"][0]
    assert not row["current"] and row["profit_quote"] is None and row["cycle_profit_quote"] is None, row
    assert row["reason"] == "listing_acquisition_incomplete" and row["reason"] in row["coverage_gaps"], row
    archived = json.loads(Path(row["snapshot_path"]).read_text())
    assert archived["asset"] == row["asset"] and archived["budget"] == "1000", archived
    filtered = run(*screen, "--sort", "depth", "--positive-only", "--venues", "binance,okx")
    depth = json.loads(filtered.stdout)
    assert filtered.returncode == 1 and depth["rows"] == [] and depth["sort"] == "depth", filtered
    assert depth["trade_basis"] == "positive_marginal" and depth["alternative_basis"] == "spend_at_target"


if __name__ == "__main__":
    if sys.argv[1:] != ["--offline"]:
        raise SystemExit("Run cli-live-selection through CTest in a trusted build directory.")
    with socket.socket() as closed_port, tempfile.TemporaryDirectory() as temp_dir:
        closed_port.bind(("127.0.0.1", 0))
        proxy = f"http://127.0.0.1:{closed_port.getsockname()[1]}"
        environment = dict(os.environ, https_proxy=proxy, HTTPS_PROXY=proxy, no_proxy="", NO_PROXY="",
                           XDG_STATE_HOME=temp_dir, XDG_CONFIG_HOME=temp_dir)
        exercise(environment, Path(temp_dir) / "allowlist.json")
