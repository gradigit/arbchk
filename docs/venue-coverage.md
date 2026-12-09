# Venue coverage

The native CLI lists implemented adapters and their capabilities with `arb-check coverage --json`. Use `arb-check venues --preset ranked --json` for the CoinMarketCap selection or `--preset korea` and `--preset japan` for regional feeds. Native streaming depends on the selected adapter and channel. The native Japan preset is for REST snapshots. [CoinMarketCap spot rankings](https://coinmarketcap.com/rankings/exchanges/) · [CoinMarketCap derivatives rankings](https://coinmarketcap.com/rankings/exchanges/derivatives/)

## Broader REST discovery

Install the repository with the optional `legacy` dependencies from a checkout with the native build prerequisites, then invoke the Python module directly.

```sh
python -m pip install '.[legacy]'
python -m arbitrage_checker.cli venues --json
env ARBCHK_MARKET_DATA=1 python -m arbitrage_checker.cli scan BTC --preset all --discovery-only --json
env ARBCHK_MARKET_DATA=1 python -m arbitrage_checker.cli scan BTC --preset korea --quote KRW --size 0.01 --tape 5 --json
```

The compatibility scanner has 95 configured venue IDs. The `default` preset uses Kraken, Kraken Futures, Bitstamp, bitFlyer, and Coinbase. The `ranked` preset selects the 12 operators in the union of the top-ten CMC spot and derivatives rankings reviewed on December 5, 2026. The `japan` preset covers bitFlyer, Bitbank, BitTrade, BTCBox, Coincheck, and Zaif. The `orderbook-dex` preset covers selected decentralized and hybrid order-book venues. AMM pools and bridges require other integrations.

The catalog includes sampled, partial, and currently unavailable feeds. A sampled venue returned market data in a smoke test. Check the result for the requested asset, market type, and region. A null `listed` value indicates inconclusive discovery. A successful catalog with no matching market returns `false`. For scans that sample books, `spot_comparison_coverage.evaluated` counts the directed pairs with enough comparable depth. The scanner compares matching base and quote tickers within a common freshness window and excludes paired feeds from the same configured venue group. `as_of` marks the book comparison and `completed_at` includes supplemental requests.

Use `--discovery-only` to omit books, tape, and separate funding requests. Use `--quote` and `--max-markets` to limit the markets sampled on each venue. A broad scan can leave early books outside the freshness window. A narrower set or an explicit quote provides a tighter comparison.

## Korean feeds and public transfer data

| Venue | Public REST coverage |
| --- | --- |
| Upbit | Listings, books, and trades. Wallet status requires authenticated access. [Upbit API](https://docs.upbit.com/kr/reference/get-service-status) |
| Bithumb | Listings, books, trades, and asset-level deposit and withdrawal flags. [Bithumb API](https://apidocs.bithumb.com/v1.2.0/reference/입출금-지원-현황) |
| Coinone | Listings, books, trades, asset-level directions, and a withdrawal minimum where supplied. [Coinone API](https://docs.coinone.co.kr/reference/currencies) |
| Digital X (Korbit) | Listings, books, trades, and per-network directions. The compatibility command accepts both `korbit` and `digitalx`. [Digital X API](https://docs.digitalx.miraeasset.com/index_en.html) |
| GOPAX | The venue returned an empty market catalog during testing. Its public asset metadata includes some network names and minimums. Directional flags remain unknown. [GOPAX API](https://gopax.github.io/API/index.en.html) |

The compatibility scanner also reads public network information from Bitstamp, Bitget, HTX, KuCoin, and Kraken's status page. Kraken component health is metadata about the component. Transfer routes require verified token identity, network compatibility, and a known direction at each end. [Bitstamp API](https://www.bitstamp.net/api/) · [Bitget public coin endpoint](https://api.bitget.com/api/v2/spot/public/coins?coin=BTC) · [HTX API](https://huobiapi.github.io/docs/spot/v1/en/#apiv2-currency-amp-chains) · [KuCoin Currency](https://www.kucoin.com/docs-new/rest/spot-trading/market-data/get-currency) · [Kraken status](https://status.kraken.com/)
