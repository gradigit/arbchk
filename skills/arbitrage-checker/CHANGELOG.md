# Changelog

## [Unreleased]

### Added

- `options --input FILE` prices a saved option chain (Black-Scholes implied vol, delta, gamma, vega, theta, size-weighted net Greeks, per-expiry surface with ATM IV, expiry payoff with breakevens, and spot/vol/decay P&L scenarios) with `--hedge DELTA` for the neutralizing trade.
- `positions --input FILE` margins a book of perpetual positions: cross-margin summary, `liquidation_shock_bps`, per-venue margin accounts (`--venue-equity`), stress scenarios (`--stress`) and signed base exposure per symbol.
- `funding --input FILE` annualizes and ranks the funding rates in a saved carry report, pairs the basket and reports the capture, marks and settlement countdown.
- `pnl --input FILE` settles a fill ledger FIFO or at average cost, with quote- or base-asset fees, funding entries and realized max drawdown.
- `evidence stats FILE` aggregates a capture into spread and fee-adjusted quantiles, durations, trade volume, book counts and latency, and now also reports trade VWAP, fill-size quantiles and effective spread, top-of-book spread, microprice distance and imbalance, and resting depth within 10, 25 and 50 bps, with a locator for the largest gross spread.
- `evidence replay FILE` re-prices saved books under new size, fee, age or skew assumptions using the live pricing path.
- `evidence detail` reports `offset_verified` and `hash_verified` alongside `line_verified`.
- `coverage --summary-only`, `venues --limit N`, `gaps --json`, `help`, and consistent unknown-command diagnostics.
- `evidence export FILE --format csv|tsv` projects summary rows as a tidy table for desk reports.
- `carry --input FILE` re-analyses a saved carry report offline and annualizes each recorded funding rate from its interval.

### Changed

- Documented the nested-member meaning of `--max-rows` and the 0/1/2 exit-status contract.

## [1.10.2] - 2026-12-07

### Fixed

- Kept 1.10.1 as the minimum CLI version; the documented commands are unchanged, and the skill is tested with 1.10.2.

## [1.10.1] - 2026-12-07

### Added

- Portable public acquisition and evidence replay instructions with explicit venue scope and per-command network opt-in.
- Local data boundaries and synthetic evaluation cases for provider sharing, untrusted inputs, and adapter capability checks.

### Changed

- The live preset follows registered spot adapters with both live book and tape support.
- The coverage command reports implemented adapter capabilities. Listing, pricing, and permissions are checked using market evidence.

### Removed

- Guidance for the historical ranking presets, aggregated listing discovery, and external terminal chat.

## [1.10.0] - 2026-12-06

### Added

- Global spot watchlist screening with budget-target, profitable-depth and inventory-return rankings, bounded results and replayable snapshots per asset.
- Terminal screener navigation and offline evaluation scenarios for ranking, filters, coverage and evidence replay.

### Changed

- Unscoped `routes` and `screen` use Binance, OKX, Bybit, Kraken, Coinbase and Bitstamp. Regional scope is available explicitly.
- Explicit venue selections in `live`, `observe` and `tui` use native quote defaults when `--quote` is omitted.

## [1.8.0] - 2026-12-06

### Added

- Compact budget decisions for captured and archived route snapshots with freshness, P&L, and evidence locators.
- The trader decision in terminal capacity.
- Offline evaluation cases for historical decisions and closure scope.

## [1.7.0] - 2026-12-06

### Added

- Regional FX snapshots can use native WebSocket books and recapture peer books when a fresh update can improve synchronization.
- Coinone public wallet observations for native Bitcoin and USDT on Tron, with source clocks and scoped transfer evidence.
- Receipt drilldown and offline evaluation scenarios for fresh, stale, missing and partial evidence.

## [1.6.0] - 2026-12-06

### Added

- Korea–overseas capacity with native quote overrides and shared asset and FX depth.
- Budget deployment and positive-marginal plans with public closure checks at each plan’s allocated size.
- A bounded rebalance candidate that includes modeled replacement costs within the buy budget.
- Local evidence for opening trading balances and transfer limits, with evaluation cases for unresolved eligibility, scoped depth and closure qualification.

## [1.5.0] - 2026-12-06

### Added

- Quote-budget route capacity with a direct shared-depth target allocation, a conservative positive-marginal split and standalone FX directions.
- Local taker fee profile configuration and recorded fee provenance.
- Terminal route-target controls, capacity drilldown and evaluation scenarios for missing fees, shared depth and separate FX estimates.

## [1.4.0] - 2026-12-06

### Added

- Offline evidence summaries with output budgets and record-level detail lookups.
- Bounded live acquisition with a saved archive and a compact `observe` receipt.
- Research guidance for native execution, cross-quote reporting and inventory rebalance evidence.
- Offline agent evaluation scenarios for dense captures, queue loss and separated valuation.

### Changed

- The core skill starts with a capture-and-query workflow. Command and field details live in the accompanying reference.

## [1.3.0] - 2026-12-06

### Added

- Human dashboard navigation and interpretation of the focused spread, visual depth, and cross-venue results.
- Guidance for using NDJSON as agent evidence.

## [1.2.0] - 2026-12-05

### Added

- Live coverage for additional spot venues, with KRW and native-quote presets, per-venue quote overrides and explicit omissions.
- Guidance for catalog-resolved symbols, venue-specific depth and trade semantics, aggregate tape events and shared liquidity.
- Evaluation scenarios for venue preset coverage and event-level evidence.
- Interactive paging through full published depth, retained individual prints and skipped venues.

### Changed

- The mixed USD/KRW example now requests the Upbit book and tape as well as the two USD books and tapes. `--upbit-quote` remains accepted.

## [1.1.0] - 2026-12-05

### Added

- Bounded `live` observations, feed gap recovery, coverage and opportunity accounting.
- Interactive terminal usage and version checks for side-by-side installations.

### Changed

- Desk and structured answers now retain the executed command and record-level evidence for material claims.
