#include "arb/funding_basket.hpp"

#include "arb/pricing.hpp"

#include <algorithm>

namespace arb {

Json funding_basket(const Json &document) {
    if (!document.is_object() || !document.contains("observations") ||
        !document.at("observations").is_array())
        throw std::invalid_argument("funding basket needs an observations array");
    std::vector<std::pair<mpq_class, Json>> ranked;
    for (const auto &observation : document.at("observations")) {
        if (!observation.is_object())
            continue;
        const Json funding = observation.value("funding", Json::array());
        if (!funding.is_array())
            continue;
        const Json *chosen = nullptr;
        for (const auto &entry : funding) {
            if (!entry.is_object() || !entry.contains("value") || !entry.contains("interval_minutes") ||
                !entry.at("interval_minutes").is_number_integer() ||
                entry.at("interval_minutes").get<long long>() <= 0)
                continue;
            const bool indicative = entry.value("kind", Json("")) == "indicative_next";
            if (!chosen || indicative)
                chosen = &entry;
            if (indicative)
                break;
        }
        if (!chosen)
            continue;
        const mpq_class value = parse_decimal(scalar(chosen->at("value")));
        const mpq_class interval(static_cast<unsigned long>(chosen->at("interval_minutes").get<long long>()));
        const mpq_class annualized = value * 525600 / interval;
        Json row = {{"venue", observation.value("venue", Json(nullptr))},
                    {"market", observation.value("market", Json(nullptr))},
                    {"interval_minutes", chosen->at("interval_minutes")},
                    {"annualized_bps", decimal_text(annualized * 10000)}};
        if (chosen->contains("effective_ms"))
            row["next_settlement_ms"] = chosen->at("effective_ms");
        ranked.emplace_back(annualized, std::move(row));
    }
    if (ranked.empty())
        throw std::invalid_argument("no usable funding observations");
    std::sort(ranked.begin(), ranked.end(),
              [](const auto &left, const auto &right) { return left.first < right.first; });
    Json venues = Json::array();
    for (const auto &[value, row] : ranked)
        venues.push_back(row);
    Json basket = nullptr;
    if (ranked.size() >= 2) {
        const mpq_class capture = ranked.back().first - ranked.front().first;
        basket = {{"long", ranked.front().second.at("venue")},
                  {"short", ranked.back().second.at("venue")},
                  {"capture_bps", decimal_text(capture * 10000)}};
    }
    return {{"schema_version", 1}, {"asset", document.value("asset", Json(nullptr))},
            {"venues", std::move(venues)}, {"basket", std::move(basket)}};
}

} // namespace arb
