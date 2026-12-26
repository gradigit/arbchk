#include "arb/research_store.hpp"
#include "arb/archive_parts.hpp"
#include "desk_decision.hpp"
#include "regional_evidence.hpp"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <map>
#include <stdexcept>
#include <utility>
#include <unistd.h>

namespace arb {
namespace {
namespace fs = std::filesystem;
fs::path store_root(fs::path path) {
    if (!path.empty()) {
        path = fs::absolute(path);
        // Accept a state home, the app directory, or the research root.
        if (fs::is_directory(path / "arbchk" / "research"))
            return path / "arbchk" / "research";
        if (fs::is_directory(path / "research"))
            return path / "research";
        return path;
    }
    const char *xdg = std::getenv("XDG_STATE_HOME");
    if (xdg && fs::path(xdg).is_absolute())
        return fs::path(xdg) / "arbchk" / "research";
    const char *home = std::getenv("HOME");
    if (!home || !fs::path(home).is_absolute())
        throw std::runtime_error("no state directory for route evidence");
    return fs::path(home) / ".local/state/arbchk/research";
}
std::ofstream create(const fs::path &path) {
    std::ofstream out;
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(path);
    return out;
}
const Json &field(const Json &j, const char *key) {
    static const Json none;
    auto it = j.find(key);
    return it == j.end() ? none : *it;
}
Json short_value(const Json &value) {
    if (value.is_string() && value.get_ref<const string &>().size() > 160)
        return "[see raw evidence]";
    return value.is_primitive() ? value : Json(nullptr);
}
const Json &rows(const Json &report) {
    return report.at("route_research").at("routes");
}
const string capacity_path = "/route_research/capacity";
const string cross_quote_path = "/route_research/cross_quote_capacity";
const string mixed_path = "/route_research/mixed_capacity";

Json locator(const string &pointer) {
    return {{"line", 1}, {"pointer", pointer}};
}

Json compact_fields(const Json &value, std::initializer_list<const char *> fields) {
    auto compact = Json::object();
    for (const auto key : fields) {
        auto it = value.find(key);
        if (it != value.end())
            compact[key] = short_value(*it);
    }
    return compact;
}

template <class Project>
void preview_rows(Json &brief, const Json &value, string key, const string &parent, size_t limit,
                  Project project) {
    const auto &items = field(value, key.c_str());
    if (!items.is_array())
        return;
    const auto pointer = parent + "/" + key;
    auto previews = Json::array();
    for (size_t i = 0; i < std::min(limit, items.size()); ++i) {
        const auto row_pointer = pointer + "/" + std::to_string(i);
        auto row = project(items[i]);
        row["evidence"] = locator(row_pointer);
        previews.push_back(std::move(row));
    }
    brief[key] = std::move(previews);
    brief[key + "_count"] = items.size();
    brief[key + "_evidence"] = locator(pointer);
}

Json fill_metrics(const Json &fill) {
    if (!fill.is_object())
        return nullptr;
    return compact_fields(fill,
                          {"status", "reason", "filled_base", "buy_debit_quote", "sell_proceeds_quote",
                           "net_profit_quote", "trading_fees_quote", "slippage_quote", "unused_budget_quote",
                           "fill_fraction", "oldest_observation_ms", "valid_until_ms", "snapshot_skew_ms"});
}

Json allocation_preview(const Json &value, const string &pointer) {
    auto fill = fill_metrics(value);
    if (fill.is_null())
        return fill;
    fill["evidence"] = locator(pointer);
    fill.update(compact_fields(
        value, {"strategy", "selection_goal", "optimality", "positive_marginal_only", "tranche_limit"}));
    preview_rows(fill, value, "tranches", pointer, 2, [](const Json &row) {
        auto tranche = fill_metrics(row);
        tranche.update(compact_fields(row, {"buy_venue", "buy_market", "sell_venue", "sell_market"}));
        return tranche;
    });
    preview_rows(fill, value, "venue_legs", pointer, 4, [](const Json &row) {
        return compact_fields(row, {"venue", "market_id", "side", "quantity_base", "gross_quote", "fee_bps",
                                    "fee_quote", "vwap", "top_price", "slippage_quote", "slippage_bps"});
    });
    return fill;
}

Json coverage_preview(const Json &coverage, const string &pointer) {
    auto brief = compact_fields(
        coverage, {"usable_books", "search_book_limit", "routes_evaluated", "routes_with_target_fill",
                   "routes_with_profitable_capacity", "candidate_directions", "directions_evaluated",
                   "directions_omitted", "complete_candidate_coverage", "direction_limit",
                   "conversion_alternative_limit_per_leg", "directions_with_omitted_conversion_alternatives",
                   "directions_priced", "directions_unresolved", "profitable_directions", "loss_directions",
                   "target_reached_directions"});
    for (const auto key : {"book_quality_counts", "route_exclusion_counts"}) {
        const auto &counts = field(coverage, key);
        if (!counts.is_object())
            continue;
        auto compact = Json::object();
        for (const auto &[reason, count] : counts.items()) {
            if (compact.size() == 24)
                break;
            if (reason.size() <= 64 && count.is_number_integer())
                compact[reason] = count;
        }
        brief[key] = std::move(compact);
        if (brief.at(key).size() < counts.size())
            brief[string(key) + "_truncated"] = true;
    }
    brief["evidence"] = locator(pointer);
    return brief;
}

Json capacity_preview(const Json &value) {
    auto brief =
        compact_fields(value, {"budget_quote", "report_quote", "as_of_ms", "max_age_ms", "max_skew_ms"});
    brief["evidence"] = locator(capacity_path);
    brief["assumptions"] =
        compact_fields(field(value, "assumptions"),
                       {"funding", "fee_currency", "liquidity", "market_scope", "budget_basis",
                        "source_side", "plans_are_alternatives"});
    for (const auto key : {"allocation", "allocation_at_target"})
        brief[key] = allocation_preview(field(value, key), capacity_path + "/" + key);
    brief["coverage"] = coverage_preview(field(value, "coverage"), capacity_path + "/coverage");
    preview_rows(brief, value, "routes", capacity_path, 3, [](const Json &row) {
        auto route =
            compact_fields(row, {"buy_venue", "buy_market", "sell_venue", "sell_market", "status", "reason"});
        route["target_fill"] = fill_metrics(field(row, "target_fill"));
        route["profitable_capacity"] = fill_metrics(field(row, "profitable_capacity"));
        return route;
    });
    preview_rows(brief, value, "book_quality", capacity_path, 3, [](const Json &row) {
        return compact_fields(row, {"venue", "market_id", "quote", "quality", "reason"});
    });
    return brief;
}

Json cross_quote_preview(const Json &value) {
    auto brief = compact_fields(value, {"requested_quote_budget", "reporting_quote", "ordering"});
    brief["model"] = "prefunded_single_route_with_fx";
    brief["evidence"] = locator(cross_quote_path);
    brief["coverage"] = coverage_preview(field(value, "coverage"), cross_quote_path + "/coverage");
    preview_rows(brief, value, "directions", cross_quote_path, 3, [](const Json &row) {
        auto direction = compact_fields(row, {"status", "reason", "outcome", "target_reached", "size",
                                              "budget_used", "remaining_budget"});
        for (const auto key : {"buy", "sell"})
            direction[key] = compact_fields(
                field(row, key), {"venue", "market_id", "quote", "quality", "notional",
                                  "fee_inclusive_amount", "fee_amount", "fee_currency", "fee_bps", "vwap"});
        const auto &valuation = field(row, "valuation");
        auto compact = compact_fields(valuation, {"status", "reason", "currency", "cost", "proceeds",
                                                  "profit", "bps", "snapshot_skew_ms", "window_oldest_ms"});
        for (const auto key : {"buy_conversion", "sell_conversion"}) {
            const auto &conversion = field(valuation, key);
            if (valuation.contains(key))
                compact[key] = conversion.is_object()
                                   ? compact_fields(conversion, {"status", "reason", "venue", "market_id",
                                                                 "fee_amount", "fee_currency", "fee_bps",
                                                                 "residual_amount", "residual_currency"})
                                   : Json(nullptr);
        }
        direction["valuation"] = std::move(compact);
        return direction;
    });
    return brief;
}

void preview_reasons(Json &brief, const Json &value, const string &pointer) {
    const auto &reasons = field(value, "reasons");
    if (!reasons.is_array())
        return;
    auto preview = Json::array();
    for (size_t i = 0; i < std::min<size_t>(reasons.size(), 3); ++i)
        if (reasons[i].is_string())
            preview.push_back(short_value(reasons[i]));
    brief["reasons"] = std::move(preview);
    brief["reasons_count"] = reasons.size();
    brief["reasons_evidence"] = locator(pointer + "/reasons");
}

Json mixed_allocation_preview(const Json &plan, const string &pointer, const Json &report_quote,
                              size_t row_limit) {
    auto brief = fill_metrics(plan);
    if (brief.is_null())
        return brief;
    brief["evidence"] = locator(pointer);
    brief.update(compact_fields(plan, {"strategy", "selection_goal", "optimality", "bps", "route_count",
                                      "conservative_snapshot_profit_quote"}));
    preview_rows(brief, plan, "routes", pointer, row_limit, [](const Json &row) {
        auto route = compact_fields(row, {"requires_fx", "size", "cost", "proceeds", "profit"});
        for (const auto key : {"buy", "sell"})
            route[key] = compact_fields(field(row, key), {"venue", "market_id", "quote"});
        return route;
    });
    const auto &routes = field(plan, "routes");
    if (routes.is_array()) {
        const auto fx = std::count_if(routes.begin(), routes.end(), [](const Json &row) {
            return field(row, "requires_fx") == true;
        });
        brief["fx_tranches"] = fx;
        brief["native_tranches"] = routes.size() - fx;
    }
    preview_rows(brief, plan, "book_uses", pointer, row_limit, [](const Json &row) {
        return compact_fields(row, {"role", "venue", "market_id", "side", "base", "quote", "quantity_base",
                                    "gross_quote", "fee_quote", "slippage_quote"});
    });
    const auto &fees = field(plan, "trading_fees_by_currency");
    if (fees.is_object()) {
        auto totals = Json::object();
        for (auto it = fees.begin(); it != fees.end() && totals.size() < 4; ++it)
            if (it.key().size() <= 32)
                totals[it.key()] = short_value(it.value());
        brief["trading_fees_by_currency"] = std::move(totals);
        brief["trading_fees_currency_count"] = fees.size();
        brief["trading_fees_evidence"] = locator(pointer + "/trading_fees_by_currency");
    }
    const auto &top = field(plan, "original_top");
    if (top.is_object()) {
        auto benchmark = compact_fields(top, {"basis", "cost", "proceeds", "profit", "execution_gap"});
        benchmark["currency"] = short_value(report_quote);
        benchmark["evidence"] = locator(pointer + "/original_top");
        brief["original_top"] = std::move(benchmark);
    }
    const auto &closure = field(plan, "closure");
    if (closure.is_object()) {
        auto sized = compact_fields(closure, {"status", "reason", "allocated_size", "fits_buy_budget",
                                              "inventory_restored", "account_eligibility", "covers_full_target",
                                              "evaluates_full_target", "desk_supported", "desk_valid_until_ms",
                                              "replacement_cost", "return_fees",
                                              "oldest_observation_ms", "valid_until_ms"});
        const auto closure_path = pointer + "/closure";
        sized["evidence"] = locator(closure_path);
        for (const auto key : {"account", "opening_inventory"}) {
            const auto &evidence = field(closure, key);
            if (!evidence.is_object())
                continue;
            auto compact = compact_fields(evidence, {"status", "expires_at_ms"});
            const auto evidence_path = closure_path + "/" + key;
            compact["evidence"] = locator(evidence_path);
            preview_reasons(compact, evidence, evidence_path);
            sized[key] = std::move(compact);
        }
        const auto &valuation = field(closure, "valuation");
        sized["valuation"] = valuation.is_object()
                                 ? compact_fields(valuation, {"currency", "cost", "proceeds", "profit", "bps",
                                                              "snapshot_skew_ms", "window_oldest_ms"})
                                 : Json(nullptr);
        preview_reasons(sized, closure, closure_path);
        brief["closure"] = std::move(sized);
    }
    return brief;
}

Json mixed_capacity_preview(const Json &value) {
    auto brief = compact_fields(value, {"budget_quote", "report_quote", "scope", "as_of_ms"});
    brief["model"] = "prefunded_joint_native_fx";
    brief["net_profit_basis"] = "after_trading_fees_and_fx";
    brief["evidence"] = locator(mixed_path);
    if (field(value, "comparison").is_object())
        brief["comparison_evidence"] = locator(mixed_path + "/comparison");
    // Unscoped receipts also carry the existing direct and cross-quote previews.
    const size_t row_limit = field(value, "scope") == "korea_overseas" ? 2 : 1;
    for (const auto key : {"allocation_at_target", "allocation"})
        brief[key] = mixed_allocation_preview(field(value, key), mixed_path + "/" + key, field(value, "report_quote"),
                                              row_limit);
    const auto &candidate = field(value, "rebalance_candidate");
    if (candidate.is_object()) {
        auto compact = compact_fields(candidate, {"status", "reason", "buy_debit_quote", "all_in_buy_debit_quote",
                                                  "unused_budget_quote", "uses_full_cycle_budget", "profit",
                                                  "execution_resized_for_fees", "resize_reason"});
        const auto pointer = mixed_path + "/rebalance_candidate";
        compact["evidence"] = locator(pointer);
        if (field(candidate, "allocation").is_object())
            compact["allocation_evidence"] = locator(pointer + "/allocation");
        const auto &search = field(candidate, "search");
        if (search.is_object()) {
            auto counts = compact_fields(search, {"eligible_direction_variants", "retained_plans_considered",
                                                 "closure_evaluations", "headroom_attempts", "truncated"});
            counts["evidence"] = locator(pointer + "/search");
            compact["search"] = std::move(counts);
        }
        brief["rebalance_candidate"] = std::move(compact);
    }
    const auto &coverage = field(value, "coverage");
    if (coverage.is_object()) {
        const auto pointer = mixed_path + "/coverage";
        auto summary = compact_fields(coverage, {"korean_asset_books", "overseas_asset_books", "fx_books",
                                                 "usable_korean_asset_books", "usable_overseas_asset_books",
                                                 "usable_fx_books"});
        summary["search_limits"] = compact_fields(field(coverage, "search_limits"),
                                                  {"truncated", "asset_books_omitted", "directions_omitted",
                                                   "fx_alternatives_omitted", "tranche_limit_reached",
                                                   "quote_limit_reached", "conversion_limit_reached"});
        for (const auto key : {"exclusions", "combined_exclusions"}) {
            const auto &exclusions = field(coverage, key);
            if (!exclusions.is_object())
                continue;
            auto reasons = Json::object();
            for (auto it = exclusions.begin(); it != exclusions.end() && reasons.size() < 6; ++it)
                if (it.key().size() <= 64 && it.value().is_number_integer())
                    reasons[it.key()] = it.value();
            summary[key] = std::move(reasons);
            summary[string(key) + "_count"] = exclusions.size();
        }
        preview_rows(summary, coverage, "korean_venues", pointer, 3, [](const Json &row) {
            return compact_fields(row, {"venue", "status", "asset_books", "fx_books",
                                        "usable_asset_books", "usable_fx_books"});
        });
        summary["evidence"] = locator(pointer);
        brief["coverage"] = std::move(summary);
    }
    return brief;
}

Json preview(const Json &route, size_t line) {
    const auto &adjusted = field(field(route, "reporting"), "fee_adjusted");
    const auto &rebalance = field(route, "rebalance");
    return {{"line", line},
            {"buy", short_value(field(field(route, "buy"), "venue"))},
            {"sell", short_value(field(field(route, "sell"), "venue"))},
            {"buy_fee_bps", short_value(field(field(route, "buy"), "fee_bps"))},
            {"sell_fee_bps", short_value(field(field(route, "sell"), "fee_bps"))},
            {"buy_taker_basis", short_value(field(field(route, "buy"), "taker_basis"))},
            {"sell_taker_basis", short_value(field(field(route, "sell"), "taker_basis"))},
            {"pricing", short_value(field(adjusted, "status"))},
            {"profit_after_trading_fees", short_value(field(adjusted, "profit"))},
            {"bps", short_value(field(adjusted, "bps"))},
            {"rebalance", short_value(field(rebalance, "status"))},
            {"rebalance_reason", short_value(field(rebalance, "reason"))},
            {"rebalance_profit", short_value(field(field(rebalance, "valuation"), "profit"))},
            {"rebalance_currency", short_value(field(rebalance, "return_currency"))}};
}
string escaped(const string &key) {
    return (Json::json_pointer() / key).to_string();
}

Json regional_fx_preview(const Json &capture) {
    const string pointer = "/acquisition/regional_fx";
    auto brief = compact_fields(capture, {"status", "second_wave_started_at_ms", "first_wave_clock_compatible_pairs",
                                          "final_clock_compatible_pairs"});
    const auto &streams = field(capture, "streams");
    if (!streams.is_array())
        return brief;
    const auto used = std::ranges::find_if(streams, [](const Json &row) { return field(row, "selected") == true; });
    const auto first = used == streams.end() ? streams.begin() : used;
    const auto second = !streams.empty() && first == streams.begin() ? first + 1 : streams.begin();
    auto rows = Json::array();
    for (const auto &item : {first, second}) {
        if (item == streams.end())
            continue;
        const auto &row = *item;
        auto stream = compact_fields(row, {"venue", "market", "status", "selected"});
        const auto &book = field(row, "book");
        if (book.is_object()) {
            stream["book"] = compact_fields(book, {"source_transport", "wave", "window_oldest_ms"});
            const auto &venue = field(row, "venue_index");
            const auto &market = field(row, "market_index");
            if (venue.is_number_unsigned() && market.is_number_unsigned())
                stream["book_evidence"] = locator("/venues/" + venue.dump() + "/markets/" + market.dump() + "/book");
        }
        stream["evidence"] = locator(pointer + "/streams/" + std::to_string(item - streams.begin()));
        rows.push_back(std::move(stream));
    }
    brief["streams"] = std::move(rows);
    brief["streams_count"] = streams.size();
    brief["streams_evidence"] = locator(pointer + "/streams");
    return brief;
}

Json coinone_wallet_preview(const Json &report) {
    const auto &venues = field(report, "venues");
    const auto venue = std::ranges::find_if(venues, [](const Json &row) { return field(row, "venue") == "coinone"; });
    if (!venues.is_array() || venue == venues.end())
        return nullptr;
    const auto &funding = field(*venue, "funding_by_asset");
    const auto pointer = "/venues/" + std::to_string(venue - venues.begin()) + "/funding_by_asset";
    const auto as_of = field(report, "as_of_ms").get<Millis>();
    const auto &max_age = field(field(report, "route_research"), "max_funding_age_ms");
    auto assets = Json::object();
    for (const auto key : {"asset", "report_quote"}) {
        const auto &currency = field(report, key);
        if (!currency.is_string())
            continue;
        const auto &asset = currency.get_ref<const string &>();
        const auto &funds = field(funding, asset.c_str());
        if (!funds.is_object())
            continue;
        const auto &observation = field(funds, "network_observation");
        if (!observation.is_object() && field(funds, "status") == "reported")
            continue;
        auto row = compact_fields(observation.is_object() ? observation : funds,
                                  {"status", "source", "checked_at_ms", "source_response_at_ms",
                                   "deposit_terms", "withdrawal_terms", "error"});
        row.update(compact_fields(funds, {"source_state_updated_at_ms", "oldest_source_observation_ms"}));
        row["scope"] = "public_network_metadata";
        const auto timing = detail::regional_wallet_timing(funds, asset, as_of,
                                                           max_age.is_number_integer() ? max_age.get<Millis>() : -1);
        if (timing.age_ms)
            row["age_at_capture_ms"] = *timing.age_ms;
        if (!timing.issue.empty())
            row["direction_evidence_issue"] = timing.issue;
        const auto &networks = field(funds, "networks");
        if (networks.is_array() && !networks.empty()) {
            auto network = compact_fields(networks.front(), {"network", "chain_id", "deposit", "withdrawal",
                                                             "deposit_asset_status_conflict", "withdrawal_asset_status_conflict"});
            if (!timing.issue.empty() || field(network, "deposit_asset_status_conflict") == true)
                network["deposit"] = nullptr;
            if (!timing.issue.empty() || field(network, "withdrawal_asset_status_conflict") == true)
                network["withdrawal"] = nullptr;
            row["network"] = std::move(network);
        }
        row["evidence"] = locator(pointer + escaped(asset));
        assets[asset] = std::move(row);
    }
    return assets.empty() ? Json(nullptr) : assets;
}

Json coinone_transfer_preview(const Json &mixed) {
    const auto &candidate = field(mixed, "rebalance_candidate");
    for (const auto &[plan, path] : {std::pair{&field(mixed, "allocation_at_target"), "/allocation_at_target"},
                                     std::pair{&field(candidate, "allocation"), "/rebalance_candidate/allocation"},
                                     std::pair{&field(mixed, "allocation"), "/allocation"}}) {
        const auto &closure = field(*plan, "closure");
        auto result = Json::array();
        for (const auto kind : {"base_transfers", "return_transfers"}) {
            const auto &legs = field(closure, kind);
            const auto transfer = std::ranges::find_if(legs, [](const Json &leg) {
                return field(leg, "withdrawal_venue") == "coinone" || field(leg, "deposit_venue") == "coinone";
            });
            if (!legs.is_array() || transfer == legs.end())
                continue;
            auto row = compact_fields(*transfer, {"asset", "withdrawal_venue", "deposit_venue", "status",
                                                   "chain_direction_evidence", "token_identity_evidence"});
            const auto &reasons = field(*transfer, "reasons");
            if (reasons.is_array() && !reasons.empty()) {
                auto preview = Json::array();
                const auto fee_gap = std::ranges::find(reasons, Json("withdrawal_fee_requires_private_evidence"));
                if (fee_gap != reasons.end())
                    preview.push_back(*fee_gap);
                for (auto reason = reasons.begin(); reason != reasons.end() && preview.size() < 3; ++reason)
                    if (reason != fee_gap)
                        preview.push_back(short_value(*reason));
                row["reasons"] = std::move(preview);
            }
            row["evidence"] = locator(mixed_path + path + "/closure/" + kind + "/" +
                                      std::to_string(transfer - legs.begin()));
            result.push_back(std::move(row));
        }
        if (!result.empty())
            return result;
    }
    return nullptr;
}

template <class Gap> void write_mixed_gaps(const Json &mixed, Gap gap) {
    const auto emit = [&](const string &scope, const Json &reason, const string &pointer) {
        if (reason.is_string() && reason != "")
            gap(scope, reason, pointer);
    };
    const auto reasons = [&](const string &scope, const Json &row, const string &pointer) {
        emit(scope, field(row, "reason"), pointer + "/reason");
        const auto &items = field(row, "reasons");
        for (size_t i = 0; items.is_array() && i < items.size(); ++i)
            emit(scope, items[i], pointer + "/reasons/" + std::to_string(i));
    };
    const auto allocation = [&](const Json &plan, const string &pointer, const string &scope) {
        reasons(scope, plan, pointer);
        const auto &closure = field(plan, "closure");
        const auto closure_path = pointer + "/closure";
        const auto closure_scope = scope + "/closure";
        reasons(closure_scope, closure, closure_path);
        for (const auto key : {"account", "opening_inventory"})
            reasons(closure_scope, field(closure, key), closure_path + "/" + key);
        if (field(closure, "fits_buy_budget") == false)
            gap(closure_scope, "replacement_buy_budget_exceeded", closure_path + "/fits_buy_budget");
        if (field(closure, "inventory_restored") == false)
            gap(closure_scope, "inventory_not_restored", closure_path + "/inventory_restored");
        for (const auto leg : {"base_transfers", "return_transfers", "replacement_orders"}) {
            const auto &items = field(closure, leg);
            for (size_t i = 0; items.is_array() && i < items.size(); ++i) {
                const auto &item = items[i];
                const auto leg_path = closure_path + "/" + leg + "/" + std::to_string(i);
                reasons(closure_scope, item, leg_path);
                const auto &candidates = field(item, "candidates");
                for (size_t j = 0; candidates.is_array() && j < candidates.size(); ++j)
                    if (field(candidates[j], "status") != "confirmed")
                        reasons(closure_scope, candidates[j], leg_path + "/candidates/" + std::to_string(j));
            }
        }
    };
    for (const auto key : {"allocation_at_target", "allocation"})
        allocation(field(mixed, key), mixed_path + "/" + key, "mixed_capacity/" + string(key));
    const auto &candidate = field(mixed, "rebalance_candidate");
    const auto candidate_path = mixed_path + "/rebalance_candidate";
    reasons("mixed_capacity/rebalance_candidate", candidate, candidate_path);
    allocation(field(candidate, "allocation"), candidate_path + "/allocation", "mixed_capacity/rebalance_candidate");
    if (field(field(candidate, "search"), "truncated") == true)
        gap("mixed_capacity/rebalance_candidate", "rebalance_search_truncated", candidate_path + "/search/truncated");
    const auto &coverage = field(mixed, "coverage");
    const auto &books = field(coverage, "books");
    for (size_t i = 0; books.is_array() && i < books.size(); ++i) {
        const auto &book = books[i];
        const auto pointer = mixed_path + "/coverage/books/" + std::to_string(i);
        if (field(book, "reason").is_string())
            reasons("mixed_capacity/book", book, pointer);
        else if (field(book, "quality") != "usable")
            emit("mixed_capacity/book", field(book, "quality"), pointer + "/quality");
    }
    for (const auto key : {"exclusions", "combined_exclusions"}) {
        const auto &exclusions = field(coverage, key);
        for (auto it = exclusions.begin(); exclusions.is_object() && it != exclusions.end(); ++it)
            if (it.key() != "market_scope" && it.value().is_number_integer() && it.value() > 0)
                gap("mixed_capacity/coverage", it.key(), mixed_path + "/coverage/" + key + escaped(it.key()));
    }
    if (field(field(coverage, "search_limits"), "truncated") == true)
        gap("mixed_capacity/coverage", "bounded_search_truncated", mixed_path + "/coverage/search_limits/truncated");
}

template <class Gap> void write_budget_gaps(const Json &research, Gap gap) {
    auto reason = [&](const string &scope, const Json &row, const string &pointer,
                      const char *key = "reason") {
        const auto &value = field(row, key);
        if (value.is_string() && value != "")
            gap(scope, value, pointer + "/" + key);
    };
    const auto &capacity = field(research, "capacity");
    const auto &quality = field(capacity, "book_quality");
    for (size_t i = 0; i < quality.size(); ++i) {
        const auto &book = quality[i];
        const auto pointer = capacity_path + "/book_quality/" + std::to_string(i);
        if (field(book, "reason").is_string())
            reason("capacity/book", book, pointer);
        else if (field(book, "quality") != "usable")
            reason("capacity/book", book, pointer, "quality");
    }
    const auto &direct = field(capacity, "routes");
    for (size_t i = 0; i < direct.size(); ++i) {
        const auto &row = direct[i];
        const auto pointer = capacity_path + "/routes/" + std::to_string(i);
        reason("capacity/route", row, pointer);
        for (const auto key : {"target_fill", "profitable_capacity"}) {
            const auto &fill = field(row, key);
            if (field(fill, "reason") != field(row, "reason"))
                reason("capacity/route", fill, pointer + "/" + key);
        }
    }
    for (const auto key : {"allocation", "allocation_at_target"})
        reason("capacity/" + string(key), field(capacity, key), capacity_path + "/" + key);

    const auto &cross = field(research, "cross_quote_capacity");
    const auto &directions = field(cross, "directions");
    for (size_t i = 0; i < directions.size(); ++i) {
        const auto &row = directions[i];
        const auto pointer = cross_quote_path + "/directions/" + std::to_string(i);
        reason("cross_quote_capacity/direction", row, pointer);
        for (const auto key : {"buy", "sell"}) {
            const auto &leg = field(row, key);
            if (field(leg, "quality") != "usable")
                reason("cross_quote_capacity/direction", leg, pointer + "/" + key, "quality");
        }
        const auto &valuation = field(row, "valuation");
        const auto valuation_pointer = pointer + "/valuation";
        if (field(valuation, "reason") != field(row, "reason"))
            reason("cross_quote_capacity/direction", valuation, valuation_pointer);
        for (const auto key : {"buy_conversion", "sell_conversion"})
            reason("cross_quote_capacity/direction", field(valuation, key), valuation_pointer + "/" + key);
    }
    const auto &coverage = field(cross, "coverage");
    const auto pointer = cross_quote_path + "/coverage/";
    for (const auto &[key, limit] :
         {std::pair{"directions_omitted", "direction_limit"},
          std::pair{"directions_with_omitted_conversion_alternatives", "conversion_alternative_limit"}}) {
        const auto &omitted = field(coverage, key);
        if (omitted.is_number_integer() && omitted > 0)
            gap("cross_quote_capacity", limit, pointer + key);
    }
    write_mixed_gaps(field(research, "mixed_capacity"), gap);
}

// Each gap locates the exact supporting field or the object where evidence is absent.
void write_gaps(const Json &report, std::ostream &out, size_t &count) {
    auto gap = [&](const string &scope, const Json &reason, const string &pointer) {
        out << Json{{"event", "missing"},
                    {"scope", scope},
                    {"reason", short_value(reason)},
                    {"pointer", pointer}}
            << '\n';
        ++count;
    };
    const auto &venues = report.at("venues");
    for (size_t i = 0; i < venues.size(); ++i) {
        const auto &v = venues[i];
        const auto prefix = "/venues/" + std::to_string(i);
        const auto id = v.at("venue").get<string>();
        if (v.at("listed") == nullptr)
            gap(id, "listing_unknown", prefix + "/listed");
        if (v.contains("route_spot_listed") && v.at("route_spot_listed") != true)
            gap(id, v.at("route_spot_listed").is_null() ? "route_listing_unknown" : "no_matching_spot_market",
                prefix + "/route_spot_listed");
        if (v.at("catalog_complete") != true)
            gap(id, "incomplete_catalog", prefix + "/catalog_complete");
        if (v.at("markets_omitted") != 0)
            gap(id, "market_limit", prefix + "/markets_omitted");
        for (size_t j = 0; j < v.at("errors").size(); ++j)
            gap(id, field(v.at("errors")[j], "message"), prefix + "/errors/" + std::to_string(j));
        for (size_t j = 0; j < v.at("markets").size(); ++j) {
            const auto &m = v.at("markets")[j];
            if (field(m, "book").is_null())
                gap(id, "book_missing", prefix + "/markets/" + std::to_string(j));
        }
        if (field(v, "funding_by_asset").empty())
            gap(id, "transfer_evidence_unavailable", prefix + "/funding_by_asset");
        for (const auto &[asset, funds] : field(v, "funding_by_asset").items()) {
            const auto path = prefix + "/funding_by_asset" + escaped(asset);
            if (field(funds, "status") != "reported")
                gap(id + "/" + asset, field(funds, "status"), path);
            const auto &observation = field(funds, "network_observation");
            if (const auto &status = field(observation, "status"); status.is_string() && status != "reported")
                gap(id + "/" + asset + "/network", status, path + "/network_observation/status");
            for (const auto term : {"deposit_terms", "withdrawal_terms"})
                if (field(observation, term) == "unverified_or_conflicting")
                    gap(id + "/" + asset + "/network", string(term) + "_unverified_or_conflicting",
                        path + "/network_observation/" + term);
            const auto &networks = field(funds, "networks");
            for (size_t j = 0; j < networks.size(); ++j)
                for (auto dir : {"deposit", "withdrawal"})
                    if (!field(networks[j], dir).is_boolean())
                        gap(id + "/" + asset, string(dir) + "_unknown",
                            path + "/networks/" + std::to_string(j) + "/" + dir);
        }
    }
    size_t i = 0;
    for (const auto &route : rows(report)) {
        const string scope = field(field(route, "buy"), "venue").get<string>() + "->" +
                             field(field(route, "sell"), "venue").get<string>();
        const string prefix = "/route_research/routes/" + std::to_string(i++);
        for (const auto path :
             {"/execution", "/reporting/gross", "/reporting/fee_adjusted", "/rebalance",
              "/reporting/fee_adjusted/buy_conversion", "/reporting/fee_adjusted/sell_conversion"}) {
            const Json::json_pointer p(path);
            if (route.contains(p) && field(route.at(p), "reason").is_string())
                gap(scope, field(route.at(p), "reason"), prefix + path);
        }
        for (const auto leg : {"base_transfer", "return_transfer"}) {
            const auto &proof = field(field(route, "rebalance"), leg);
            if (!proof.is_object())
                continue;
            auto data = prefix + "/rebalance/" + leg;
            const auto &issues = field(proof, "reasons");
            if (field(proof, "status") != "confirmed" && issues.empty())
                gap(scope, field(proof, "status"), data);
            for (size_t j = 0; j < issues.size(); ++j)
                gap(scope, issues[j], data + "/reasons/" + std::to_string(j));
            const auto &candidates = field(proof, "candidates");
            for (size_t j = 0; j < candidates.size(); ++j) {
                const auto &candidate = candidates[j];
                if (field(candidate, "status") == "confirmed")
                    continue;
                const auto candidate_path = data + "/candidates/" + std::to_string(j);
                const auto &reasons = field(candidate, "reasons");
                for (size_t k = 0; k < reasons.size(); ++k)
                    gap(scope, reasons[k], candidate_path + "/reasons/" + std::to_string(k));
                if (reasons.empty() && field(candidate, "reason").is_string() && field(candidate, "reason") != "")
                    gap(scope, field(candidate, "reason"), candidate_path);
            }
        }
    }
    const auto &research = report.at("route_research");
    const auto &coverage = research.at("coverage");
    if (field(coverage, "complete_candidate_coverage") == false)
        gap("routes", "direction_limit", "/route_research/coverage");
    write_budget_gaps(research, gap);
}
} // namespace
Json archive_route_report(const Json &report, fs::path root) {
    root = store_root(std::move(root));
    fs::create_directories(root);
    auto pattern =
        (root / (".pending-" + std::to_string(report.at("as_of_ms").get<Millis>()) + "-XXXXXX")).string();
    if (!::mkdtemp(pattern.data()))
        throw std::runtime_error("could not create private route archive");
    const fs::path temp(pattern);
    const auto final = root / ("run-" + temp.filename().string().substr(9));
    size_t count = 0;
    try {
        write_indexed_snapshot(report, temp / "snapshot.json");
        auto routes_file = create(temp / "routes.ndjson");
        for (const auto &route : rows(report)) {
            auto line = route;
            line["event"] = "route";
            routes_file << line << '\n';
        }
        routes_file.close();
        auto gaps = create(temp / "missing.ndjson");
        write_gaps(report, gaps, count);
        gaps.close();
        auto meta = create(temp / "run.json");
        meta << Json{
            {"asset", report.at("asset")}, {"as_of_ms", report.at("as_of_ms")}, {"missing_records", count}};
        meta.close();
        if (fs::exists(final))
            throw std::runtime_error("route evidence name collision");
        fs::rename(temp, final);
    } catch (...) {
        std::error_code ignored;
        fs::remove_all(temp, ignored);
        throw;
    }
    return {{"path", (final / "snapshot.json").string()},
            {"routes_path", (final / "routes.ndjson").string()},
            {"missing_path", (final / "missing.ndjson").string()},
            {"missing_records", count}};
}
Json archive_scan_report(const Json &report, fs::path root) {
    root = store_root(std::move(root));
    fs::create_directories(root);
    auto pattern =
        (root / (".pending-" + std::to_string(report.at("as_of_ms").get<Millis>()) + "-XXXXXX")).string();
    if (!::mkdtemp(pattern.data()))
        throw std::runtime_error("could not create private scan archive");
    const fs::path temp(pattern);
    // Named apart from route runs, which carry files a scan does not have.
    const auto final = root / ("scan-" + temp.filename().string().substr(9));
    try {
        write_indexed_snapshot(report, temp / "snapshot.json");
        if (fs::exists(final))
            throw std::runtime_error("scan evidence name collision");
        fs::rename(temp, final);
    } catch (...) {
        std::error_code ignored;
        fs::remove_all(temp, ignored);
        throw;
    }
    return {{"path", (final / "snapshot.json").string()}};
}
Json route_decision_receipt(const Json &report, const Json &archive, Millis now, bool archived) {
    auto decision = detail::desk_decision(report, now);
    decision["schema_version"] = 1;
    decision["source"] = archived ? "archived_snapshot" : "market_snapshot";
    decision["archive"] = {{"path", archive.at("path")}};
    for (const auto key : {"line", "offset", "hash"})
        if (archive.contains(key))
            decision["archive"][key] = archive.at(key);
    return decision;
}

Json route_brief(const Json &report, const Json &archive) {
    const auto &research = report.at("route_research");
    const auto &mixed = field(research, "mixed_capacity");
    const auto &direct = field(research, "capacity");
    const auto &cross = field(research, "cross_quote_capacity");
    Json brief = {{"schema_version", 1},
                  {"asset", report.at("asset")},
                  {"size", report.at("size")},
                  {"report_quote", report.at("report_quote")},
                  {"account_eligibility", "unverified"},
                  {"as_of_ms", report.at("as_of_ms")},
                  {"acquisition", report.at("acquisition")},
                  {"route_count", rows(report).size()},
                  {"archive", archive}};
    if (field(mixed, "scope") == "korea_overseas") {
        const auto &fx = field(field(report, "acquisition"), "regional_fx");
        if (fx.is_object())
            brief["acquisition"]["regional_fx"] = regional_fx_preview(fx);
        auto wallet = coinone_wallet_preview(report);
        if (!wallet.is_null())
            brief["coinone_wallet"] = std::move(wallet);
        auto transfer = coinone_transfer_preview(mixed);
        if (!transfer.is_null())
            brief["coinone_public_transfers"] = std::move(transfer);
        Json fixed = {{"model", "prefunded_fixed_base_size"}, {"count", rows(report).size()},
                      {"evidence", locator("/route_research/routes")}};
        if (research.contains("coverage"))
            fixed["coverage_evidence"] = locator("/route_research/coverage");
        Json alternatives = {{"fixed_size", std::move(fixed)}};
        if (direct.is_object())
            alternatives["capacity"] = {{"model", "prefunded_direct"}, {"count", field(direct, "routes").size()},
                                        {"evidence", locator(capacity_path)}};
        if (cross.is_object())
            alternatives["cross_quote_capacity"] = {{"model", "prefunded_single_route_with_fx"},
                                                     {"count", field(cross, "directions").size()},
                                                     {"evidence", locator(cross_quote_path)}};
        brief["other_models_evidence"] = std::move(alternatives);
    } else {
        auto candidates = Json::array();
        for (size_t i = 0; i < std::min<size_t>(3, rows(report).size()); ++i)
            candidates.push_back(preview(rows(report)[i], i + 1));
        brief["first_routes"] = std::move(candidates);
        brief["route_coverage"] = field(research, "coverage");
        brief["ordering"] = "prefunded_fee_adjusted_bps_then_gross_bps";
        if (direct.is_object())
            brief["capacity"] = capacity_preview(direct);
        if (cross.is_object())
            brief["cross_quote_capacity"] = cross_quote_preview(cross);
        if (direct.is_object() || cross.is_object() || mixed.is_object())
            brief["first_routes_model"] = "prefunded_fixed_base_size";
    }
    if (mixed.is_object()) {
        brief["mixed_capacity"] = mixed_capacity_preview(mixed);
        brief["primary_capacity"] = "mixed_capacity";
    }
    if (direct.is_object() || cross.is_object() || mixed.is_object())
        brief["capacity_results_are_alternatives"] = true;
    if (report.contains("fee_provenance"))
        brief["fee_provenance_evidence"] = locator("/fee_provenance");
    return brief;
}
Json recent_research_gaps(const string &asset, int limit, fs::path root) {
    root = store_root(std::move(root));
    Json runs = Json::array();
    std::map<std::pair<Millis, fs::path>, Json> latest;
    if (limit < 1 || limit > 20)
        throw std::invalid_argument("gap run limit must be between 1 and 20");
    if (fs::is_directory(root)) {
        for (const auto &entry : fs::directory_iterator(root)) {
            auto name = entry.path().filename().string();
            if (!name.starts_with("run-") || entry.is_symlink() || !entry.is_directory())
                continue;
            const auto path = entry.path() / "run.json";
            if (fs::is_symlink(path) || !fs::is_regular_file(path))
                continue;
            std::ifstream meta(path);
            string payload(1025, '\0');
            meta.read(payload.data(), static_cast<std::streamsize>(payload.size()));
            if (!meta.eof() || meta.bad())
                continue;
            payload.resize(static_cast<size_t>(meta.gcount()));
            const auto m = Json::parse(payload, nullptr, false);
            if (!field(m, "asset").is_string() || m.at("asset").get_ref<const string &>().size() > 128 ||
                !field(m, "as_of_ms").is_number_integer() ||
                !field(m, "missing_records").is_number_unsigned() ||
                (!asset.empty() && m.at("asset") != asset))
                continue;
            latest[{m.at("as_of_ms").get<Millis>(), entry.path()}] = {
                {"as_of_ms", m.at("as_of_ms")},
                {"asset", m.at("asset")},
                {"missing_records", m.at("missing_records")}};
            if (latest.size() > static_cast<size_t>(limit))
                latest.erase(latest.begin());
        }
    }
    for (auto it = latest.rbegin(); it != latest.rend(); ++it) {
        const auto &path = it->first.second;
        auto m = it->second;
        m["missing_path"] = (path / "missing.ndjson").string();
        m["snapshot_path"] = (path / "snapshot.json").string();
        runs.push_back(std::move(m));
    }
    Json result = {{"schema_version", 1}, {"root", root.string()}, {"runs", std::move(runs)}};
    if (result.at("runs").empty())
        result["hint"] = "no run archives under this root";
    return result;
}
} // namespace arb
