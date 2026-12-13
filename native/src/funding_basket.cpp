#include "arb/funding_basket.hpp"

#include "arb/pricing.hpp"

#include <algorithm>

namespace arb {

Json funding_basket(const Json &document, const std::optional<mpq_class> &capital) {
    if (!document.is_object() || !document.contains("observations") ||
        !document.at("observations").is_array())
        throw std::invalid_argument("funding basket needs an observations array");
    std::vector<std::pair<mpq_class, Json>> ranked;
    const bool dated = document.contains("as_of_ms") && document.at("as_of_ms").is_number_integer();
    const mpq_class as_of(static_cast<unsigned long>(dated ? document.at("as_of_ms").get<long long>() : 0));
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
        if (chosen->contains("effective_ms")) {
            row["next_settlement_ms"] = chosen->at("effective_ms");
            if (dated && chosen->at("effective_ms").is_number_integer()) {
                const mpq_class settlement(
                    static_cast<unsigned long>(chosen->at("effective_ms").get<long long>()));
                row["minutes_to_settlement"] = decimal_text((settlement - as_of) / 60000);
            }
        }
        if (observation.contains("mark") && observation.at("mark").is_object() &&
            observation.at("mark").contains("price"))
            row["mark"] = decimal_text(parse_decimal(scalar(observation.at("mark").at("price"))));
        if (observation.contains("mark_index_basis_bps"))
            row["mark_index_basis_bps"] = observation.at("mark_index_basis_bps");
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
        const auto &cheap = ranked.front().second, &rich = ranked.back().second;
        if (cheap.contains("mark") && rich.contains("mark")) {
            const mpq_class cheap_mark = parse_decimal(cheap.at("mark").get<string>());
            const mpq_class rich_mark = parse_decimal(rich.at("mark").get<string>());
            if (cheap_mark > 0)
                basket["mark_spread_bps"] = decimal_text((rich_mark - cheap_mark) / cheap_mark * 10000);
            if (capital && cheap_mark > 0 && rich_mark > 0) {
                // Equal base on both legs keeps the pair delta-neutral; the
                // capital splits over the two notionals.
                const mpq_class base = *capital / (cheap_mark + rich_mark);
                const mpq_class cheap_notional = base * cheap_mark;
                const mpq_class rich_notional = base * rich_mark;
                // A long receives when funding is negative; a short receives
                // when it is positive.
                const mpq_class annual = -ranked.front().first * cheap_notional +
                                         ranked.back().first * rich_notional;
                basket["capital"] = decimal_text(*capital);
                basket["base_size"] = decimal_text(base);
                basket["long_notional"] = decimal_text(cheap_notional);
                basket["short_notional"] = decimal_text(rich_notional);
                basket["annual_funding_quote"] = decimal_text(annual);
            }
        }
    }
    return {{"schema_version", 1}, {"asset", document.value("asset", Json(nullptr))},
            {"venues", std::move(venues)}, {"basket", std::move(basket)}};
}

} // namespace arb
