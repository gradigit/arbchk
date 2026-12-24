# arb-check

**How much can you actually buy, sell and rebalance across venues?** This read-only C++26 toolkit compares spot books at a chosen size. The terminal is for exploring markets. The CLI produces bounded JSON summaries and replayable evidence for scripts and agents.

A positive spread can disappear after depth, taker fees or quote conversion. A profitable trade can still leave inventory on the wrong exchange. The screener keeps target-size P&L, profitable depth and the cost of returning inventory separate. It cannot place an order or move funds.

## Build and try it offline

The tool is built as C++26 with compile-time reflection enabled, which only GCC 16 ships today. The build therefore runs inside a pinned container (`toolchain/Dockerfile`: GCC 16.2, CMake 4.5, Ninja and mold, each fixed by digest or SHA-256). You need Docker and nothing else. `toolchain/run` builds the image on first use and runs any command in it as your own user, with the checkout mounted in place.

```sh
toolchain/run cmake --preset release
toolchain/run cmake --build --preset release
toolchain/run --offline ctest --preset release
```

`--offline` removes the network from the container, which is how the test suite is meant to run. Add `--io-uring` to also run the suites for `arb-check serve` and the io_uring half of the WebSocket client's: Docker's default system-call filter refuses io_uring, the flag lifts that filter for the one container, and without it the first two are reported as skipped and the client is tested on epoll alone. The `tsan` preset needs the flag for another reason: under that filter ThreadSanitizer cannot turn address randomization off, and its tests exit at once. The `debug`, `asan` and `tsan` presets build into `build/<preset>` the same way. The result, `build/release/arb-check`, is one file that runs directly on the host: libcurl, OpenSSL, zlib and the C++ runtime are linked in, so it needs only the C library (glibc 2.38 or newer). TLS certificates come from the system bundle; set `SSL_CERT_FILE` to use another. The command examples below write `./build/arb-check` for brevity.

CMake downloads pinned dependencies at configuration time. The tests use local fixtures and loopback connections. Inspect the inventory or replay a synthetic order book without connecting to an exchange.

