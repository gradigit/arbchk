#include "arb/funding_basket.hpp"

#include <cmath>
#include <stdexcept>

namespace {
using namespace arb;
void require(bool condition, const char *reason) {
    if (!condition)
        throw std::runtime_error(reason);
}
bool close(const Json &value, double expected, double tolerance) {
    return value.is_string() && std::abs(std::stod(value.get<string>()) - expected) <= tolerance;
}
} // namespace

void test_funding_basket() {
    const Json document = {
        {"asset", "BTC"},
        {"as_of_ms", 1764000000000},
        {"observations",
         Json::array(
             {Json{{"venue", "a"},
                   {"market", "BTC-USDT"},
                   {"mark", Json{{"price", "100"}}},
                   {"funding", Json::array({Json{{"kind", "current"}, {"value", "0.0001"}, {"interval_minutes", 480}},
                                            Json{{"kind", "indicative_next"},
                                                 {"value", "0.0002"},
                                                 {"interval_minutes", 480},
                                                 {"effective_ms", 1764007200000}}})}},
              Json{{"venue", "b"},
                   {"market", "BTCUSDT"},
                   {"mark", Json{{"price", "99"}}},
                   {"funding", Json::array({Json{{"kind", "current"}, {"value", "-0.0002"}, {"interval_minutes", 480}}})}},
              Json{{"venue", "c"},
                   {"market", "BTCUSD"},
                   {"mark", Json{{"price", "102"}}},
                   {"funding", Json::array({Json{{"kind", "current"}, {"value", "0.0003"}, {"interval_minutes", 240}}})}},
              Json{{"venue", "d"}, {"market", "BTCUSD"}, {"funding", Json::array()}}})}};
    const auto report = funding_basket(document);
    require(report.at("asset") == "BTC", "asset changed");
    require(report.at("venues").size() == 3, "a venue without usable funding was ranked");
    // Sorted by annualized funding: b (-2190) < a (2190) < c (6570).
    require(report.at("venues").at(0).at("venue") == "b" &&
                report.at("venues").at(0).at("annualized_bps") == "-2190",
            "negative funding was not ranked first");
    require(report.at("venues").at(1).at("venue") == "a" &&
                report.at("venues").at(1).at("annualized_bps") == "2190" &&
                report.at("venues").at(1).at("next_settlement_ms") == 1764007200000 &&
                report.at("venues").at(1).at("minutes_to_settlement") == "120",
            "indicative next funding was not preferred");
    require(report.at("venues").at(2).at("venue") == "c" &&
                report.at("venues").at(2).at("annualized_bps") == "6570",
            "8-hour funding was not annualized");
    const auto &basket = report.at("basket");
    require(basket.at("long") == "b" && basket.at("short") == "c" && basket.at("capture_bps") == "8760",
            "basket pair changed");
    require(report.at("venues").at(0).at("mark") == "99", "mark price changed");
    require(close(basket.at("mark_spread_bps"), 30000.0 / 99, 1e-9), "cross-venue mark spread changed");
    // With capital the pair is sized delta-neutral and its funding valued.
    const auto sized = funding_basket(document, mpq_class(201)).at("basket");
    require(sized.at("base_size") == "1" && sized.at("long_notional") == "99" &&
                sized.at("short_notional") == "102" && sized.at("annual_funding_quote") == "88.695",
            "basket sizing changed");
    // A single venue has nothing to pair against.
    const auto single = funding_basket(
        Json{{"asset", "ETH"},
             {"observations",
              Json::array({Json{{"venue", "a"},
                                {"funding", Json::array({Json{{"value", "0.0001"}, {"interval_minutes", 480}}})}}})}});
    require(single.at("basket").is_null(), "a single venue produced a basket");
    for (const auto &bad : {Json{{"observations", Json::array()}},
                            Json{{"observations", Json::array({Json{{"venue", "a"}, {"funding", Json::array()}}})}}}) {
        bool rejected = false;
        try {
            (void)funding_basket(bad);
        } catch (const std::invalid_argument &) {
            rejected = true;
        }
        require(rejected, "an empty funding report was accepted");
    }
}
