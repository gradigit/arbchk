#include "opportunity.hpp"

#include "desk_decision.hpp"
#include <algorithm>
#include <limits>
#include <string_view>

namespace arb::detail {
namespace {

const Json &field(const Json &row, const char *key) {
    static const Json missing;
    const auto it = row.find(key);
    return it == row.end() ? missing : *it;
}

std::string_view view(const Json &value) {
    return value.is_string() ? std::string_view(value.get_ref<const string &>()) : std::string_view{};
}

bool digit(char c) {
    return c >= '0' && c <= '9';
}

bool letter(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

string ticker(const Json &value) {
    const auto s = view(value);
    if (s.size() > 128 || std::ranges::any_of(s, [](unsigned char c) {
            return c < 128 && !letter(c) && !digit(c) && std::string_view("._-()").find(c) == std::string_view::npos;
        }))
        return {};
    try {
        if (std::ranges::any_of(s, [](unsigned char c) { return c >= 128; }))
            static_cast<void>(value.dump());
    } catch (const Json::type_error &) {
        return {};
    }
    return string(s);
}

std::optional<Millis> nonnegative(const Json &value) {
    if (!value.is_number_integer() ||
        (value.is_number_unsigned() &&
         value.get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<Millis>::max())))
        return std::nullopt;
    const auto count = value.get<Millis>();
    return count >= 0 ? std::optional(count) : std::nullopt;
}

bool has_count(const Json &value) {
    return nonnegative(value).value_or(0) > 0;
}

// Published decimals can exceed the input mantissa limit after exact arithmetic.
std::optional<mpq_class> amount(const Json &value) {
    auto s = view(value);
    if (s.empty() || s.size() > 256)
        return std::nullopt;
    const bool negative = s.starts_with('-');
    if (negative)
        s.remove_prefix(1);
    const auto point = s.find('.');
    const auto whole = s.substr(0, point);
    const auto fraction = point == s.npos ? std::string_view{} : s.substr(point + 1);
    if (whole.empty() || (point != s.npos && fraction.empty()) ||
        !std::ranges::all_of(whole, digit) || !std::ranges::all_of(fraction, digit))
        return std::nullopt;
    const mpz_class numerator(string(negative ? "-" : "") + string(whole) + string(fraction), 10);
    mpz_class denominator;
    mpz_ui_pow_ui(denominator.get_mpz_t(), 10, fraction.size());
    mpq_class result(numerator, denominator);
    result.canonicalize();
    return result;
}

std::optional<mpq_class> budget_input(const Json &value) {
    const auto s = view(value);
    if (s.empty() || s.size() > 256)
        return std::nullopt;
    if (const auto fixed = amount(value))
        return fixed;
    try {
        return parse_decimal(string(s));
    } catch (const std::invalid_argument &) {
        return std::nullopt;
    }
}

std::optional<mpq_class> exact_profit(const Json &exact, const mpq_class &displayed) {
    const auto s = view(exact);
    if (s.empty() || s.size() > 256)
        return std::nullopt;
    const auto slash = s.find('/');
    auto numerator = s.substr(0, slash);
    const bool negative = numerator.starts_with('-');
    if (negative)
        numerator.remove_prefix(1);
    const auto denominator = slash == s.npos ? std::string_view("1") : s.substr(slash + 1);
    if (numerator.empty() || !std::ranges::all_of(numerator, digit) ||
        denominator.find_first_not_of('0') == s.npos || !std::ranges::all_of(denominator, digit))
        return std::nullopt;
    mpq_class profit(mpz_class(string(negative ? "-" : "") + string(numerator), 10),
                     mpz_class(string(denominator), 10));
    profit.canonicalize();
    return amount(Json(decimal_text(profit))) == displayed ? std::optional(profit) : std::nullopt;
}

Json archive_id(const Json &archive) {
    auto path = view(field(archive, "path"));
    constexpr std::string_view snapshot = "/snapshot.json";
    if (!path.ends_with(snapshot))
        return nullptr;
    path.remove_suffix(snapshot.size());
    const auto name = path.substr(path.find_last_of('/') + 1);
    if (!name.starts_with("run-"))
        return nullptr;
    const auto tail = name.substr(4);
    const auto dash = tail.find('-');
    if (dash == tail.npos || dash == 0 || dash > 19)
        return nullptr;
    const auto suffix = tail.substr(dash + 1);
    if (suffix.size() != 6 || !std::ranges::all_of(tail.substr(0, dash), digit) ||
        !std::ranges::all_of(suffix, [](char c) { return digit(c) || letter(c); }))
        return nullptr;
    return string(name);
}

bool acquisition_limited(const Json &snapshot, const Json &books) {
    const auto &acquisition = field(snapshot, "acquisition");
    const auto selected = nonnegative(field(acquisition, "markets_selected"));
    const auto received = nonnegative(field(acquisition, "books_received"));
    if (!selected || !received || *selected != *received ||
        has_count(field(acquisition, "unknown_listing_results")) || has_count(field(acquisition, "book_errors")))
        return true;
    const auto &venues = field(snapshot, "venues");
    if (!venues.is_array() || std::ranges::any_of(venues, [](const Json &venue) {
            return field(venue, "catalog_complete") != true || has_count(field(venue, "markets_omitted"));
        }))
        return true;
    const auto gap = [&](const char *total, const char *usable) {
        const auto count = nonnegative(field(books, total));
        return !count || count != nonnegative(field(books, usable));
    };
    return gap("korean_asset_books", "usable_korean_asset_books") ||
           gap("overseas_asset_books", "usable_overseas_asset_books") || gap("fx_books", "usable_fx_books");
}

Json coverage_gaps(const Json &snapshot, const Json &coverage) {
    const auto &acquisition = field(snapshot, "acquisition");
    const auto &quality = field(coverage, "book_quality");
    const auto &exclusions = field(coverage, "exclusions");
    const auto &combined = field(coverage, "combined_exclusions");
    Json gaps = Json::array();
    const auto &venues = field(snapshot, "venues");
    if (has_count(field(acquisition, "unknown_listing_results")) ||
        (venues.is_array() && std::ranges::any_of(venues, [](const Json &v) {
            return field(v, "catalog_complete") != true;
        })))
        gaps.push_back("listing_acquisition_incomplete");
    if (has_count(field(quality, "missing_fee")))
        gaps.push_back("trading_fees_unverified");
    if (has_count(field(acquisition, "book_errors")) || has_count(field(quality, "missing_book")))
        gaps.push_back("book_acquisition_failed");
    if (has_count(field(quality, "stale")) || has_count(field(quality, "clock_error")) ||
        has_count(field(exclusions, "clock_skew")) || has_count(field(combined, "combined_clock_skew")))
        gaps.push_back("books_stale_or_unsynchronized");
    if (has_count(field(exclusions, "missing_fx_market")) || has_count(field(exclusions, "no_usable_fx")) ||
        has_count(field(exclusions, "fx_currency_identity_or_settlement")))
        gaps.push_back("fx_unavailable");
    const auto &limits = field(coverage, "search_limits");
    if (field(limits, "truncated") == true)
        gaps.push_back("depth_search_limited");
    for (const auto *key : {"directions_omitted", "asset_books_omitted", "fx_alternatives_omitted"})
        if (has_count(field(limits, key)))
            gaps.push_back(key);
    return gaps;
}

bool known_fees(const Json &plan) {
    const auto &uses = field(plan, "book_uses");
    if (!uses.is_array())
        return false;
    bool buy = false, sell = false;
    for (const auto &use : uses) {
        const auto fee = amount(field(use, "fee_bps"));
        if (field(use, "status") != "priced" || !fee || *fee < 0 || *fee >= 10000)
            return false;
        if (field(use, "role") == "asset") {
            buy |= field(use, "side") == "buy";
            sell |= field(use, "side") == "sell";
        }
    }
    return buy && sell;
}

string venue(const Json &order) {
    const auto s = view(field(order, "venue"));
    return s.size() <= 32 && std::ranges::all_of(s, [](char c) {
               return letter(c) || digit(c) || c == '_' || c == '-';
           }) ? string(s) : string{};
}

string legs(const Json &plan) {
    const auto count = nonnegative(field(plan, "route_count")).value_or(0);
    if (count > 1)
        return std::to_string(count) + " routes";
    const auto &routes = field(plan, "routes");
    if (count != 1 || !routes.is_array() || routes.empty())
        return {};
    const auto buy = venue(field(routes.front(), "buy"));
    const auto sell = venue(field(routes.front(), "sell"));
    return buy.empty() || sell.empty() ? string{} : buy + " > " + sell;
}

Json observation_age(const Json &plan, const Json &capture, Millis now) {
    const auto captured = nonnegative(capture);
    if (!captured || *captured == 0 || *captured > now)
        return nullptr;
    const auto oldest = nonnegative(field(plan, "oldest_observation_ms")).value_or(*captured);
    return now - (oldest > 0 ? std::min(oldest, *captured) : *captured);
}

Json unavailable_trade(const char *reason, const char *status = "unavailable") {
    return {{"status", status}, {"current", false}, {"deployed_quote", nullptr}, {"profit_quote", nullptr},
            {"legs", ""}, {"age_ms", nullptr}, {"reason", reason}};
}

Json project_trade(const Json &decision, const Json &mixed, const Json &gaps, const mpq_class &budget, Millis now,
                   bool depth) {
    const auto &trade = field(decision, depth ? "profitable_marginal" : "target");
    const auto &plan = field(mixed, depth ? "allocation" : "allocation_at_target");
    auto row = unavailable_trade("no_qualified_fill");
    row["age_ms"] = observation_age(plan, field(decision, "as_of_ms"), now);
    row["legs"] = legs(plan);
    const auto freshness = view(field(trade, "freshness"));
    if (freshness != "current") {
        if (freshness == "expired" || freshness == "future")
            row["status"] = freshness;
        row["reason"] = freshness == "expired" ? "trade_evidence_expired"
                      : freshness == "future" ? "capture_in_future"
                                              : "trade_freshness_unknown";
        return row;
    }
    const auto status = view(field(trade, "status"));
    if (depth && status == "no_positive_fill_found") {
        row["status"] = status;
        row["reason"] = "no_positive_marginal_fill";
        return row;
    }
    if (status != "full" && status != "partial") {
        if (!gaps.empty())
            row["reason"] = gaps.front();
        return row;
    }
    const auto deployed = amount(field(trade, "buy_debit_quote"));
    const auto profit = amount(field(trade, "net_profit_quote"));
    if (!deployed || *deployed <= 0 || *deployed > budget || !profit || (depth && *profit <= 0) ||
        (status == "full" && *deployed != budget)) {
        row["reason"] = "incomplete_allocation";
        return row;
    }
    if (!known_fees(plan)) {
        row["reason"] = "trading_fees_unverified";
        return row;
    }
    row.update({{"status", status}, {"current", true}, {"deployed_quote", field(trade, "buy_debit_quote")},
                {"profit_quote", field(trade, "net_profit_quote")},
                {"reason", status == "partial" ? "partial_feasible_plan" : ""}});
    if (const auto exact = exact_profit(field(field(plan, "exact"), "profit"), *profit))
        row["profit_exact_quote"] = exact->get_str();
    return row;
}

string cycle_reason(const Json &cycle) {
    const auto reason = view(field(cycle, "reason"));
    for (const auto *code : {"no_retained_directions_with_wallet_observations",
                             "no_supported_candidate_after_recorded_desk_blocks",
                             "no_restored_inventory_within_budget_found", "incomplete_rebalance_evidence"})
        if (reason == code)
            return code;
    return "cycle_unavailable";
}

void project_cycle(Json &row, const Json &decision, const Json &candidate, const mpq_class &budget, Millis now) {
    const auto &cycle = field(decision, "rebalance");
    const auto &plan = field(candidate, "allocation");
    const auto status = view(field(cycle, "status"));
    const auto freshness = view(field(cycle, "freshness"));
    if (plan.is_object())
        row["cycle_age_ms"] = observation_age(plan, field(decision, "as_of_ms"), now);
    row["cycle_legs"] = legs(plan);
    if (freshness == "future") {
        row["cycle_status"] = "future";
        row["cycle_reason"] = "capture_in_future";
        return;
    }
    if (freshness == "expired" && (status == "historical" || status == "none_found")) {
        row["cycle_status"] = "historical";
        row["cycle_reason"] = "cycle_evidence_expired";
        return;
    }
    if (status == "none_found" && freshness == "current")
        row["cycle_status"] = "none_found";
    if (status != "desk_supported" && status != "public_supported") {
        row["cycle_reason"] = cycle_reason(cycle);
        return;
    }
    const auto deployed = amount(field(cycle, "all_in_buy_debit_quote"));
    const auto profit = amount(field(cycle, "profit_quote"));
    if (freshness != "current" || !deployed || *deployed <= 0 || *deployed > budget || !profit) {
        row["cycle_reason"] = "incomplete_rebalance_evidence";
        return;
    }
    if (!known_fees(plan)) {
        row["cycle_reason"] = "trading_fees_unverified";
        return;
    }
    row.update({{"cycle_status", status}, {"cycle_reason", ""}, {"cycle_current", true},
                {"cycle_deployed_quote", field(cycle, "all_in_buy_debit_quote")},
                {"cycle_profit_quote", field(cycle, "profit_quote")},
                {"cycle_full", field(candidate, "uses_full_cycle_budget") == true && *deployed == budget}});
    const auto &valuation = field(field(plan, "closure"), "valuation");
    if (const auto exact = exact_profit(field(field(valuation, "exact"), "profit"), *profit))
        row["cycle_profit_exact_quote"] = exact->get_str();
}

} // namespace

Json opportunity_row(const Json &event, const ScanOptions &options, Millis now, bool depth) {
    const auto asset = ticker(field(event, "asset"));
    const auto quote = ticker(Json(options.report_quote));
    const auto budget = options.budget ? budget_input(Json(*options.budget)) : std::nullopt;
    Json row = {{"asset", asset}, {"report_quote", quote},
                {"budget_quote", budget && *budget > 0 ? Json(decimal_text(*budget)) : Json(nullptr)},
                {"cycle_status", "unavailable"}, {"cycle_current", false},
                {"cycle_deployed_quote", nullptr}, {"cycle_profit_quote", nullptr}, {"cycle_legs", ""},
                {"cycle_full", false}, {"cycle_age_ms", nullptr}, {"cycle_reason", "cycle_unavailable"},
                {"as_of_ms", nullptr}, {"next_change_ms", nullptr}, {"limited", true}, {"coverage_gaps", Json::array()},
                {"archive_id", archive_id(field(event, "archive"))}};
    const auto unavailable = [&](const char *reason, const char *status = "unavailable") {
        auto trade = unavailable_trade(reason, status);
        row.update(trade);
        row["alternative"] = std::move(trade);
        return std::move(row);
    };
    if (field(event, "status") == "failed")
        return unavailable("capture_failed", "failed");
    const auto &snapshot = field(event, "snapshot");
    if (field(event, "event") != "route_report" || !snapshot.is_object())
        return unavailable("snapshot_unavailable");
    const auto decision = desk_decision(snapshot, now);
    const auto &mixed = field(field(snapshot, "route_research"), "mixed_capacity");
    if (!mixed.is_object())
        return unavailable("snapshot_unavailable");
    if (asset.empty() || field(snapshot, "asset") != asset || field(decision, "asset") != asset)
        return unavailable("asset_mismatch");
    if (quote.empty() || field(snapshot, "report_quote") != quote || field(decision, "reporting_quote") != quote)
        return unavailable("reporting_quote_mismatch");
    if (!budget || *budget <= 0 || amount(field(decision, "budget_quote")) != budget ||
        (snapshot.contains("budget") && budget_input(field(snapshot, "budget")) != budget))
        return unavailable("budget_mismatch");
    if (field(decision, "scope") != (options.korea_overseas ? "korea_overseas" : "all_venues"))
        return unavailable("scope_mismatch");

    row["as_of_ms"] = field(decision, "as_of_ms");
    row["next_change_ms"] = field(decision, "next_change_ms");
    const auto gaps = coverage_gaps(snapshot, field(mixed, "coverage"));
    row["coverage_gaps"] = gaps;
    row["limited"] = !gaps.empty() || acquisition_limited(snapshot, field(decision, "books")) ||
                     field(decision, "market_search_limited") == true ||
                     has_count(field(decision, "market_variants_omitted")) ||
                     field(field(decision, "rebalance"), "search_limited") == true;
    project_cycle(row, decision, field(mixed, "rebalance_candidate"), *budget, now);
    row.update(project_trade(decision, mixed, gaps, *budget, now, depth));
    auto alternative = project_trade(decision, mixed, gaps, *budget, now, !depth);
    alternative.erase("profit_exact_quote");
    row["alternative"] = std::move(alternative);
    return row;
}

Json rank_opportunities(Json rows, bool cycle, bool positive_only, bool full_only) {
    struct Ranked {
        Json row;
        string asset, quote;
        std::optional<mpq_class> budget, profit;
    };
    std::vector<Ranked> ranked;
    if (!rows.is_array())
        return Json::array();
    ranked.reserve(rows.size());
    for (auto &row : rows) {
        if (!row.is_object())
            continue;
        auto asset = ticker(field(row, "asset"));
        auto quote = ticker(field(row, "report_quote"));
        auto budget = amount(field(row, "budget_quote"));
        auto profit = amount(field(row, cycle ? "cycle_profit_quote" : "profit_quote"));
        const auto status = view(field(row, cycle ? "cycle_status" : "status"));
        const bool priced = cycle ? status == "desk_supported" || status == "public_supported"
                                  : status == "full" || status == "partial";
        if (!priced || field(row, cycle ? "cycle_current" : "current") != true || !budget || *budget <= 0 ||
            quote.empty() || asset.empty())
            profit.reset();
        if (profit) {
            const auto &exact_value = field(row, cycle ? "cycle_profit_exact_quote" : "profit_exact_quote");
            if (const auto exact = exact_profit(exact_value, *profit))
                profit = exact;
        }
        if ((positive_only && (!profit || *profit <= 0)) ||
            (full_only && (!profit || (cycle ? field(row, "cycle_full") != true : status != "full"))))
            continue;
        ranked.push_back({std::move(row), std::move(asset), std::move(quote), std::move(budget), std::move(profit)});
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const Ranked &a, const Ranked &b) {
        if (a.profit.has_value() != b.profit.has_value())
            return a.profit.has_value();
        if (a.profit) {
            if (a.quote != b.quote)
                return a.quote < b.quote;
            if (*a.budget != *b.budget)
                return *a.budget < *b.budget;
            if (*a.profit != *b.profit)
                return *a.profit > *b.profit;
        }
        return a.asset < b.asset;
    });
    auto result = Json::array();
    for (auto &entry : ranked)
        result.push_back(std::move(entry.row));
    return result;
}

} // namespace arb::detail
