# Offline analysis

arbchk can analyse saved data without any network access. Every command in
this guide reads local files, emits one bounded JSON document (with `--json`
for a single line) and never places an order or moves funds.

## Inputs

| Command | Input |
|---|---|
| `evidence stats FILE` | an NDJSON evidence archive (books, trades, opportunities) |
| `options --input FILE` | a JSON option chain |
| `positions --input FILE` | a JSON position book |
| `funding --input FILE` | a saved `carry` report |
| `pnl --input FILE` | a JSON fill ledger |

Write decimal values as JSON strings; integer JSON numbers are also accepted.
Prices, margins and P&L are computed in exact rational arithmetic and printed
as decimal strings (option Greeks are the exception - they use double math).

## Options

```sh
arb-check options --input chain.json --as-of 1700000000000 --json
arb-check options --input chain.json --as-of 1700000000000 \
  --scenario -500 --scenario 0,1000,30 --hedge -0.1 --json
```

A chain is an array of contracts (or `{"contracts": [...]}`):

```json
[
  {"contract": "BTC-C", "type": "call", "underlying": "100",
   "strike": "100", "mark": "7.965567455", "expiry_ms": 1731536000000, "size": "2"},
  {"contract": "BTC-P", "type": "put", "underlying": "100",
   "strike": "100", "mark": "7.965567455", "expiry_ms": 1731536000000}
]
```

The report prices each contract with Black-Scholes at its implied volatility
and reports `delta`, `gamma`, `vega` (per 1% vol) and `theta` (per day) per
unit, then sums them size-weighted per underlying in `net`.

- `--scenario SPOT_BPS[,VOL_BPS[,DAYS]]` (repeatable) reprices the chain with
  the underlying shifted, every implied vol scaled and the valuation rolled
  forward, reporting per-contract price and P&L plus the chain total.
- `--hedge DELTA` nets the size-weighted chain delta against an existing
  underlying position delta and reports the buy or sell that neutralizes it.
  All contracts must share one underlying.
- `--rate N` is a continuously compounded annual rate (default 0).

## Positions

```sh
arb-check positions --input book.json --equity 100 --stress -1000 --json
arb-check positions --input book.json --venue-equity bybit=10 --venue-equity okx=5 --json
```

A book is an array of positions (or `{"positions": [...]}`):

```json
[
  {"venue": "bybit", "symbol": "BTCUSDT", "side": "long", "size": "2",
   "entry": "100", "mark": "110", "leverage": "10", "maintenance_margin_bps": "50"}
]
```

`entry` defaults to `mark`; `mark` and `leverage` are required. Per position
the report gives notional, unrealized P&L, initial and maintenance margin, the
isolated-margin liquidation price (long: `entry * (1 - 1/leverage + mm)`,
short: `entry * (1 + 1/leverage - mm)`) and the distance to it in bps.

- `--equity DECIMAL` margins the whole book: margin balance, available margin,
  maintenance buffer, margin ratio, a `liquidatable` flag and
  `liquidation_shock_bps`, the exact uniform mark shock that brings margin
  balance to maintenance.
- `--venue-equity ID=AMOUNT` (repeatable) margins each exchange account on its
  own equity in `margin_accounts`; every venue holding a position must be
  funded.
- `--stress BPS` (repeatable) re-runs the book at each uniform mark shock.

## Funding

```sh
arb-check funding --input carry-report.json --json
```

The input is a saved `carry` report. Every observation with a usable funding
rate is annualized (`value * 525600 / interval_minutes`) and ranked lowest to
highest. `basket` pairs the lowest-paying venue (`long`, you receive funding)
against the highest-paying one (`short`), reports the annualized `capture_bps`
and, when both marks are present, the cross-venue `mark_spread_bps`.

## P&L ledger

```sh
arb-check pnl --input fills.json --method fifo --json
```

A ledger is an array of fills (or `{"fills": [...]}`):

```json
[
  {"asset": "BTC", "quote": "USDT", "side": "buy", "amount": "2", "price": "100", "fee": "0.1"},
  {"asset": "BTC", "quote": "USDT", "side": "sell", "amount": "2", "price": "120", "fee": "0.2"},
  {"asset": "BTC", "quote": "USDT", "kind": "funding", "amount": "-2"}
]
```

Fills match per asset and quote under `--method fifo` (default) or `average`.
Inventory may go short and flip through zero. `fee` is charged in the quote
unless `fee_asset` names the traded asset, in which case it is valued at the
fill price; any other fee asset is rejected. `kind: "funding"` entries adjust
net P&L without touching inventory.

Each ledger row reports `realized_pnl`, `fees`, `funding`, `net_pnl`,
`max_drawdown` (deepest peak-to-trough fall of the running realized P&L),
`open_amount`, `open_cost` and `average_entry`.

## Evidence statistics

```sh
arb-check evidence stats capture.ndjson --json
```

For a saved NDJSON archive this reports event counts and, per area:

- `trades`: count and sides, duplicate IDs, base volume, quote notional,
  VWAP, fill-size quantiles and the effective spread against the prevailing
  mid (round-trip cost in bps).
- `books`: count per venue, exchange-to-receive latency quantiles, crossed and
  stale books, top-of-book spread, microprice distance from the mid, mean
  top imbalance, and resting depth within 10, 25 and 50 bps.
- `volatility`: per venue and market mid volatility in bps and return-sign
  persistence.

## Machine contracts

`arb-check schema [NAME] [--list]` prints the JSON Schema for a command's
output, so an agent can validate documents before trusting them.

Exit codes: `0` success, `1` runtime or evidence failure, `2` usage error.
