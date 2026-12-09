# arb-check

**How much can you actually buy, sell and rebalance across venues?** This read-only C++20 toolkit compares spot books at a chosen size. The terminal is for exploring markets. The CLI produces bounded JSON summaries and replayable evidence for scripts and agents.

A positive spread can disappear after depth, taker fees or quote conversion. A profitable trade can still leave inventory on the wrong exchange. The screener keeps target-size P&L, profitable depth and the cost of returning inventory separate. It cannot place an order or move funds.

## Build and try it offline

From the checkout root on macOS, install Xcode or its command line tools and Homebrew. Run in fish.

```fish
brew install cmake gmp
if test -d /Applications/Xcode.app/Contents/Developer
    set -lx DEVELOPER_DIR /Applications/Xcode.app/Contents/Developer
    set -lx SDKROOT (xcrun --sdk macosx --show-sdk-path)
    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_SYSROOT="$SDKROOT"
else
    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
end
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
```

On Ubuntu 24.04 install the compiler, Python test runner and development libraries first.

```sh
sudo apt-get update
sudo apt-get install -y build-essential cmake python3 patch libcurl4-openssl-dev libgmp-dev libssl-dev openssl zlib1g-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
```

CMake downloads pinned dependencies at configuration time. The tests use local fixtures and loopback connections. Inspect the inventory or replay a synthetic order book without connecting to an exchange.

```sh
./build/arb-check coverage --json
./build/arb-check venues --preset live --json
./build/arb-check venues --preset ranked --json
./build/arb-check venues --preset korea --json
./build/arb-check evidence summary examples/synthetic.json
./build/arb-check evidence detail examples/synthetic.json --line 1 --pointer /venues/0/markets/0/book/asks
```

The example shows why size matters. Buying the first unit at 100 and selling it at 101 yields 1 USD before fees. The next unit costs 102 and sells for 98. At two units the same route loses 3 USD before fees. Coverage describes implemented adapter functions. It makes no claim about availability, current listings, permissions or account access.

## Work with your own market data

Network commands are disabled by default. Check the [data-use guidance](docs/data-use.md) and each venue's terms for your jurisdiction, purpose and intended outputs. Use the environment setting only for an authorized invocation. The examples use a hypothetical 10 bps taker fee per leg. Set actual rates before relying on any estimate.

```sh
env ARBCHK_MARKET_DATA=1 ./build/arb-check tui BTC --venues kraken,coinbase --quote USD
env ARBCHK_MARKET_DATA=1 ./build/arb-check live ETH --venues kraken,coinbase --quote USD --seconds 10
env ARBCHK_MARKET_DATA=1 ./build/arb-check screen BTC,ETH --venues kraken,coinbase --report-quote USD --budget 1000 --fee-bps 10 --limit 2
```

| In the terminal | Key |
| --- | --- |
| Search symbols and change focus | **/** and **j/k** |
| Edit and save venue, watchlist, size and fee settings | **w**, then **Ctrl+S** |
| Compare the watchlist and inspect a decision | **s**, then **Enter** |
| Filter positive or full-size results | **p** or **f** in the screener |
| Inspect routes and capacity | **r**, then **b** |
| Leave a panel or quit | **Esc** or **q** |

For an initial screen, compare the trade and return-cycle results at the same budget. Check the evidence timestamps, depth consumed, FX direction, fee assumptions, native token identity, compatible transfer networks and account limits. A missing input remains unknown. Modelled cash flows assume pre-positioned inventory and may change before any trade or settlement. Each asset uses a separate hypothetical budget. Do not add those rows together.

## Browse more venues

The native CLI has `ranked`, `korea`, and `japan` presets. The ranked preset selects native adapters for the union of CoinMarketCap's top ten spot and top ten derivatives operators as reviewed on December 5, 2026. The native Korea preset selects Upbit, Bithumb, Coinone, Korbit (now Digital X), and GOPAX. The native Japan preset selects bitFlyer, Bitbank, Coincheck, GMO Coin, OKJ, and Zaif. Use `coverage --json` to inspect which feeds are implemented in the native build. [CoinMarketCap spot](https://coinmarketcap.com/rankings/exchanges/) · [CoinMarketCap derivatives](https://coinmarketcap.com/rankings/exchanges/derivatives/)

The optional Python compatibility scanner has a broader catalog of 95 configured venue IDs, including selected order-book DEXs and feeds that can be partially available or unreachable. It uses public REST snapshots and offers a discovery-only scan. [Compatibility scanner coverage and commands](docs/venue-coverage.md)

## For automation

Use [the CLI skill](skills/arbitrage-checker/SKILL.md) for bounded observations and replay. Use [the independent research skill](skills/public-market-research/SKILL.md) to check sources without installing this tool. The [agent guide](docs/agent-research.md) explains how to keep raw records local and request only the fields needed. This build disables external terminal chat.

Evidence lookups validate an oversized archive's companion index against the snapshot. The locator checksum detects accidental mismatch and does not authenticate the producer. An indexed record has a nesting limit of 128 levels, with a separate 64-level limit for individual parsed projections. Trust the origin of files before relying on their contents.

## Distribution

The [Apache License 2.0](LICENSE) applies to first-party work. See [NOTICE](NOTICE), [third-party terms](third_party/NOTICES.txt), [security reporting](SECURITY.md) and [contribution guidelines](CONTRIBUTING.md). No license to market data or exchange trademarks is granted. This project provides research tools and makes no promise of execution, settlement or returns.
