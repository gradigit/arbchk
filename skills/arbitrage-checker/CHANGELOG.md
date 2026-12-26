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
- `arb-check COMMAND --help` (also `help COMMAND`, and `--help` anywhere on the line) prints one command: options with defaults, output and examples. `help --all` prints every command and `help --json` the commands, options and error codes as data.
- Failures carry a stable code and, where one is known, a hint (a misspelt option, command or venue is answered with the nearest name). A command that prints JSON reports its failure as `{"error":{"code","message","hint","command","help"}}` on stderr; MCP tools report the same object.
- `--fee-group ID=GROUP` on `scan`, `routes`, `screen`, `premium`, `watch`, `quotes`, `live`, `observe` and `tui`, as the help had said. Only `fees` accepted it before.
- `quotes`, `live`, `observe` and `stream` accept `--json` and ignore it, since JSON is all they print.
- `tui` takes the mouse: a click focuses the venue under it, and the wheel turns the venue list, the book or the tape it is over. `m` gives the mouse back to the terminal (as does holding Shift while selecting), `--no-mouse` starts that way, and the workspace editor and the chat never take it.
- In `tui`, a venue's name is a link to its API documentation and the path of a saved route snapshot a link to the file (OSC 8), in colour and in a terminal that follows links.
- `tui` keys: `h` (and `?` where there is no chat) opens a help screen with every key and how to read the venue table; Home and End focus the first and last venue; Page Up and Page Down turn the page of the book or of the routes.

### Changed

- A spot market whose venue publishes neither order permissions nor a restriction (Upbit, Bithumb, GOPAX, Digital X) is priced, with `taker_basis: "assumed"` on its legs and book rows. It was left out as `restricted`, so no route with one of these venues could be priced. A published restriction still leaves a market out, and `--require-confirmed-taker` (`require_confirmed_taker` in MCP) restores the old rule.
- Documented the nested-member meaning of `--max-rows` and the 0/1/2 exit-status contract.
- `arb-check --help` is now a one-page index (about 3 kB, down from 8 kB); the option lists moved to each command's own help.
- `fee_provenance` and `venue_fee_bps` in `scan`, `routes`, `premium`, `quotes`, `live` and `observe` output list the venues the command asked, no longer every adapter that has a default fee (about 6 kB less per result).
- A value that is not a decimal is reported with its option: `--size expects a decimal number, got abc`. An evidence subcommand reports `unexpected option: --name`, with the colon the other commands use.
- The MCP `schema` tool lists the schema names when called without one, as its description says. It printed the `venues` schema.
- The first screen of `tui` compares the venues. Each venue's bid and ask is followed by its distance in bps from the best bid and the best ask among the venues that quote in the same currency (`best` marks those, `only` a venue with no peer), a `Top of book` line per currency gives the gap between the two best before fees and size, and the priced opportunities sit above the focused venue's book and trades. Wider screens add each venue's own spread and a band that places every bid-to-ask interval on one scale. Venues of one quote currency are listed together. The four tiles for the focused venue are gone; its spread and last trade moved to the headings of its book and tape.
- Prices on that screen are grouped in threes where the column has room. A price that does not fit as the venue spelled it is shown without the zeros that end its fraction before it is shown as `[wide]`.
- The opportunities on the first screen of `tui` take one line a route, where a route that opened and closed eight times took eight: `OPEN` with how long it has been open, or `CLOSED` with when it last closed, how long that lasted and how many of the recent closes were its own (`8x`). Gross and net are rounded to cents and line up at the point; they were printed with up to nineteen digits. The detail view (`v`) lists every interval and now shows amounts of up to 28 characters in full where the screen has room.
- In `tui`, slippage and profit in basis points are rounded to two places in a route's detail rows, as they already were in its summary. The amounts beside them and the fee rates stay exact; the JSON still carries every digit.
- The detail view of `tui` (`v`), the list of skipped venues (`o`) and the screen it falls back to in a small terminal keep a market name or a venue's message that is not ASCII (Korean, Chinese) on a UTF-8 terminal, with the columns beside it in place. They were shown as one `?` a byte.

### Fixed

- A budget decision with no priced plan reported `blocker: null`. It now names the market that was left out or the reason routes were excluded, with the observed and allowed skew for a clock gap.
- A crash no longer leaves the terminal in `tui`'s hands. On a fault, an abort or an exception that nothing catches (on any thread), the alternate screen is left, the cursor shown, the keyboard mode popped, mouse reporting and bracketed paste switched off and the line discipline put back before the process dies with the signal it would have died with.
- The executable asks the machine it runs on for the C library and for nothing else. It still loaded `libzstd.so.1`: OpenSSL's zstd dependency was linked from the shared library although the archive was named. A test now reads the dependencies of the built program.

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
