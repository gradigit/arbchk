#include "../src/desk_decision.hpp"

#include <stdexcept>

namespace {
using namespace arb;
using namespace arb::detail;

void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

Json snapshot() {
    Json transfer = {{"asset", "BTC"}, {"withdrawal_venue", "coinone"}, {"deposit_venue", "gate"},
                     {"status", "unknown"}, {"reasons", {"deposit_fee_unverified", "network_minimum_unreported"}},
                     {"candidates", Json::array({{{"chain_id", "bitcoin"}}})},
                     {"max_age_ms", 60000}, {"deposit_evidence", {{"checked_at_ms", 99600}, {"source_response_at_ms", 99500}}},
                     {"withdrawal_evidence", {{"checked_at_ms", 99900}, {"oldest_source_observation_ms", 99100}}}};
    Json target = {{"status", "partial"}, {"reason", "partial_feasible_plan"}, {"route_count", 3},
                   {"buy_debit_quote", "118330.59468416"}, {"filled_base", "2.739095000"},
                   {"sell_proceeds_quote", "117773.629502576400"}, {"net_profit_quote", "-556.965181583600"},
                   {"unused_budget_quote", "881669.40531584"},
                   {"oldest_observation_ms", 99500}, {"valid_until_ms", 110000},
                   {"book_uses", Json::array({{{"role", "asset"}, {"venue", "coinone"}, {"side", "buy"},
                                              {"quantity_base", "2.739095"}, {"depth_available_base", "2.739095"},
                                              {"market_id", "KRW/BTC"}},
                                             {{"role", "fx"}, {"venue", "coinone"}, {"side", "sell"},
                                              {"quantity_base", "118330.59468416"},
                                              {"depth_available_base", "678483.62921882"}}})},
                   {"closure", {{"status", "unresolved"}, {"reason", "base_transfer_unknown"},
                                {"account", {{"status", "unknown"}}},
                                {"base_transfers", Json::array({std::move(transfer)})}}}};
    const Json marginal = {{"status", "no_positive_fill_found"}, {"reason", "no_positive_marginal_fill"},
                           {"filled_base", "0"}, {"buy_debit_quote", "0"}, {"sell_proceeds_quote", "0"},
                           {"net_profit_quote", "0"},
                           {"unused_budget_quote", "1000000"}, {"valid_until_ms", nullptr}};
    const Json rebalance = {{"status", "none_found"}, {"reason", "no_restored_inventory_within_budget_found"},
                            {"search", {{"truncated", true}, {"closure_evaluations", 8}, {"closure_evaluation_limit", 8}}}};
    Json mixed = {{"asset", "BTC"}, {"reporting_quote", "USDT"}, {"scope", "korea_overseas"},
                  {"budget_quote", "1000000"}, {"as_of_ms", 100000}, {"max_age_ms", 15000},
                  {"allocation_at_target", std::move(target)}, {"allocation", marginal},
                  {"rebalance_candidate", rebalance},
                  {"coverage", {{"korean_asset_books", 4}, {"usable_korean_asset_books", 1},
                                {"overseas_asset_books", 19}, {"usable_overseas_asset_books", 17},
                                {"fx_books", 2}, {"usable_fx_books", 1},
                                {"search_limits", {{"truncated", false}, {"direction_variants_considered", 34},
                                                  {"directions_omitted", 0}}}}}};
    return {{"route_research", {{"mixed_capacity", std::move(mixed)}, {"max_funding_age_ms", 60000}}},
            {"fee_bps_per_leg", "10.00"}, {"fee_provenance", {{"default_source", "cli"}}},
            {"venue_fee_bps", {{"example", "8"}}}};
}

Json &mixed(Json &report) {
    return report.at("route_research").at("mixed_capacity");
}

Json priced_cycle(bool desk, const char *pnl) {
    Json closure = {{"status", "priced"}, {"valid_until_ms", 108000}, {"inventory_restored", true},
                    {"fits_buy_budget", true}, {"desk_supported", desk}};
    if (desk) {
        closure["account"] = {{"status", "matched"}, {"expires_at_ms", 104000}};
        closure["opening_inventory"] = {{"status", "matched"}, {"expires_at_ms", 104500}};
        closure["desk_valid_until_ms"] = 104000;
    } else {
        closure["account"] = {{"status", "unknown"}, {"reasons", {"account_limits_not_supplied"}}};
    }
    return {{"status", desk ? "desk_supported" : "public_supported"}, {"all_in_buy_debit_quote", "1200.001"},
            {"profit", pnl}, {"unused_budget_quote", "998799.999"},
            {"allocation", {{"status", "partial"}, {"filled_base", "0.02000"}, {"valid_until_ms", 110000},
                                             {"closure", std::move(closure)}}}};
}

const Json &resolve(const Json &report, const Json &loc) {
    if (loc.at("line") != 1)
        throw std::runtime_error("snapshot locator must point to line 1");
    return report.at(Json::json_pointer(loc.at("pointer").get<string>()));
}

Json book_row(const char *venue, const char *role, const char *region, const char *quality, Millis at) {
    return {{"venue", venue}, {"market_id", "ABC"}, {"role", role}, {"region", region}, {"quality", quality},
            {"taker_basis", "confirmed"}, {"window_oldest_ms", at}, {"window_latest_ms", at}};
}

// A snapshot with books but no plan names what kept them from being priced.
void unpriced_snapshot_names_the_cause() {
    auto report = snapshot();
    auto &capacity = mixed(report);
    for (const auto *key : {"allocation_at_target", "allocation"})
        capacity[key] = {{"status", "unavailable"}, {"reason", "no_qualified_fill"}};
    capacity["rebalance_candidate"] = {{"status", "none_found"}, {"reason", "no_modeled_base_candidate"}};
    capacity["max_skew_ms"] = 2000;
    auto &coverage = capacity["coverage"];
    coverage["books"] = {book_row("bithumb", "asset", "korea", "usable", 95000),
                         book_row("bithumb", "fx", "korea", "usable", 99500),
                         book_row("gate", "asset", "overseas", "usable", 99600)};
    coverage["exclusions"] = {{"clock_skew", 2}, {"market_scope", 9}};
    const auto skewed = desk_decision(report, 100500).at("blocker");
    check(skewed.at("reason") == "clock_skew" && skewed.at("observed_skew_ms") == 4600 &&
              skewed.at("max_skew_ms") == 2000 && resolve(report, skewed.at("evidence")) == 2,
          "a clock gap is named with its size and limit");

    coverage["books"][0]["quality"] = "restricted";
    coverage["books"][0]["taker_basis"] = "assumed";
    const auto strict = desk_decision(report, 100500).at("blocker");
    check(strict.at("kind") == "market" && strict.at("reason") == "restricted" && strict.at("venue") == "bithumb" &&
              strict.at("action") == "Drop --require-confirmed-taker to price bithumb ABC" &&
              resolve(report, strict.at("evidence")) == "restricted",
          "a book left out by the strict option is named");
    coverage["books"][0]["taker_basis"] = "unavailable";
    check(desk_decision(report, 100500).at("blocker").at("action") == "Wait for bithumb ABC to take taker orders",
          "a published restriction is not described as an option");
    coverage["books"][0].erase("taker_basis");
    check(desk_decision(report, 100500).at("blocker").at("action") == "Check whether bithumb ABC takes taker orders",
          "an older capture does not claim a published restriction");

    coverage["books"].erase(0);
    check(desk_decision(report, 100500).at("blocker").at("reason") == "missing_asset_book", "a missing side is named");
    const auto expired = desk_decision(report, 200000);
    check(expired.at("blocker").at("kind") == "snapshot" &&
              expired.at("captured_blocker").at("reason") == "missing_asset_book",
          "an expired snapshot still asks for a refresh first");
    coverage.erase("books");
    check(desk_decision(report, 100500).at("blocker").is_null(), "an older capture without book rows stays unknown");
}
} // namespace

