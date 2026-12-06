#include "spot_screen.hpp"
#include "arb/research_store.hpp"
#include "opportunity.hpp"
#include <ostream>

namespace arb::detail {
int run_spot_screen(const std::vector<Adapter> &venues, ScanOptions settings, const ScreenRequest &request,
                    std::ostream &out) {
    if (venues.size() < 2)
        throw std::invalid_argument("screen requires at least two spot venues");
    const auto started = now_ms();
    std::vector<Json> events;
    size_t with_books = 0, archived = 0;
    // Keep operator concurrency at --jobs. Don't race one operator's book endpoints
    // across symbols or silently stretch the freshness window to fit the batch.
    for (const auto &symbol : request.assets) {
        settings.asset = symbol;
        Json event{{"asset", symbol}, {"event", "route_status"}, {"status", "failed"}};
        try {
            auto report = scan(venues, settings);
            if (report.at("acquisition").at("books_received").get<size_t>() > 0)
                ++with_books;
            try {
                event["archive"] = archive_route_report(report);
                ++archived;
            } catch (const std::exception &) {
                event["archive_error"] = "archive_unavailable";
            }
            event["snapshot"] = std::move(report);
            event["event"] = "route_report";
            event.erase("status");
        } catch (const std::exception &) {
            event["reason"] = "capture_failed";
        }
        events.push_back(std::move(event));
    }
    const auto checked = now_ms();
    Json rows = Json::array(), names = Json::array(), fees = Json::object();
    size_t limited = 0, priced = 0;
    for (const auto &event : events) {
        auto row = opportunity_row(event, settings, checked, request.depth);
        limited += row.at("limited").get<bool>();
        priced += row.at(request.cycle ? "cycle_current" : "current").get<bool>();
        row["snapshot_path"] = event.contains("archive") ? event.at("archive").at("path") : Json(nullptr);
        rows.push_back(std::move(row));
    }
    for (const auto &venue : venues) {
        names.push_back(venue.id);
        const auto rate = resolve_fee(settings.pricing, venue.id);
        fees[venue.id] = rate ? Json(decimal_text(*rate * 10000)) : Json(nullptr);
    }
    rows = rank_opportunities(std::move(rows), request.cycle, request.positive, request.full);
    const auto matches = rows.size();
    while (rows.size() > request.limit)
        rows.erase(rows.end() - 1);
    Json result{{"schema_version", 1}, {"event", "spot_screen"}, {"started_at_ms", started},
                {"checked_at_ms", checked}, {"scope", settings.korea_overseas ? "korea_overseas" : "all_venues"},
                {"budget_per_asset", *settings.budget}, {"report_quote", settings.report_quote},
                {"venue_fee_bps", std::move(fees)}, {"venues", std::move(names)},
                {"identity_pins_required", settings.pricing.require_verified_identity},
                {"sort", request.cycle ? "cycle" : request.depth ? "depth" : "trade"},
                {"trade_basis", request.depth ? "positive_marginal" : "spend_at_target"},
                {"alternative_basis", request.depth ? "spend_at_target" : "positive_marginal"},
                {"positive_only", request.positive},
                {"full_only", request.full}, {"requested", request.assets.size()}, {"with_books", with_books},
                {"archived", archived}, {"current_priced", priced}, {"limited", limited},
                {"matched", matches}, {"returned", rows.size()},
                {"basis", "Independent spot snapshots. Do not sum. Cycle size may differ from target."},
                {"rows", std::move(rows)}};
    out << result.dump() << '\n';
    return with_books && archived == events.size() ? 0 : 1;
}
} // namespace arb::detail