```sh
./build/arb-check coverage --json
./build/arb-check venues --preset live --json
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
| Edit and save venue, watchlist, size, fee settings and read-only API keys | **w**, then **Ctrl+S** |
| Compare the watchlist and inspect a decision | **s**, then **Enter** |
| Filter positive or full-size results | **p** or **f** in the screener |
| Inspect routes and capacity | **r**, then **b** |
| Focus a venue, or page the book or tape under the pointer | click, wheel (**m** gives the mouse back to the terminal) |
| Read every key, and how to read the venue table | **h** |
| Leave a panel or quit | **Esc** or **q** |

The terminal asks for things a recent emulator provides and an older one ignores. Each frame is sent as one synchronized update, so it appears whole however its writes are split. The Kitty keyboard protocol's first level makes **Esc** arrive as a complete sequence, so it acts at once instead of after the 40 ms a lone escape byte must wait; the control keys then arrive as sequences too and keep their meaning, **Ctrl+C** and **Ctrl+Z** included. It also takes button presses and the wheel (SGR mouse reports) and marks venue names and saved snapshot paths as links (OSC 8). Whatever it switched on is switched off when it leaves, and that includes leaving by a crash: a fault, an abort or an uncaught exception puts the screen, the cursor, the mouse and the line discipline back before the process dies.

For an initial screen, compare the trade and return-cycle results at the same budget. Check the evidence timestamps, depth consumed, FX direction, fee assumptions, native token identity, compatible transfer networks and account limits. A missing input remains unknown. Modelled cash flows assume pre-positioned inventory and may change before any trade or settlement. Each asset uses a separate hypothetical budget. Do not add those rows together.

`evidence stats FILE` aggregates a capture into spread and fee-adjusted quantiles, open-to-close durations, trade volume by side, per-venue book counts and exchange-to-receive latency, with a locator for the largest gross spread. `evidence replay FILE` re-prices the saved books under new size, fee, age or skew assumptions, and `--route` runs the route planner and capacity offline on them. Commands exit 0 on success, 1 when no listing was established or an evidence read failed, and 2 for a usage error or a refused network command. A failure is one line on standard error: a sentence with a hint (``unexpected option: --sizee. Did you mean --size? See `arb-check scan --help`.``), or, from a command that prints JSON, `{"error":{"code","message","hint","command","help"}}` with a code that stays the same between versions. `arb-check --help` is a one-page index, `arb-check COMMAND --help` describes one command in full, and `arb-check help --json` gives the commands, their options and the error codes as data.

## For automation

`arb-check mcp` serves the read-only commands as [Model Context Protocol](https://modelcontextprotocol.io) tools on standard input and output, so an agent calls `scan`, `routes` or `evidence_walk` with typed arguments and gets structured JSON back from one long-lived process. It speaks the handshake revisions (2025-03-26 to 2025-11-25) and the stateless 2026-07-28 revision. A client entry looks like this; leave `env` out to keep the server offline:

```json
{"mcpServers": {"arbchk": {"command": "/path/to/arb-check", "args": ["mcp"], "env": {"ARBCHK_MARKET_DATA": "1"}}}}
```

`scan` through that server, or `arb-check scan ASSET --brief` on the command line, answers with a bounded summary of a few kilobytes (each market's best bid and ask, the positive spreads, any issues) and saves the full capture locally; `evidence detail` reads any part of the capture by the pointers the summary carries. The summary's JSON and its JSON Schema (`arb-check schema scan-brief`, also the tool's `outputSchema`) are both generated from one set of C++ structs by C++26 reflection, so they cannot drift apart. The server keeps what stays true between calls: connections stay open, a venue's listing is reused for five minutes and its transfer status for one, and the order books of markets you scanned keep streaming for two minutes after the last scan that wanted them. A later scan takes a book from its stream when that book arrived within the last second and is deep enough for the size, and fetches it otherwise, so each row still says how its book arrived (`transport`) and how old it is (`age_ms`). Measured from one machine: BTC/USDT across Binance, OKX and Bybit took 0.7 to 1.9 s on the first scan and 30 to 180 ms after; 0.05 BTC across Kraken and Coinbase took 1.9 s, then 5 to 75 ms. A stream carries fewer levels than a fetched book on some venues (ten on Kraken), so a size it cannot fill is fetched, about 0.3 s per book from here. One-shot commands keep nothing.

`ARBCHK_MARKET_DATA=1 arb-check serve` keeps one such server for all of your sessions, so a new session does not start cold. It listens on a Unix socket that only your user can open (`arbchk-<version>.sock` in `$XDG_RUNTIME_DIR`; `--socket PATH` or `ARBCHK_SOCKET` choose another), with the socket's reads, writes and accepts on one io_uring loop. `arb-check mcp` connects to it when it is running and the session has market data access itself, and serves in its own process otherwise (`ARBCHK_DAEMON=0` forces that), so the client entry above does not change. Measured on one heavily loaded machine, each scan from a new `arb-check mcp` process: BTC/USDT across Binance, OKX and Bybit took 2.0 to 4.4 s without the server, and with it 28 to 570 ms (median 200 ms) once the first scan had opened the streams. Commands run one at a time across sessions. The server needs Linux with io_uring permitted, which Docker's default seccomp profile is not; restart it after upgrading, since a client only connects to a server of its own version.

Every WebSocket stream in the program, the books a server keeps and those of `live`, `observe`, `quotes`, `stream` and `tui`, is carried by the program's own client: connect, TLS, the WebSocket upgrade and the frames run on an event loop, with certificates checked against the system store and the name asked for. A book or trade stream has a loop and a thread to itself, which receives, decodes and publishes each message as it arrives, so that one venue's large message does not hold up another's; the exchange-rate streams of a scan share one loop. A loop uses io_uring where the process may and epoll where it may not, as in most containers (`ARBCHK_IO_URING=0` selects epoll). Names are looked up off the loops, and an answer is kept for half a minute, or for ten if the name service stops answering. A host with several addresses is tried one address after another, a quarter of a second apart, and the first to connect is used. The client offers no extension and follows no redirect.

Use [the CLI skill](skills/arbitrage-checker/SKILL.md) for bounded observations and replay. Use [the independent research skill](skills/public-market-research/SKILL.md) to check sources without installing this tool. The [agent guide](docs/agent-research.md) explains how to keep raw records local and request only the fields needed. The [offline analysis guide](docs/offline-analysis.md) covers the file-driven commands for option chains, position books, funding reports and fill ledgers. This build disables external terminal chat.

Evidence lookups validate an oversized archive's companion index against the snapshot. The locator checksum detects accidental mismatch and does not authenticate the producer. An indexed record has a nesting limit of 128 levels, with a separate 64-level limit for individual parsed projections. Trust the origin of files before relying on their contents.

## Distribution

The [Apache License 2.0](LICENSE) applies to first-party work. See [NOTICE](NOTICE), [third-party terms](third_party/NOTICES.txt), [security reporting](SECURITY.md) and [contribution guidelines](CONTRIBUTING.md). The executable carries the three texts itself: `arb-check notices` prints them. No license to market data or exchange trademarks is granted. This project provides research tools and makes no promise of execution, settlement or returns.
