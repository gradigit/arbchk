#include "arb/fee_defaults.hpp"
#include "arb/pricing.hpp"

namespace arb {

const std::map<string, FeeDefault> &default_fees() {
    // Only entries checked against the venue's own fee page belong here.
    // Unverified venues stay absent so their net remains unknown.
    static const std::map<string, FeeDefault> table = {
        {"binance", {"10", "10", "https://www.binance.com/en/fee/trading", "2026-12-09"}},
        {"okx", {"10", "8", "https://www.okx.com/en-us/fees", "2026-12-09"}},
        {"bybit", {"10", "10", "https://www.bybit.com/en/fee/spot", "2026-12-09"}},
        {"bitstamp", {"40", "30", "https://www.bitstamp.net/fee-schedule/", "2026-12-09"}},
        {"kraken", {"80", "40", "https://www.kraken.com/pro/fees", "2026-12-09"}},
        {"bithumb", {"25", "25", "https://www.bithumb.com/react/info/fee/trade", "2026-12-09"}},
        {"bitflyer", {"10", "10", "https://bitflyer.com/en/commission", "2026-12-09"}},
        {"coinbase", {"90", "50", "https://www.coinbase.com/blog/were-lowering-fees-for-many-active-traders-on-coinbase-advanced", "2026-12-09"}},
        {"coinone", {"25", "25", "https://coinone.co.kr/support/fee-guide", "2026-12-09"}},
        {"bitfinex", {"0", "0", "https://www.bitfinex.com/fees/", "2026-12-09"}},
        {"kucoin", {"10", "10", "https://www.kucoin.com/vip/privilege/fee", "2026-12-09"}},
        {"upbit", {"5", "5", "https://support.upbit.com/hc/ko/articles/900006143046", "2026-12-09"}},
        {"mexc", {"5", "0", "https://www.mexc.com/fee", "2026-12-09"}},
        {"htx", {"20", "20", "https://www.htx.com/fee", "2026-12-09"}},
        {"bitget", {"10", "10", "https://www.bitget.com/support/articles/12560603820584", "2026-12-09"}},
        {"cryptocom", {"50", "25", "https://crypto.com/exchange-pro/en-US/document/fees-limits", "2026-12-09"}},
        {"bitbank", {"10", "0", "https://bitbank.cc/guide/fee", "2026-12-09"}},
        {"gmocoin", {"5", "-0.01", "https://support.coin.z.com/hc/ja/articles/360001782187", "2026-12-09"}},
        {"btcmarkets", {"85", "85", "https://www.btcmarkets.net/fees", "2026-12-09"}},
    };
    return table;
}

void apply_fee_defaults(PricingOptions &pricing, Json &provenance) {
    if (!provenance.contains("venue_sources") || !provenance.at("venue_sources").is_object())
        provenance["venue_sources"] = Json::object();
    Json sources = Json::object();
    for (const auto &[venue, entry] : default_fees()) {
        if (pricing.fee_bps || pricing.venue_fee_bps.contains(venue))
            continue;
        pricing.venue_fee_bps.emplace(venue, entry.taker_bps);
        pricing.venue_maker_fee_bps.emplace(venue, entry.maker_bps);
        sources[venue] = {{"taker_bps", entry.taker_bps},
                          {"maker_bps", entry.maker_bps},
                          {"source", entry.source},
                          {"checked", entry.checked}};
        provenance["venue_sources"][venue] = "default";
    }
    provenance["default_sources"] = std::move(sources);
}

} // namespace arb