void test_desk_decision() {
    unpriced_snapshot_names_the_cause();
    auto report = snapshot();
    auto decision = desk_decision(report, 105000);
    check(decision.at("status") == "current" && decision.at("budget_quote") == "1000000" &&
          decision.at("fees").at("default_bps_per_leg") == "10.00" &&
          decision.at("fees").at("has_venue_overrides") == true, "expected current budget and exact fee metadata");
    const auto &target = decision.at("target");
    check(target.at("status") == "partial" && target.at("filled_base") == "2.739095000" &&
          target.at("buy_debit_quote") == "118330.59468416" && target.at("sell_proceeds_quote") == "117773.629502576400" &&
          target.at("net_profit_quote") == "-556.965181583600",
          "partial target must preserve original units, debit, sale proceeds and negative trading P&L");
    check(decision.at("profitable_marginal").at("status") == "no_positive_fill_found" &&
          decision.at("rebalance").at("status") == "none_found" &&
          decision.at("rebalance").at("filled_base").is_null() && decision.at("rebalance").at("unused_budget_quote").is_null() &&
          decision.at("rebalance").at("closure_status") == "unresolved" &&
          decision.at("rebalance").at("funding_valid_until_ms") == 159100 &&
          decision.at("rebalance").at("search_limited") == true && decision.at("market_search_limited") == false,
          "cycle proof, search truncation and source observation clock are separate from trading");
    check(decision.at("blocker").at("action") == "Verify gate BTC deposit fee on bitcoin" &&
          resolve(report, decision.at("blocker").at("evidence")) == "deposit_fee_unverified" &&
          resolve(report, decision.at("capacity_limit").at("evidence")).at("market_id") == "KRW/BTC" &&
          resolve(report, decision.at("locators").at("target")).at("net_profit_quote") == "-556.965181583600",
          "exact transfer blocker, shared depth and target archive locators");
    check(desk_decision_next_change(decision) == 110001 && desk_decision(report, 110000) == decision,
          "presentation should be stable until the first inclusive book deadline passes");
    check(decision.dump().size() < 3500 && decision.at("books").at("usable_korean_asset_books") == 1 &&
          decision.at("books").at("korean_asset_books") == 4 &&
          resolve(report, decision.at("locators").at("coverage")) == mixed(report).at("coverage"),
          "decision should expose compact regional coverage with an exact locator");
    auto global = report;
    mixed(global)["scope"] = "all_venues";
    auto global_decision = desk_decision(global, 105000);
    const auto &global_books = global_decision.at("books");
    check(global_books.at("asset_books") == 23 && global_books.at("usable_asset_books") == 18 &&
          global_books.at("fx_books") == 2 && global_books.at("usable_fx_books") == 1 &&
          global_books.at("korean_asset_books") == 4 && global_decision.at("target") == target &&
          resolve(global, global_decision.at("locators").at("coverage")) == mixed(global).at("coverage"),
          "global decision must aggregate all selected asset books and preserve FX counts, evidence and pricing");
    auto &global_coverage = mixed(global)["coverage"];
    global_coverage.erase("usable_korean_asset_books");
    global_coverage["fx_books"] = 0;
    global_coverage["usable_fx_books"] = 0;
    auto partial_books = desk_decision(global, 105000).at("books");
    check(partial_books.at("asset_books") == 23 && !partial_books.contains("usable_asset_books") &&
          partial_books.at("fx_books") == 0 && partial_books.at("usable_fx_books") == 0,
          "global coverage must distinguish unknown asset coverage from documented zero FX coverage");
    auto stale = desk_decision(report, 110001);
    check(stale.at("status") == "expired" && stale.at("blocker").at("kind") == "snapshot" &&
          resolve(report, stale.at("captured_blocker").at("evidence")) == "deposit_fee_unverified" &&
          stale.at("rebalance").at("funding_freshness") == "current", "a stale target is historical");
    check(desk_decision(report, 99000).at("status") == "future" &&
          desk_decision_next_change(desk_decision(report, 99000)) == 100000, "future capture must wait until captured");

    for (const auto &bad : {Json(nullptr), Json(0), Json(-1), Json(100001), Json("invalid")}) {
        auto incomplete = snapshot();
        auto &leg = mixed(incomplete)["allocation_at_target"]["closure"]["base_transfers"][0];
        leg["deposit_evidence"]["checked_at_ms"] = bad;
        const auto proof = desk_decision(incomplete, 105000).at("rebalance");
        check(proof.at("funding_freshness") == "unknown" && proof.at("funding_valid_until_ms").is_null(),
              "a fresh withdrawal cannot mask a missing, invalid or future deposit clock");
    }
    auto clocks = snapshot();
    auto &leg = mixed(clocks)["allocation_at_target"]["closure"]["base_transfers"][0];
    leg["max_age_ms"] = 0;
    check(desk_decision(clocks, 105000).at("rebalance").at("funding_freshness") == "expired",
          "an explicit zero age cannot inherit the default");
    leg["max_age_ms"] = 60000;
    leg["selected"]["deposit_fee_schedule"] = {{"checked_at_ms", 99999}, {"source_response_at_ms", 100001}};
    auto cycle = priced_cycle(true, "1");
    cycle["allocation"]["closure"]["return_transfers"] = Json::array({leg});
    mixed(clocks)["rebalance_candidate"] = cycle;
    const auto invalid_cycle = desk_decision(clocks, 105000).at("rebalance");
    check(invalid_cycle.at("funding_freshness") == "unknown" && invalid_cycle.at("status") == "unavailable" &&
          invalid_cycle.at("public_supported_at_capture") == false,
          "a future fee observation on a return leg cannot support a cycle");
    cycle["allocation"]["closure"]["return_transfers"][0]["selected"] = nullptr;
    cycle["allocation"]["closure"]["base_transfers"] = Json::object();
    mixed(clocks)["rebalance_candidate"] = cycle;
    check(desk_decision(clocks, 105000).at("rebalance").at("status") == "unavailable",
          "a malformed transfer list cannot inherit the other side's clocks");

    auto fee_report = snapshot();
    fee_report["fee_bps_per_leg"] = "1e1";
    check(desk_decision(fee_report, 105000).at("fees").at("default_bps_per_leg") == "10",
          "supported scientific fee rates are projected as exact fixed point");
    for (const auto invalid : {"1e+", "1e4"}) {
        fee_report["fee_bps_per_leg"] = invalid;
        check(desk_decision(fee_report, 105000).at("fees").at("default_bps_per_leg").is_null(),
              "malformed and out-of-range fee rates remain unverified");
    }

    auto ticker_report = snapshot();
    auto &ticker_mixed = mixed(ticker_report);
    auto &transfer_asset = ticker_mixed["allocation_at_target"]["closure"]["base_transfers"][0]["asset"];
    string long_ticker;
    for (size_t i = 0; i < 42; ++i)
        long_ticker += "币";
    long_ticker += "AB";
    ticker_mixed["asset"] = long_ticker;
    ticker_mixed["reporting_quote"] = long_ticker;
    transfer_asset = long_ticker;
    decision = desk_decision(ticker_report, 105000);
    check(long_ticker.size() == 128 && decision.at("asset") == long_ticker &&
          decision.at("reporting_quote") == long_ticker && decision.at("blocker").at("asset") == long_ticker,
          "the full CLI ticker byte limit applies to all projected ticker fields");
    ticker_mixed["asset"] = long_ticker + "C";
    ticker_mixed["reporting_quote"] = long_ticker + "C";
    transfer_asset = long_ticker + "C";
    decision = desk_decision(ticker_report, 105000);
    check(decision.at("asset") == "" && decision.at("reporting_quote") == "" && decision.at("blocker").is_null(),
          "tickers beyond the CLI byte limit remain excluded");

    auto &m = mixed(report);
    m["asset"] = "币安人生";
    m["allocation_at_target"]["book_uses"][0]["market_id"] = "币安人生USDT";
    decision = desk_decision(report, 105000);
    check(decision.at("asset") == "币安人生" && decision.at("capacity_limit").at("market_id") == "币安人生USDT",
          "valid UTF-8 asset and market identifiers must remain exact");
    m["asset"] = string(1, static_cast<char>(0xFF));
    m["scope"] = string(4096, 'x');
    decision = desk_decision(report, 105000);
    check(decision.at("asset") == "" && decision.at("scope") == "" && decision.dump().size() < 3500,
          "malformed UTF-8 and overlong metadata must leave valid bounded JSON");
    m["coverage"]["books"] = Json::array({{{"quality", "usable"}, {"window_oldest_ms", 94000}}});
    decision = desk_decision(report, 109001);
    check(decision.at("target").at("freshness") == "current" &&
          decision.at("profitable_marginal").at("freshness") == "expired" &&
          decision.at("blocker").at("kind") == "snapshot" &&
          decision.at("captured_blocker").at("reason") == "deposit_fee_unverified",
          "absence and search findings expire at the oldest covered usable book");
    m["allocation"] = m.at("allocation_at_target");
    m["allocation"]["net_profit_quote"] = "45.0100";
    m["allocation"]["buy_debit_quote"] = "1100.001";
    m["allocation"]["sell_proceeds_quote"] = "1145.0110";
    m["allocation"]["filled_base"] = "0.100000";
    decision = desk_decision(report, 105000);
    check(decision.at("profitable_marginal").at("status") == "partial" &&
          decision.at("profitable_marginal").at("net_profit_quote") == "45.0100" &&
          decision.at("profitable_marginal").at("sell_proceeds_quote") == "1145.0110" &&
          decision.at("target").at("net_profit_quote") == "-556.965181583600" &&
          decision.at("locators").at("closure").at("pointer") == "/route_research/mixed_capacity/allocation/closure",
          "profitable partial depth must be distinct and select its own closure");
    m["allocation"]["buy_debit_quote"] = nullptr;
    m["allocation_at_target"]["net_profit_quote"] = nullptr;
    decision = desk_decision(report, 105000);
    check(decision.at("target").at("status") == "unavailable" &&
          decision.at("target").at("net_profit_quote").is_null() &&
          decision.at("profitable_marginal").at("status") == "unavailable" &&
          decision.at("profitable_marginal").at("buy_debit_quote").is_null(),
          "missing costs or P&L must not become a numerical zero or supported fill");
    check(desk_decision(Json::array(), 105000).at("status") == "unavailable",
          "missing capacity remains safely unavailable");

    m["rebalance_candidate"] = priced_cycle(false, "0.00");
    decision = desk_decision(report, 101000);
    check(decision.at("rebalance").at("status") == "public_supported" &&
          decision.at("rebalance").at("profit_quote") == "0.00" &&
          decision.at("rebalance").at("filled_base") == "0.02000" && decision.at("target").at("filled_base") == "2.739095000" &&
          decision.at("rebalance").at("unused_budget_quote") == "998799.999" &&
          decision.at("rebalance").at("account_status") == "unknown" &&
          resolve(report, decision.at("blocker").at("evidence")) == "account_limits_not_supplied",
          "a breakeven candidate has a public model and still needs desk evidence");

    m["rebalance_candidate"] = priced_cycle(true, "-10.001");
    m["allocation_at_target"]["valid_until_ms"] = 103000;
    decision = desk_decision(report, 103999);
    check(decision.at("status") == "current" && decision.at("target").at("freshness") == "expired" &&
          decision.at("rebalance").at("status") == "desk_supported" &&
          decision.at("rebalance").at("profit_quote") == "-10.001" &&
          desk_decision_next_change(decision) == 104000 && decision.at("blocker").is_null(),
          "recorded desk proof does not guarantee profit and expires on its exclusive boundary");
    decision = desk_decision(report, 104000);
    check(decision.at("rebalance").at("status") == "public_supported" &&
          decision.at("rebalance").at("account_status") == "expired" &&
          decision.at("rebalance").at("opening_inventory_status") == "matched" &&
          decision.at("blocker").at("reason") == "desk_evidence_expired", "expired account proof falls back to public");
    check(desk_decision(report, 108001).at("rebalance").at("status") == "historical",
          "expired closure cannot remain public or desk supported");
    m["rebalance_candidate"]["profit"] = nullptr;
    check(desk_decision(report, 101000).at("rebalance").at("status") == "unavailable",
          "missing cycle P&L is unpriced, unlike exact breakeven");
}
