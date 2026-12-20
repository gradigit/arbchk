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
| `fees [--venue ID] [--volume N]` | the built-in verified fee table (no input file) |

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

- `--as-of` takes epoch milliseconds or an ISO-8601 UTC instant such as
  `2024-11-13T22:13:20Z` (fractional seconds allowed), and a contract's
  `expiry_ms` accepts the same forms.
- `--scenario SPOT_BPS[,VOL_BPS[,DAYS]]` (repeatable) reprices the chain with
  the underlying shifted, every implied vol scaled and the valuation rolled
  forward, reporting per-contract price and P&L plus the chain total.
- `--hedge DELTA` nets the size-weighted chain delta against an existing
  underlying position delta and reports the buy or sell that neutralizes it.
  All contracts must share one underlying.
- `--rate N` is a continuously compounded annual rate (default 0).
- `--expiry TIME` (repeatable) keeps only the selected expiries; `expiries`
  always lists the distinct expiries priced and an empty chain is rejected.
- Each contract also reports `intrinsic`, `time_value` and `breakeven`.

The `surface` section groups priced contracts per expiry: the ATM strike and
its averaged IV, every strike's call and put IV, the strikes nearest 25 delta
on each wing and the resulting `skew_25d`. The `parity` section pairs calls
and puts quoted at the same strike and expiry, derives each pair's implied
forward (`K + (C - P) e^(rT)`), reports its deviation from the mean in bps,
and gives the expiry's mean forward and dispersion across strikes so a
put-call parity break is visible. The `payoff` section evaluates the sized
chain at expiry on a grid from zero to twice the underlying, with
interpolated breakevens and the best and worst P&L on the grid.

## Positions

```sh
arb-check positions --input book.json --equity 100 --stress -1000 --json
arb-check positions --input book.json --venue-equity bybit=10 --venue-equity okx=5 --json
```

A book is an array of positions (or `{"positions": [...]}`):

```json
[
  {"venue": "bybit", "symbol": "BTCUSDT", "side": "long", "size": "2",
   "entry": "100", "mark": "110", "leverage": "10", "maintenance_margin_bps": "50",
   "funding_bps": "1", "interval_minutes": "480"}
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
- `--stress BPS` (repeatable) re-runs the book - and every margin account - at
  each uniform mark shock.

`portfolio.net_base` sums the signed size per `symbol`, which is the delta a
hedge or limit check needs (unlike `net_exposure`, which is quote notional
and mixes assets).

Optional `funding_bps` (a rate per interval) and `interval_minutes` (default
480) accrue funding on the marked notional: longs pay a positive rate and
shorts receive it. Rows then report `funding_quote_per_interval` and
`funding_quote_per_day`, and the summary sums them.

## Funding

```sh
arb-check funding --input carry-report.json --json
```

The input is a saved `carry` report. Every observation with a usable funding
rate is annualized (`value * 525600 / interval_minutes`) and ranked lowest to
highest. `basket` pairs the lowest-paying venue (`long`, you receive funding)
against the highest-paying one (`short`), reports the annualized `capture_bps`
and, when both marks are present, the cross-venue `mark_spread_bps`. Each row
keeps its mark, mark/index basis, next settlement time and, when the report is
dated, the minutes to settlement. Add `--capital QUOTE` to size the pair
delta-neutral: the basket then reports `base_size`, each leg's notional and
the annual funding it earns (`annual_funding_quote`).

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
`open_amount`, `open_cost` and `average_entry`. `--by-venue` keeps one ledger
per venue instead of realizing a cross-venue round trip as one, and
`--detail` adds every matched lot (`matches`: fill, lot price, amount,
realized) plus the remaining `open_lots`.

## Evidence statistics

```sh
arb-check evidence stats capture.ndjson --json
```

For a saved NDJSON archive this reports event counts and, per area:

- `trades`: count and sides, duplicate IDs, base volume, quote notional,
  VWAP, fill-size quantiles, the effective spread against the prevailing mid
  (round-trip cost in bps), the age of that mid at the trade, and a per-venue
  `by_venue` table (count, sides, volume, notional, VWAP).
- `books`: count per venue, exchange-to-receive latency quantiles (global and
  per venue), crossed and stale books, feed epoch changes (a reconnect
  invalidates older books), a per-venue `by_venue` table (spread quantiles,
  mean top imbalance, update cadence and epoch changes), microprice distance from the mid,
  mean top imbalance, resting depth within 10, 25 and 50 bps, and sequence
  gaps, repeats or reordering across the capture stream.
- `volatility`: per venue and market mid volatility in bps and return-sign
  persistence.

## Execution receipts

```sh
arb-check evidence walk capture.ndjson --venue binance --market BTC/USDT --size 1.5 --fee-bps 10 --json
arb-check evidence walk capture.ndjson --market BTC/USDT --size 1.5 --json
arb-check evidence walk capture.ndjson --market BTC/USDT --size 10 --plan --json
```

`evidence walk` keeps the latest book per venue and market from a capture and
fills a requested size level by level.

- With `--venue` it returns one receipt: per-level `fills`, `filled` and
  `remaining`, `notional`, `average_price`, `worst_price`, `slippage_bps`
  against the mid, and with `--fee-bps` the `fee_quote` and `net_quote`.
- Without `--venue` it walks every saved book for the market and ranks the
  receipts best price first (cheapest to buy, richest to sell) under `venues`.
- `--plan` allocates the size across all books, cheapest level first,
  reporting each venue's fill and the combined `average_price` and `remaining`.

Fees can differ per venue: `--venue-fee ID=BPS` charges one venue its own
rate, and `--fees` first applies the built-in verified taker defaults. The
ranking and the plan compare fee-adjusted prices, and every row reports
`fee_source` (`override`, `default` or `uniform`).

```sh
arb-check evidence book capture.ndjson --venue binance --market BTC/USDT --levels 5 --json
arb-check evidence book capture.ndjson --all --json
arb-check evidence tape capture.ndjson --venue binance --market BTC/USDT --trades 20 --json
```

`evidence book` prints the latest saved ladder for one venue and market -
best bid and ask, mid, spread and cumulative base depth per level (capped by
`--levels`, default 10) - so a receipt can be read against its book. `--all`
lists a compact row per saved book instead. `evidence tape` prints the latest
trades for one venue and market plus the total `matched` count.

## Fees

```sh
arb-check fees --venue kraken --volume 25000 --json
```

`fees` prints the fee table used by default. `--volume N` picks the tier for
that 30-day volume, and `--venue ID` narrows the table to one venue, adding
every published tier of its ladder (`tiers`: min volume, maker, taker) to the
JSON and printing it in the text output. A `--fee-profile FILE` and
`--fee-group ID=GROUP` override rates the same way they do on live commands.

## Machine contracts

`arb-check schema [NAME] [--list]` prints the JSON Schema for a command's
output, so an agent can validate documents before trusting them.

Exit codes: `0` success, `1` runtime or evidence failure, `2` usage error.
