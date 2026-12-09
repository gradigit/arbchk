# Exchange fee programs (first-party)

Reference data for VIP, market-maker (MM) and liquidity-provider (LP) rates,
collected from each venue's own pages on 2026-12-09. Rates are per account,
conditional on enrollment, and change; use them to fill your fee profile
(`~/.config/arbchk/fees.json`), never as automatic defaults. Base-tier spot
rates that ship as defaults are listed in the CLI reference.

## Spot VIP ladders (base tier and observed ranges)

| Venue | Base spot (maker/taker, bps) | Notes | Source |
|---|---|---|---|
| Kraken Pro | 40 / 80 | 17 tiers down to 0 / 5; stablecoin/FX pairs separate | kraken.com/pro/fees |
| KuCoin | 10 / 10 | VIP 0 Class A; VIP 12 0 / 2.5; KCS discount 20% | kucoin.com/vip/privilege/fee |
| HTX | 20 / 20 | Prime0; Prime11 1.26 / 2.18; 25% off with HTX | htx.com/fee |
| OKX | 8 / 10 | Regular user; VIP 9 maker can be negative | okx.com/en-us/fees |
| Bybit | 10 / 10 | VIP spot; Pro tiers 0.5-4 bps maker | bybit.com/en/fee/spot |

## Market-maker and liquidity-provider programs (spot)

| Venue | Program | Tiers (maker rebate bps) | Taker | Source |
|---|---|---|---|---|
| Binance | Spot Liquidity Provider | T1 0, T2 -4, T3 -6, T4 -8 | standard VIP | binance.com/en/fee/spotMaker |
| Bybit | MM Incentive | MM1 -1, MM2 -5, MM3 -7.5 | Pro tier | bybit.com help center |
| KuCoin | MM Program | S -12, A -10, B -6 | 2.5 / 3.5 / 4.5 (KCS 2.0 / 2.8 / 3.6) | kucoin.com/institution/marketMaker |
| HTX | MM Program | all tiers -12 | Prime level | htx.com/crm/market-recruitment |
| Bitget | Liquidity Incentive | T1 -10 (A) / -15 (B); T2 -8/-12; T3 -4/-10; T4 -1/-5; T5 0 | PRO/VIP tier | bitget.com/support |
| OKX | Global Liquidity Program | maker fees equal to VIP 6-9 by participation tier | organic VIP | okx.com/en-us/help |

Negative numbers are maker rebates (the venue pays you). Binance and Bybit
rates are reviewed weekly against maker volume share; HTX and Bitget assess
monthly; OKX assesses weekly or hourly depending on the track.

## Fee grouping

Exchanges rarely charge one rate per venue: they classify pairs into groups with
different maker/taker rates. Observed during the crawl:

- KuCoin Spot Class A/B/C (VIP0 10/10, 20/20, 30/30 bps), determined by the base currency.
- OKX Spot Group 1 (top pairs), Group 2, Group 3, plus Special-Rule and Zero-Fee pairs.
- Bitget Group A (core), Group B (high-potential), Group C (futures cold start).
- Bybit crypto pairs vs fiat pairs (10/10 vs 15/20 bps at the base tier).
- Binance zero-fee pairs and the BTC fee event, which do not accrue maker volume.
- MEXC standard pairs, "0 Fees" tags and Special Rate pairs.
- HTX Prime levels; Gate pair classes.

arbchk models this through the fee profile: record each group's rates once
(`"groups": {"A": {...}, "B": {...}}`) and select the group per adapter with
`--fee-group ID=GROUP`. Per-pair group assignment still comes from the venue
(its catalog or fee API), which the adapters do not yet carry; until then a
group selection applies to the whole adapter.

## How to use these

1. Put your own effective rates in the fee profile, for example
   `{"venue_fee_bps": {"binance": {"taker_bps": "10", "maker_bps": "-4"}}}`.
2. Run with `--maker` when modelling resting orders and `--volume` to select a
   shipped volume tier where one exists.
3. Nothing here is applied unless you configure it: an enrolled MM rate is a
   privilege of a specific account, not a property of the venue.
