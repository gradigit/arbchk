#include "arb/universe.hpp"
#include "arb/wire.hpp"
#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <stdexcept>

namespace arb {
Json live_surface_coverage(const string &id) {
    const bool book = live_book_supported(id);
    const bool tape = live_trade_supported(id);
    const auto reason = live_unavailability(id);
    return {{"live_book", book},
            {"live_tape", tape},
            {"live_depth_limit", book ? Json(live_depth_limit(id)) : Json(nullptr)},
            {"live_unavailable_reason", reason.empty() ? Json(nullptr) : Json(reason)}};
}

Json venue_coverage(const std::vector<Adapter> &adapters) {
    std::map<string, std::vector<const Adapter *>> by_operator;
    std::set<string> surface_ids;
    for (const auto &adapter : adapters) {
        if (adapter.id.empty() || adapter.operator_id.empty() || !surface_ids.insert(adapter.id).second)
            throw std::invalid_argument("invalid or duplicate native adapter ID");
        by_operator[adapter.operator_id].push_back(&adapter);
    }

    constexpr std::array capabilities{"catalog", "spot_catalog", "book", "tape", "live_book", "live_tape"};
    std::array<size_t, capabilities.size()> counts{};
    Json venues = Json::array();
    for (auto &[operator_id, surfaces] : by_operator) {
        std::sort(surfaces.begin(), surfaces.end(), [](const auto *a, const auto *b) { return a->id < b->id; });
        Json rows = Json::array();
        for (const auto *adapter : surfaces) {
            Json row{{"id", adapter->id},
                     {"operator_id", adapter->operator_id},
                     {"docs", adapter->docs},
                     {"catalog", static_cast<bool>(adapter->catalog)},
                     {"spot_catalog", static_cast<bool>(adapter->spot_catalog)},
                     {"book", static_cast<bool>(adapter->book)},
                     {"tape", static_cast<bool>(adapter->trades)}};
            row.update(live_surface_coverage(adapter->id));
            for (size_t i = 0; i < capabilities.size(); ++i)
                counts[i] += row.at(capabilities[i]).get<bool>();
            rows.push_back(std::move(row));
        }
        venues.push_back({{"operator_id", operator_id}, {"native_surfaces", std::move(rows)}});
    }

    Json summary{{"native_operators", by_operator.size()}, {"native_surfaces", adapters.size()}};
    for (size_t i = 0; i < capabilities.size(); ++i)
        summary[string(capabilities[i]) + "_surfaces"] = counts[i];
    return {{"source", "native_adapters"},
            {"evidence", "Implemented capabilities in this build. Use a scan to check a specific market."},
            {"summary", std::move(summary)},
            {"venues", std::move(venues)}};
}
} // namespace arb
