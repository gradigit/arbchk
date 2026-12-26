# Command and evidence reference

- [Acquire data](#acquire-data)
- [Read a capture](#read-a-capture)
- [Analyse saved data offline](#analyse-saved-data-offline)
- [Read route and transfer evidence](#read-route-and-transfer-evidence)
- [Read a capacity receipt](#read-a-capacity-receipt)
- [Read a budget decision](#read-a-budget-decision)
- [Screen a spot watchlist](#screen-a-spot-watchlist)
- [Price Korea–overseas capacity](#price-koreaoverseas-capacity)
- [Check regional FX and wallet observations](#check-regional-fx-and-wallet-observations)
- [Resolve fee assumptions](#resolve-fee-assumptions)
- [Dashboard](#dashboard)

## Acquire data

Check operator permission for the purpose and every selected venue before running an acquisition. Prefix just that acquisition with `env ARBCHK_MARKET_DATA=1`. Run `venues`, `coverage`, `gaps` and `evidence` without the opt-in. Exit status is 0 for success, 1 when data was acquired but no listing was established (or an evidence read failed), and 2 for a usage error or a refused network command. Diagnostics go to stderr; JSON results go to stdout. A failed command prints one line: a sentence, or from a command that prints JSON `{"error":{"code","message","hint","command","help"}}`. The codes are `unknown_command`, `unknown_option`, `unexpected_argument`, `duplicate_option`, `missing_value`, `missing_argument`, `invalid_value`, `invalid_argument`, `unknown_venue`, `unknown_preset`, `unknown_schema`, `market_data_disabled` and `failed`; `arb-check help --json` prints them with their meanings, beside every command's options.

- Find exact adapter IDs, live channel capability, depth caps, and documentation with `arb-check venues --json` (the rows are under `.venues`). `arb-check coverage --json` lists implemented capabilities by operator and adapter; `--summary-only` omits the per-venue document. `arb-check schema [NAME] --list` publishes the JSON Schema for the machine outputs. Multiple adapters can share an operator or liquidity source. A registered capability leaves product listing, feed readiness, taker eligibility, and wallet permissions to be checked against current evidence.
- Use `observe ASSET --seconds N` to save live NDJSON locally and return a compact receipt. It defaults to 10 seconds and caps the saved archive at 384 MiB or 250,000 records. Take the receipt's `source` file into `evidence summary` or `evidence detail`. Check `observation.capture_status` for archival integrity and `producer.status` for market coverage. For a custom raw capture, redirect `live` stdout to an NDJSON file and stderr to a separate file, then save the producer's exit code.
- In live sessions, `--preset live` selects the registered spot adapters that implement both native live books and live tapes. The set follows the installed build. The `korea` preset selects Korean spot venues in KRW and reports unsupported channels in the omissions. For a bounded comparison, prefer `--venues ID,ID`. Explicit live venue selections use native quote defaults when `--quote` is omitted. Use repeatable `--venue-quote ID=QUOTE` to override a venue’s quote and `--channels trade` for tape only. Check actual feeds, resolved products, omissions, and quotes after selection.
- For a spot snapshot, use `scan ASSET --venues ID,ID --quote QUOTE --size SIZE --tape N --json`. Omit `--quote` for multiple quotes. Look at `acquisition`, `book_quality` and `spot_comparison_coverage`. A book or tape failure leaves the corresponding part of acquisition incomplete. `listed: false` can establish absence from a complete catalog and `listed: null` means listing is unknown. Partial catalogs can contain confirmed listings.
- `premium` prices the local asset, foreign asset and domestic conversion books. It reports both directions and includes conversion legs, local cash flows and residual reference currency. Read `premium.coverage` and scenario status. Use `--local-quote` and `--reference-quote` for other currency inputs.
- `carry` reports perpetual reference data. Preserve contract ID, settlement, mark/index basis, timestamp, funding kind and period. A forecast can change before settlement. Convert a fractional funding rate explicitly when reporting percent or basis points. Keep derivative funding separate from the spot transfer metadata also named `funding`. `carry --input FILE` re-analyses a saved report offline and derives annualized funding (`annualized_fraction`) from each recorded value and interval, so a capture can be reviewed without venue access.
- `watch` takes repeated snapshots with `--cycles` and `--interval`. `stream` takes a native spot product with a duration and event limit. `quotes` compares live Kraken and Coinbase depth with bounded `--seconds` and `--events`. Check for partial quote events and read pricing coverage before using a paired observation.

Pass `--allowlist FILE` where supported. The file is a nonempty JSON array of exact adapter IDs. Explicit venues must be covered by the allowlist. For pinned instruments, use `--identity-file FILE --require-identity` with exact adapter and native market IDs and both `base_identity` and `quote_identity` values. Unfamiliar tickers require chain, contract or native issuance checks. Keep allowlists and identity files local.

## Read a capture

The original bytes are the reference for evidence locators. Keep the file stable while reading it. A locator describes a one-based line, a byte offset, a record hash and a JSON Pointer. An NDJSON record’s file line and producer `seq` can differ after a dropped record. Copy the locator from the returned row. For a JSON snapshot, the reader uses line 1 and pointers into its document. Its hash includes the complete original bytes, including the final newline.

```sh
arb-check evidence summary capture.ndjson --event book --venue coinone --max-rows 6 --max-bytes 4096
arb-check evidence detail capture.ndjson --line 1 --pointer /feeds --start 0 --max-rows 10 --max-bytes 8192
arb-check evidence stats capture.ndjson --max-bytes 8192
```

These examples assume `capture.ndjson` is a local capture and line 1 holds its start record. For a specific observation, pass the returned line, `--offset` and `--hash` together. For an exact decimal or trade ID, address that field with `--pointer`. Detail array pages use zero-based offsets and return `next_start` when more members fit in subsequent pages. `--max-rows` is a budget over the outer element and its nested array members, not a row count; a page that fits nothing reports `truncated` with a `reason` and a narrower `row_pointer` instead of `next_start`. A field or array element that exceeds the budget can require a narrower pointer.

A detail result reports each locator component separately: `line_verified` means the record was located by line number alone, `offset_verified` is the byte-offset match (null when no offset was supplied), and `hash_verified` is the hash match (null when no hash was supplied). A mismatch in a supplied offset or hash is an error, not a false flag.

`evidence stats` aggregates a capture without retaining ladders or tape: event counts, malformed and unterminated records, gross-spread and fee-adjusted quantiles, open-to-close durations, snapshot skew, trade volume and notional by side, book counts per venue, exchange-to-receive latency, still-open opportunities, crossed books, missing exchange times, and a locator for the maximum gross spread. It also reports trade VWAP, fill-size quantiles and the effective spread against the prevailing mid, top-of-book spread, microprice distance and mean imbalance, resting depth within 10, 25 and 50 bps of the mid, per-venue quality (spread, imbalance, update cadence and epoch changes), and sequence gaps, repeats, reordering or feed epoch changes across the capture stream. It scans the same bounded prefix as `summary`, so treat it as a description of that prefix rather than the whole file. A JSON snapshot is profiled as a document instead: venue, market and book counts, tape trades, spread quantiles and route rows.

`evidence book FILE (--venue ID --market NAME | --all) [--levels N]` prints the latest saved ladder for one venue and market with best bid/ask, mid, spread, level counts and cumulative depth per level, or `--all` lists one summary row per saved book. `evidence tape FILE --venue ID --market NAME [--trades N]` prints the last N prints for one market with the total `matched` count. Both read the same bounded evidence scan as the other `evidence` subcommands.

`evidence export FILE --format csv|tsv` projects the summary rows into a tidy long table (line, offset, hash, pointer, kind, field, value) for desk reports and spreadsheets. It honors `--event`, `--venue` and `--max-bytes`, ending with a truncation row when the budget is reached.

`evidence replay FILE` re-prices the latest saved book per market from a capture under new assumptions: `--size`, `--fee-bps`, `--venue-fee ID=BPS`, `--max-age-ms`, `--max-skew-ms` and `--as-of-ms`. `--sweep S1,S2,...` repeats the comparison at each size and reports the best fee-adjusted net, evaluated directions and positive counts, giving an impact curve for the saved books. Add `--route` (with optional `--budget`, `--report-quote`, `--asset`) to run the production route planner offline on the saved books, including shared-depth capacity when a budget is given; `--mixed` adds the mixed-capacity section. It uses the same pricing and planning paths as a live scan, so the returned spreads, routes and coverage counters are directly comparable. The capture time defaults to the newest book receive time; pass `--as-of-ms` to evaluate at another instant. It makes no network requests.

Review summary `archive` and `coverage` for scan boundaries, malformed or unterminated records, missing start or summary, drops and other loss indicators. `local_gap` reports explicitly marked queue loss when no footer is present. A sequence discontinuity can reflect an explicitly marked output gap. These counts overlap. `coverage.status` describes the reader’s coverage. The producer footer supplies producer status and can report a partial session with valid observations. Check `omitted_rows` and `truncated` before using absence of an example to infer absence of an event. For counts requiring records outside the reader’s scan budget, parse the file with a local script that reads through EOF and prints a compact aggregate. Keep raw book ladders and tape on disk.

For `live`, record the selected `start.feeds`, omitted venues and final `summary.feeds`. Compare `ready`, `ever_ready`, `gaps`, `epoch`, `state` and `worker_exit` before characterizing readiness. A final ready book can still be restricted. A ready tape can report zero prints. Snapshot tape events can confirm subscriptions without adding prints. Track the catalog-resolved `product`, quote and connection epoch. Start products can be syntactic candidates or pending. `side_basis` identifies whose side a trade value describes and null remains unknown. Keep Gate aggregate fills outside the individual trade count.

Within an epoch, a `book` replaces its published ladder up to `depth_limit`. An upstream gap or new epoch invalidates that feed until it supplies fresh data. A `local_gap` invalidates cached books and active spreads across the session. Its scope, missing range and count describe queue loss. A replacement book can restore the current ladder, and a pricing-bearing book or status can restore the active route view. These records leave interrupted history incomplete. For the optional `--events` limit, the acquisition budget counts processed books and individual trades together. Counters describe the consumed prefix. Read through the final complete line and keep stderr and producer exit status separately. An incomplete or unavailable live session commonly exits 1, while graceful cancellation can exit 0 with partial coverage.

## Analyse saved data offline

These commands read local documents only and never contact a venue. Write decimal values as JSON strings; integer JSON numbers are also accepted. Prices, margins and P&L use exact rational arithmetic; option Greeks use double math.

```sh
arb-check options --input chain.json --as-of 1700000000000 --scenario -500 --hedge -0.1 --json
arb-check positions --input book.json --equity 100 --venue-equity bybit=10 --stress -1000 --json
arb-check funding --input carry-report.json --json
arb-check pnl --input fills.json --method fifo --json
```

- `options --input FILE` prices an option chain: an array of contracts (or `{"contracts": [...]}`) with `contract`, `type` (call or put), `underlying`, `strike`, `mark`, `expiry_ms` and optional `size` (default 1). Each row reports the Black-Scholes implied volatility and per-unit `delta`, `gamma`, `vega` (per 1% vol) and `theta` (per day); `net` sums them size-weighted per underlying and counts unpriced contracts. `--as-of MILLIS` sets the valuation time (default now) and `--rate N` a continuously compounded annual rate. `--scenario SPOT_BPS[,VOL_BPS[,DAYS]]` reprices the chain with the underlying shifted, every implied vol scaled and the valuation rolled forward, reporting per-contract price and P&L plus the chain total. `--hedge DELTA` nets the chain delta against an existing underlying position delta and reports the buy or sell that neutralizes it; all contracts must share one underlying. The `surface` section groups priced contracts per expiry, giving the strike nearest the underlying with its averaged ATM IV, every strike's call and put IV, and the call and put strikes nearest 25 delta with the resulting skew. `payoff` evaluates the sized chain at expiry on a grid from zero to twice the underlying, with interpolated breakevens and the best and worst P&L on the grid. Each contract also reports `intrinsic`, `time_value` and `breakeven`; `--expiry TIME` (repeatable) keeps only the selected expiries and `expiries` lists the distinct expiries priced. The `parity` section pairs calls and puts at the same strike and expiry, derives each pair's implied forward (`K + (C - P) e^(rT)`) and its deviation from the mean in bps, and reports the expiry's mean forward and dispersion across strikes.
- `positions --input FILE` margins a book of perpetual positions: an array (or `{"positions": [...]}`) with `side`, `size`, `mark`, `leverage`, optional `entry` (default mark), `maintenance_margin_bps`, `venue` and `symbol`. Each position gets its notional, unrealized P&L, initial and maintenance margin, an isolated-margin liquidation price and its distance in bps, and `net_base` sums the signed size per symbol. `--equity DECIMAL` margins the whole book and adds the margin balance, ratio, available margin, buffer, a liquidatable flag and `liquidation_shock_bps`, the exact uniform mark shock that would bring margin balance to maintenance. `--venue-equity ID=AMOUNT` margins each exchange account on its own equity instead of one pool; every venue holding a position must be funded. `--stress BPS` re-runs the book at each uniform mark shock.
- `funding --input FILE` reads a saved carry report: every usable funding rate is annualized from its interval (`value * 525600 / interval_minutes`), ranked lowest to highest, and paired into a basket that goes long the lowest-paying venue and short the highest, reporting the annualized capture. Rows keep each venue's mark, mark/index basis, next settlement time and, when the report is dated, the minutes to settlement.
- `evidence walk FILE --venue ID --market NAME [--side buy|sell] [--size N] [--fee-bps B]` fills a size on the latest saved book and returns an execution receipt (per-level fills, average and worst price, slippage against the mid, fees and net cash). Omit `--venue` to rank every saved book for the market, or add `--plan` to allocate one order across them cheapest-first.
- `pnl --input FILE` settles a fill ledger: an array (or `{"fills": [...]}`) with `asset`, optional `quote`, `side`, `amount`, `price`, optional `fee`, `fee_asset` and `venue`. A `fee` is charged in the quote unless `fee_asset` names the traded asset, in which case it is valued at the fill price; any other fee asset is rejected. Entries with `kind: "funding"` and a signed `amount` adjust net P&L without touching inventory. `--method fifo|average` selects matching (default FIFO); inventory may go short and flip. Rows report realized P&L, fees, funding, net P&L, the realized max drawdown, open amount and cost, and average entry.

## API keys for network status

Some venues expose deposit/withdrawal chain status only through authenticated endpoints. Put read-only keys in `$XDG_CONFIG_HOME/arbchk/keys.json` or `~/.config/arbchk/keys.json` with mode 0600:

```json
{"bybit": {"api_key": "...", "api_secret": "..."},
 "okx": {"api_key": "...", "api_secret": "...", "passphrase": "..."}}
```

The reader refuses a file that is not owned by you or that grants any group/other access, never follows a symlink, caps it at 64 KiB, and `arb-check keys` shows only the last four characters of each key. Create keys with read-only (information) permissions, never trading or withdrawal. Delete the file when done. Missing keys leave that venue's network status unknown, which is the default.

## Read route and transfer evidence

`routes` writes a durable local archive and prints a bounded JSON result. Use the reported `archive.path` for the full snapshot, `archive.routes_path` for fixed-size route rows and `archive.missing_path` for missing evidence. Use `gaps --asset ASSET --limit N` to find missing-evidence archives from prior route runs. The reporting quote defaults to USDT. A native `--quote` filter limits asset markets to that quote. Record fee assumptions and original units.

Keep the `snapshot.json.parts` file beside `snapshot.json` when the archive includes it. A gap row's `pointer` selects a field in `archive.path` at line 1. One-based row N in `routes.ndjson` corresponds to the zero-based `/route_research/routes/(N-1)` pointer in the snapshot.

- Native execution rows use distinct usable liquidity sources, the same base size and native quote-denominated costs and proceeds. The native common-quote valuation needs compatible settlement. Same-ticker identity can be provisional.
- `reporting.gross` and `reporting.fee_adjusted` price in the reporting currency using available conversion books, quote direction, fees, timestamps, venue and native market IDs. Read each section’s status and reason. Unknown fees, stale or thin books, reporting-currency substitution and unverified conversions can invalidate a calculation.
- `rebalance` checks a base asset withdrawal/deposit and a separate return-currency withdrawal/deposit. Read the relevant observations for both sides of each identified chain, as well as token variant, source time, known fees, minimums and memo requirements. Public venue metadata has a different scope from account eligibility and settlement timing. Two USD books produce native USD cash flows. A transferable USDT return requires a real conversion on the appropriate venue and evidence for each transfer leg.
- A priced whole cycle still assumes displayed liquidity, pre-positioned balances, account permissions and a usable return path under actual execution conditions. A reported fee-adjusted trading edge and an unavailable rebalance valuation can occur on the same route.

For a direct transfer question, assess both directions independently. Match exact network and asset identity, then inspect withdrawal at the origin and deposit at the destination. An explicit disabled leg blocks that direction. Public support requires two explicit compatible legs. Service health, an asset-level flag or a supported-network list leaves a chain-specific permission unknown. Account controls can still prevent a transfer.

## Read a capacity receipt

`env ARBCHK_MARKET_DATA=1 arb-check routes BTC --budget 1000 --report-quote USDT --venues gate,kucoin,okx --fee-bps 10` models pre-funded capacity based on a fee-inclusive buy budget. The independent fixed-size routes and their rebalance checks use `--size` as the base quantity.

- `primary_capacity` points to `mixed_capacity` for joint native and FX estimates. Read the direct and standalone FX results as alternative uses of the same depth.
- In `capacity`, read `allocation_at_target` for the direct attempt to spend the budget and `allocation` for the conservative split that stops at nonpositive marginal P&L after fees. Both come from the same snapshot and report `optimality` as `feasible_plan_only`. Each consumes shared depth once and assigns each physical venue or shared liquidity source only one role, preventing offsetting trades from inflating capacity. Read status, filled base, buy debit, sell proceeds, net and unused budget. Check `routes` and `book_quality` for eligibility and gaps.
- `cross_quote_capacity.directions` prices a matched slice up to the target for each direction that needs FX. The buy debit includes the applicable asset and FX fees. Inspect each row’s status, reason and `target_reached`. Report these directions individually because their asset and FX legs can draw on the same books. The pooled allocations use only markets that settle directly in the reporting quote.
- A null valuation means unknown. If `capacity.coverage.routes_evaluated` is zero, the direct economics are unresolved. When eligible, fee-priced depth yields a zero positive-marginal fill, report zero alongside the observed coverage. Capacity reflects displayed liquidity and assumes balances at both ends. Closed-cycle P&L at the capacity-sized amounts requires rebalance evidence for those amounts.

Read the full details from `archive.path`, line 1. Follow the receipt’s `evidence` and array evidence pointers. The direct object is at `/route_research/capacity`, with `allocation`, `allocation_at_target` and `routes` beneath it. Individual FX estimates are under `/route_research/cross_quote_capacity/directions`. Page the arrays and retain full decimal strings in evidence.

## Read a budget decision

Use `env ARBCHK_MARKET_DATA=1 arb-check routes BTC --venues gate,okx --budget 1000 --report-quote USDT --fee-bps 10 --decision`. `target` and `profitable_marginal` give alternative modeled allocations with buy debit, filled base, net `sell_proceeds_quote`, unused budget and trading P&L. `books` counts considered entries and the usable subset for Korean asset, overseas asset and FX books. Follow `locators.coverage` for acquisition gaps and exclusions. The archive also has direct-only and fixed base-size estimates.

For inventory return, use `rebalance.filled_base`, `all_in_buy_debit_quote`, `unused_budget_quote` and `profit_quote` from the return plan itself. The size can differ from `target.filled_base`. Check public support, opening inventory, account status and their clocks. With no priced plan, `blocker` has kind `market` (a book was left out, with its `venue`, `market_id` and `reason`) or `pricing` (routes between usable books were excluded; `clock_skew` adds `observed_skew_ms` and `max_skew_ms`). `books.assumed_taker_books` counts usable books with an unconfirmed taker permission. Use `blocker` and the search-limit flags when evidence is incomplete. A supported cycle can have positive, zero or negative P&L.

Use `evidence decision FILE` offline with `archive.path` from `routes`. It accepts archived budget snapshots with joint capacity evidence from 1.6.0 or later. Keep `snapshot.json.parts` beside the snapshot when present. The result identifies `archived_snapshot`, keeps the original `as_of_ms` and evaluates freshness at read time. A replay can show historical priced values after they expire. Use `archive.line`, `archive.offset`, `archive.hash` and a pointer from `locators` or the selected blocker with `evidence detail` for the original value. The default output limit is 8,192 bytes. Use `--max-bytes N` for limits from 1,024 to 32,768 bytes.

## Screen a spot watchlist

```sh
env ARBCHK_MARKET_DATA=1 arb-check screen BTC,ETH,SOL --venues binance,okx,bybit --budget 1000 --report-quote USDT --fee-bps 10
```

`screen` accepts one to eight distinct comma-separated spot assets. It requires at least two spot venues and a positive budget in a reporting currency distinct from the assets. It snapshots the assets in sequence. Each row represents a separate use of `budget_per_asset` and has its own observation clock. Never sum deployment or P&L across assets. `routes` and `screen` default to Binance, OKX, Bybit, Kraken, Coinbase and Bitstamp without an explicit venue scope. Use the same acquisition, fee, identity and account options as `routes`. Use `--korea-overseas` when the requested scope is across those two groups.

- `--sort trade` ranks fresh modeled budget-target P&L after fees, including priced partial fills. The target plan prioritizes spend before profit. Read `deployed_quote`, `profit_quote`, `status` and `as_of_ms` together. For a budget ceiling, use `--sort depth` (TUI `d`) to rank positive-marginal allocations after trading fees. The `alternative` object then shows the target scenario. In trade or cycle mode it shows profitable depth. Check `trade_basis` and `alternative_basis`. Search limits can hide better plans. Use `--sort cycle` to rank independently fresh inventory returns. A cycle can have a different allocation and size. Read its own `cycle_deployed_quote`, `cycle_profit_quote`, `cycle_status` and `cycle_reason`. Public or desk support describes modeled closure. Confirm actual trading and settlement with fills and account records.
- `--positive-only` keeps current positive values in the selected sort. `--full-only` requires a full target fill and applies to trade sort. `--limit N` caps returned rows from 1 to 8 after all requested assets are considered. Compare `requested`, `with_books`, `archived` and `current_priced` for coverage. Use `limited`, `matched`, `returned` and row reasons to qualify the results. Missing or stale coverage leaves a current valuation unresolved.
- For the chosen row, pass its `snapshot_path` to `evidence decision FILE`. Read the target and return plans, fee provenance, expiry, coverage and the exact locators for material claims. An unavailable archive leaves that row without a replayable locator.

## Price Korea–overseas capacity

```sh
env ARBCHK_MARKET_DATA=1 arb-check routes BTC --venues coinone,gate --korea-overseas --budget 1000 --report-quote USDT --fee-bps 10
```

`--korea-overseas` requires a budget for `routes` and pairs one venue from each group per direction. With no `--quote`, Korean spot books default to native KRW and overseas books default to the reporting quote. Use repeatable `--venue-quote ID=QUOTE` for exact native overrides on selected venues. `--report-quote USDT` sets the budget and valuation unit, with directional same-venue FX for each applicable asset leg. Confirm market selection and eligibility in `/route_venue_quotes` and `/route_research/mixed_capacity/coverage`. Read exclusions for restricted markets, missing fees, thin FX or asset depth and stale or skewed observations.

The default regional snapshot requests Upbit, Bithumb, Coinone, Digital X and GOPAX alongside Binance, Bitget, Gate and KuCoin. For a different desk scope, supply the exact adapter IDs through `--venues` or a local `--allowlist` and verify both groups are represented.

The regional receipt gives the joint capacity preview. For the fixed-size rows and the direct and single-direction estimates, use `other_models_evidence` and follow the corresponding `evidence` pointers into the full archive.

- Follow `/route_research/mixed_capacity/allocation_at_target` for the budget deployment plan and `/route_research/mixed_capacity/allocation` for the positive-marginal plan. These are alternative feasible plans. Each shares remaining asset and FX depth across its tranches. Read `routes`, `book_uses` and `coverage.search_limits` before interpreting the total or the scope. Report `buy_debit_quote`, `unused_budget_quote`, `filled_base`, `sell_proceeds_quote` and `net_profit_quote` at supported precision. `no_positive_fill_found` describes this bounded search where the target plan priced a fill.
- In each plan’s `closure`, inspect `base_transfers`, `return_transfers`, `replacement_orders` and `reasons`. A `priced` status gives a public cost model at the allocated quantities. It models one transfer per asset and venue direction and one replacement asset order per buy venue when needed. Check `inventory_restored`, `fits_buy_budget`, `valid_until_ms` and `valuation.profit`. `evaluates_full_target` marks a buy debit equal to the target. `covers_full_target` also requires public closure within the target and modeled inventory restoration. `--size` supplies a different fixed base quantity for legacy route rows.
- `desk_supported` combines public pricing, modeled inventory restoration within budget and matched `opening_inventory` and `account` evidence. An executed cycle needs order fills, fees, settled debits and credits, and balance reconciliation. Report realized P&L using those records.

Use `/route_research/mixed_capacity/rebalance_candidate` to inspect a candidate that includes fee replacement inside the buy budget. Compare `buy_debit_quote` with `all_in_buy_debit_quote` and check `unused_budget_quote`, after-return `profit`, `uses_full_cycle_budget` and `allocation.closure`. The search excludes candidates with a recorded desk block and can try a smaller allocation for fees or size limits. Read `resize_reason` for any resized result. A `public_supported` candidate keeps its separate opening inventory and account verdicts. `none_found` and `unavailable` are limited to the available wallet observations and bounded search. Read `search` for actual coverage.

### Check regional FX and wallet observations

- Use `acquisition.regional_fx` in a regional receipt for the FX capture status, first-wave and final clock-compatible pair counts, and per-market stream preview. A fresh FX update can enable one peer recapture during a bounded snapshot. Drill down through the stream and book locators. Compare `exchange_time_ms` and `received_at_ms` with the snapshot evaluation time and the eligible book windows in `/route_research/mixed_capacity/coverage/books`. `source_transport` and `wave` identify the selected capture. Read the pricing result and its exclusions separately from the acquisition counts.
- Coinone's official currency API reports asset-level deposit and withdrawal status, fees, withdrawal minimum and precision. Read the Coinone venue's `funding_by_asset` in the archive. An empty `networks` list leaves the chain and transfer price unknown, even when asset-level directions are enabled.
- Use `coinone_public_transfers` for evaluated Coinone allocation legs when present. Read `chain_direction_evidence`, `token_identity_evidence`, `status` and `reasons`. Earlier archives with `coinone_wallet` and `network_observation` retain the source clocks and terms recorded at capture. Account permissions, including the Travel Rule, need separate evidence.

### Check local account evidence

Pass `--account-limits FILE` with a budget. The command reads the file locally and uses public exchange data to evaluate hypothetical orders and transfers. These checks are read-only. Supply checked eligibility flags, limits and starting balances without credentials, account IDs, deposit addresses or memo and tag values. Copy the canonical chain and identity from the selected leg. This synthetic fixture illustrates one direction for an evaluation clock of `1700000000000`.

```json
{
  "observed_at_ms": 1700000000000,
  "expires_at_ms": 1700003600000,
  "trading_balances": {"gate": {"USDT": "90000"}, "bithumb": {"BTC": "0.25"}},
  "routes": [{
    "withdraw_venue": "gate", "deposit_venue": "bithumb", "asset": "BTC",
    "chain_id": "bitcoin", "asset_identity": "bitcoin/native:BTC",
    "account_eligible": true, "counterparty_eligible": true,
    "address_eligible": true, "travel_rule_eligible": true, "per_transfer_max": "0.2"
  }],
  "outbound": [{
    "venue": "gate", "daily_remaining": "24000",
    "assets": {"BTC": {"spendable": "0.3", "quota_units_per_asset": "120000"}}
  }]
}
```

Use both arrays and a current Unix-millisecond validity window no longer than 24 hours. Record every selected transfer direction and one outbound row per sending venue. `address_eligible` covers the approved address, its format and any required memo or tag. `travel_rule_eligible` covers an affirmative check or confirmed non-applicability. `per_transfer_max` and `spendable` are in the withdrawn asset, with the debit including fees. `quota_units_per_asset` converts one native asset unit into the unit of that venue’s shared `daily_remaining`. Keep the expiry within the earliest underlying validity or daily reset. The CLI rejects expired and future-dated files.

The optional `trading_balances` map gives spendable spot inventory by venue and asset. `closure.opening_inventory` checks reporting currency at each buy venue, including modeled fee replacement, and base inventory at each sell venue. Seller-side FX uses the sale proceeds. `closure.account` checks transfers and withdrawal limits. Read `matched`, `unknown` or `blocked` with the accompanying reasons. Missing or null values leave the affected check unknown. An explicit denial or a debit exceeding a recorded limit can block it.

## Resolve fee assumptions

The optional `$XDG_CONFIG_HOME/arbchk/fees.json` or `~/.config/arbchk/fees.json` contains `default_fee_bps` and a `venue_fee_bps` object keyed by adapter ID. An absolute `XDG_CONFIG_HOME` selects the first path. The CLI creates no default file. `--fee-profile FILE` selects an explicit profile. For each venue, the first applicable input is repeatable `--venue-fee ID=BPS`, `--fee-bps BPS`, the profile’s adapter rate, then its default. If none applies, net is unknown for a direction that needs that fee. The top-level `/fee_provenance` records `profile_path`, `default_source` and `venue_sources` in the route snapshot.

A `venue_fee_bps` entry may be a bare rate or an object with `taker_bps`, `maker_bps`, `fee_currency` (`base` or `quote`) and `groups`. A group is a named class of trading pairs (exchanges price pairs in classes such as KuCoin Spot A/B/C or OKX Group 1/2/3), recorded as `"groups": {"A": {"taker_bps": "10", "maker_bps": "10"}, "B": {"taker_bps": "20"}}` and selected with repeatable `--fee-group ID=GROUP`. A selected group overrides that venue's profile base rate but never a CLI `--venue-fee`. Maker rates may be negative rebates and apply with `--maker`; taker rates must be nonnegative and below 10000 bps.

The binary ships base-tier spot defaults only for venues whose own fee page was checked; `/fee_provenance.default_sources` lists the exact venues with each source URL and check date. They are the lowest-priority source: CLI and profile inputs always win, and venues without a verified default keep an unknown fee, so net stays unknown rather than guessed. Tiers are account-specific and change, so treat a default as a starting point, not your rate.

## Dashboard

Open `env ARBCHK_MARKET_DATA=1 arb-check tui BTC --venues kraken,coinbase` in a terminal for the human view. The venue table measures each bid and ask in bps against the best among the venues quoting in the same currency (`best`, or `only` for a venue with no peer), and `Top of book` is the gap between the two best before fees and size; the rows beneath it are priced at the chosen size. Each route has one such row: `OPEN` with how long it has been open, or `CLOSED` with when it last closed, how long that lasted and, as `3x`, how many of the recent closes were its own; gross and net are rounded to cents there, and `v` lists every interval with its exact amounts. The spread in the order book's heading belongs to the focused venue. Press Tab or `j`/`k` to move focus (Home and End for the first and last venue, or click one), `[` or `]` or Page Up and Page Down for deeper levels, `,` or `.` to page prints, `v` for detail, `o` for omissions, `h` for every key and how to read the table, and `q` to exit. The wheel turns the list or panel under the pointer; `m` or `--no-mouse` leaves the mouse to the terminal. Use the saved machine-readable records for reproducible agent evidence.

To set a cash target, press `w` and choose Size, then select Route target in the reporting currency. To limit the plan to Korean and overseas pairs, select Capacity scope and press Enter to toggle it. Ctrl+U clears the target and Ctrl+S applies and saves the workspace. Press `r`, then `b` for capacity. Page with `[` and `]`. Check the snapshot expiry label before using the estimate.

Press `s` for the screener. It uses the workspace watchlist, venue selection and reporting-currency budget. Press `R` to refresh, `p` to toggle positive results, `f` to filter for a full trade target, and `c` to switch between trading and cycle P&L. Press `[` or `]` to change the watchlist batch. Enter opens the selected row’s captured decision. Esc returns to the screener from that decision. Press `w` for workspace settings. Previously saved venue choices carry forward.

External chat is unavailable in the public build. Keep workspace configuration and captures local. Use synthetic fixtures for examples and external evaluations.
