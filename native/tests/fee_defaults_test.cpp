#include "arb/fee_defaults.hpp"
#include "arb/pricing.hpp"

#include <stdexcept>

namespace {
using namespace arb;
void require(bool condition, const char *reason) {
    if (!condition)
        throw std::runtime_error(reason);
}
} // namespace

void test_fee_defaults() {
    require(!default_fees().empty(), "no fee defaults");
    for (const auto &[venue, entry] : default_fees()) {
        require(parse_decimal(entry.taker_bps) >= 0 && parse_decimal(entry.taker_bps) < 10000 &&
                    !entry.source.empty() && !entry.checked.empty(),
                "invalid fee default");
    }
    PricingOptions plain;
    Json provenance = {{"venue_sources", Json::object()}};
    apply_fee_defaults(plain, provenance);
    require(plain.venue_fee_bps.at("binance") == "10" && plain.venue_maker_fee_bps.at("binance") == "10" &&
                provenance.at("venue_sources").at("binance") == "default" &&
                provenance.at("default_sources").at("binance").at("source").is_string(),
            "fee defaults were not applied with provenance");
    PricingOptions overridden;
    overridden.venue_fee_bps["binance"] = "3";
    Json second = {{"venue_sources", Json::object()}};
    apply_fee_defaults(overridden, second);
    require(overridden.venue_fee_bps.at("binance") == "3" && !second.at("venue_sources").contains("binance"),
            "a default overrode an explicit fee");
    PricingOptions global;
    global.fee_bps = "1";
    Json third = {{"venue_sources", Json::object()}};
    apply_fee_defaults(global, third);
    require(global.venue_fee_bps.empty(), "defaults applied despite a global fee");
}
