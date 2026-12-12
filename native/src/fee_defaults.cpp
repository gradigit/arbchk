#include "arb/fee_defaults.hpp"
#include "arb/pricing.hpp"

namespace arb {
namespace {
using Tiers = std::vector<FeeTier>;

const std::map<string, FeeDefault> &table() {
    // Only entries checked against the venue's own fee page belong here.
    // Unverified venues stay absent so their net remains unknown.
    static const std::map<string, FeeDefault> values = {
        {"binance", {"10", "10", "https://www.binance.com/en/fee/trading", "2026-12-09", {}}},
        {"okx", {"10", "8", "https://www.okx.com/en-us/fees", "2026-12-09", {}}},
        {"bybit", {"10", "10", "https://www.bybit.com/en/fee/spot", "2026-12-09", {}}},
        {"bitstamp", {"40", "30", "https://www.bitstamp.net/fee-schedule/", "2026-12-09", {}}},
        {"kraken", {"80", "40", "https://www.kraken.com/pro/fees", "2026-12-09",
                    {{"0", "40", "80"},      {"2500", "30", "60"},   {"10000", "22", "38"},
                     {"25000", "20", "35"},  {"50000", "15", "30"},  {"100000", "12", "25"},
                     {"250000", "10", "22"}, {"500000", "8", "20"},  {"1000000", "6", "18"},
                     {"2500000", "4", "15"}, {"5000000", "2", "12"}, {"10000000", "0", "10"},
                     {"50000000", "0", "9"}, {"100000000", "0", "8"}, {"250000000", "0", "7"},
                     {"400000000", "0", "6"}, {"500000000", "0", "5"}}}},
        {"bithumb", {"25", "25", "https://www.bithumb.com/react/info/fee/trade", "2026-12-09", {}}},
        {"bitflyer", {"10", "10", "https://bitflyer.com/en/commission", "2026-12-09", {}}},
        {"coinbase", {"90", "50", "https://www.coinbase.com/blog/were-lowering-fees-for-many-active-traders-on-coinbase-advanced", "2026-12-09", {}}},
        {"coinone", {"25", "25", "https://coinone.co.kr/support/fee-guide", "2026-12-09", {}}},
        {"bitfinex", {"0", "0", "https://www.bitfinex.com/fees/", "2026-12-09", {}}},
        {"kucoin", {"10", "10", "https://www.kucoin.com/vip/privilege/fee", "2026-12-09", {}}},
        {"upbit", {"5", "5", "https://support.upbit.com/hc/ko/articles/900006143046", "2026-12-09", {}}},
        {"mexc", {"5", "0", "https://www.mexc.com/fee", "2026-12-09", {}}},
        {"htx", {"20", "20", "https://www.htx.com/fee", "2026-12-09", {}}},
        {"bitget", {"10", "10", "https://www.bitget.com/support/articles/12560603820584", "2026-12-09", {}}},
        {"cryptocom", {"50", "25", "https://crypto.com/exchange-pro/en-US/document/fees-limits", "2026-12-09", {}}},
        {"bitbank", {"10", "0", "https://bitbank.cc/guide/fee", "2026-12-09", {}}},
        {"gmocoin", {"5", "-0.01", "https://support.coin.z.com/hc/ja/articles/360001782187", "2026-12-09", {}}},
        {"btcmarkets", {"85", "85", "https://www.btcmarkets.net/fees", "2026-12-09", {}}},
        {"gemini", {"120", "60", "https://www.gemini.com/fees/activetrader-fee-schedule", "2026-12-09", {}}},
        {"gate", {"10", "10", "https://www.gate.io/en/fee", "2026-12-09", {}}},
        {"valr", {"35", "18", "https://support.valr.com/hc/en-us/articles/360015777451", "2026-12-09", {}}},
        {"independentreserve", {"50", "50", "https://www.independentreserve.com/fees", "2026-12-09", {}}},
        {"bitvavo", {"25", "15", "https://bitvavo.com/en/fees", "2026-12-09", {}}},
        {"poloniex", {"10", "10", "https://www.poloniex.com/app/fee/spot", "2026-12-09", {}}},
        {"lbank", {"10", "10", "https://www.lbank.com/academy/article/lbank-pay-fees-hidden", "2026-12-09", {}}},
        {"tokocrypto", {"20", "10", "https://support.tokocrypto.com/hc/en-us/articles/360004044591", "2026-12-11", {}}},
        {"binancetr", {"20", "10", "https://www.binance.tr/en/fees/schedule", "2026-12-11", {}}},
        {"bitso", {"78", "60", "https://bitso.com/fees", "2026-12-11", {}}},
        {"foxbit", {"50", "25", "https://foxbit.com.br/taxas-e-limites/", "2026-12-11", {}}},
        {"binanceus", {"2", "0", "https://www.binance.us/fees", "2026-12-11", {}}},
        {"whitebit", {"10", "10", "https://docs.whitebit.com/products/spot/overview", "2026-12-11", {}}},
        {"phemex", {"10", "10", "https://phemex.com/help-center/phemex-trading-fee-structure", "2026-12-12", {}}},
        {"hyperliquidspot", {"7", "4", "https://hyperliquid.gitbook.io/hyperliquid-docs/trading/fees", "2026-12-11",
                              {{"0", "4", "7"}, {"5000000", "3", "6"}, {"25000000", "2", "5"},
                               {"100000000", "1", "4"}, {"500000000", "0", "3.5"},
                               {"2000000000", "0", "3"}, {"7000000000", "0", "2.5"}}}},
    };
    return values;
}
} // namespace

const std::map<string, FeeDefault> &default_fees() {
    return table();
}

void apply_fee_defaults(PricingOptions &pricing, Json &provenance, const string &volume) {
    if (!provenance.contains("venue_sources") || !provenance.at("venue_sources").is_object())
        provenance["venue_sources"] = Json::object();
    const mpq_class traded = parse_decimal(volume);
    if (traded < 0)
        throw std::invalid_argument("fee volume must be nonnegative");
    Json sources = Json::object();
    for (const auto &[venue, entry] : default_fees()) {
        if (pricing.fee_bps || pricing.venue_fee_bps.contains(venue))
            continue;
        string maker = entry.maker_bps, taker = entry.taker_bps, tier_volume = "0";
        for (const auto &tier : entry.tiers) {
            if (parse_decimal(tier.min_volume) > traded)
                break;
            maker = tier.maker_bps;
            taker = tier.taker_bps;
            tier_volume = tier.min_volume;
        }
        pricing.venue_fee_bps.emplace(venue, taker);
        pricing.venue_maker_fee_bps.emplace(venue, maker);
        sources[venue] = {{"taker_bps", taker},
                          {"maker_bps", maker},
                          {"tier_min_volume", tier_volume},
                          {"source", entry.source},
                          {"checked", entry.checked}};
        provenance["venue_sources"][venue] = "default";
    }
    provenance["default_sources"] = std::move(sources);
}

} // namespace arb
