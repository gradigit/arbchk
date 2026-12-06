#include "../src/opportunity.hpp"

#include "arb/mixed_capacity.hpp"
#include <stdexcept>

namespace {
using namespace arb;
using namespace arb::detail;

void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

PriceInput book(const string &venue, const string &bid, const string &ask, const string &size) {
    PriceInput input{venue, venue, {"BTC-USDT", "BTC", "USDT", "spot", true}, {}};
    input.market.details["size_step"] = "1";
    input.book.bids = Json::array({{bid, size}});
    input.book.asks = Json::array({{ask, size}});
    input.book.transport.requested_ms = 99940;
    input.book.transport.received_ms = 99970;
    return input;
}

ScanOptions options(const string &budget) {
    ScanOptions opts;
    opts.asset = "ETH";
    opts.report_quote = "USDT";
    opts.budget = budget;
    opts.pricing.as_of = 100000;
    opts.pricing.max_age_ms = 1000;
    opts.pricing.max_skew_ms = 100;
    // All selected legs have fee evidence even without a default fee rate.
    opts.pricing.venue_fee_bps = {{"binance", "0"}, {"okx", "0"}, {"kraken", "0"}};
    return opts;
}

Json scan_event(const ScanOptions &opts, const std::vector<PriceInput> &inputs) {
    Json venues = Json::array();
    for (const auto &input : inputs)
        venues.push_back({{"venue", input.venue}, {"catalog_complete", true}, {"markets_omitted", 0}});
    auto mixed = price_mixed_capacity(inputs, opts.pricing, "BTC", opts.report_quote, *opts.budget, {},
                                      opts.korea_overseas);
    return {{"event", "route_report"},
            {"asset", "BTC"},
            {"archive", {{"path", "/private/user/token/run-100000-aB23xY/snapshot.json"}}},
            {"snapshot", {{"asset", "BTC"}, {"report_quote", opts.report_quote}, {"budget", *opts.budget},
                          {"fee_bps_per_leg", opts.pricing.fee_bps ? Json(*opts.pricing.fee_bps) : Json(nullptr)},
                          {"venue_fee_bps", opts.pricing.venue_fee_bps},
                          {"acquisition", {{"markets_selected", inputs.size()}, {"books_received", inputs.size()},
                                           {"book_errors", 0}, {"unknown_listing_results", 0}}},
                          {"venues", std::move(venues)},
                          {"route_research", {{"mixed_capacity", std::move(mixed)}, {"max_funding_age_ms", 500}}}}}};
}

Json &mixed(Json &event) {
    return event.at("snapshot").at("route_research").at("mixed_capacity");
}

Json with_cycle(Json event) {
    auto &report = mixed(event);
    auto allocation = report.at("allocation_at_target");
    allocation["oldest_observation_ms"] = 99920;
    allocation["valid_until_ms"] = 100900;
    allocation["routes"][0]["buy"]["venue"] = "kraken";
    const Json transfer = {{"withdrawal_evidence", {{"checked_at_ms", 99980}}},
                           {"deposit_evidence", {{"checked_at_ms", 99970}}}};
    allocation["closure"] = {{"status", "priced"}, {"valid_until_ms", 100600},
                             {"desk_supported", true}, {"desk_valid_until_ms", 100400},
                             {"inventory_restored", true}, {"fits_buy_budget", true},
                             {"base_transfers", Json::array({transfer})},
                             {"account", {{"status", "matched"}, {"expires_at_ms", 100300}}},
                             {"opening_inventory", {{"status", "matched"}, {"expires_at_ms", 100350}}}};
    report["rebalance_candidate"] = {{"status", "desk_supported"}, {"profit", "8"},
                                     {"all_in_buy_debit_quote", "100"}, {"uses_full_cycle_budget", true},
                                     {"allocation", std::move(allocation)},
                                     {"search", {{"truncated", true}}}};
    return event;
}

Json scored_as(Json row, const string &asset, const string &pnl) {
    row["asset"] = asset;
    row["profit_quote"] = pnl;
    row.erase("profit_exact_quote");
    return row;
}

std::vector<string> assets(const Json &rows) {
    std::vector<string> ids;
    for (const auto &row : rows)
        ids.push_back(row.at("asset").get<string>());
    return ids;
}

} // namespace

void test_opportunity() {
    const auto opts = options("1e2");
    const std::vector<PriceInput> direct = {book("binance", "8", "10", "10"), book("okx", "11", "13", "10")};
    const auto event = scan_event(opts, direct);
    const auto full = opportunity_row(event, opts, 100100);
    check(full.at("status") == "full" && full.at("current") == true && full.at("asset") == "BTC" &&
              full.at("profit_quote") == "10" && full.at("deployed_quote") == "100" && full.at("budget_quote") == "100" &&
              full.at("legs") == "binance > okx" && full.at("age_ms") == 160 && full.at("next_change_ms") == 100941 &&
              full.at("limited") == false && full.at("archive_id") == "run-100000-aB23xY" &&
              full.dump().find("/private") == string::npos && full.dump().size() < 1300,
          "current full reports use the event asset, exact target allocation and only compact archive metadata");

    const auto partial_opts = options("1000");
    auto partial_event = scan_event(partial_opts, direct);
    const auto partial = opportunity_row(partial_event, partial_opts, 100100);
    check(partial.at("status") == "partial" && partial.at("current") == true &&
              partial.at("deployed_quote") == mixed(partial_event).at("allocation_at_target").at("buy_debit_quote"),
          "partial deployed capital comes from the selected target allocation");

    const auto split_evt =
        scan_event(opts, {book("binance", "1", "10", "10"), book("okx", "11", "1000", "4"),
                          book("kraken", "12", "1000", "6")});
    const auto split = opportunity_row(split_evt, opts, 100100);
    check(split.at("legs") == "2 routes" && split.at("profit_quote") == "16" && split.at("deployed_quote") == "100",
          "shared capacity split uses total P&L across the chosen routes");

    const auto depth_opts = options("40");
    auto costly_book = book("kraken", "1", "15", "2");
    costly_book.book.transport.requested_ms = 99900;
    auto depth_event = scan_event(depth_opts, {book("binance", "1", "10", "1"),
                                              book("okx", "12", "1000", "3"), costly_book});
    const auto losing_target = opportunity_row(depth_event, depth_opts, 100100);
    const auto profitable_depth = opportunity_row(depth_event, depth_opts, 100100, true);
    check(losing_target.at("status") == "full" && losing_target.at("deployed_quote") == "40" &&
              losing_target.at("profit_quote") == "-4" && losing_target.at("legs") == "2 routes" &&
              losing_target.at("age_ms") == 200 && losing_target.at("next_change_ms") == 100901,
          "the deeper target includes the second sell direction and loses money at the requested budget");
    check(profitable_depth.at("status") == "partial" && profitable_depth.at("current") == true &&
              profitable_depth.at("deployed_quote") == "10" && profitable_depth.at("profit_quote") == "2" &&
              profitable_depth.at("profit_exact_quote") == "2" && profitable_depth.at("legs") == "binance > okx" &&
              profitable_depth.at("age_ms") == 160 && profitable_depth.at("next_change_ms") == 100901,
          "profitable depth independently prices the smaller buy and preserves its fees, direction and book clock");
    check(losing_target.at("alternative") == Json{{"status", "partial"}, {"current", true},
                                                   {"deployed_quote", "10"}, {"profit_quote", "2"},
                                                   {"legs", "binance > okx"}, {"age_ms", 160},
                                                   {"reason", "partial_feasible_plan"}} &&
              profitable_depth.at("alternative") == Json{{"status", "full"}, {"current", true},
                                                         {"deployed_quote", "40"}, {"profit_quote", "-4"},
                                                         {"legs", "2 routes"}, {"age_ms", 200}, {"reason", ""}},
          "each mode includes the opposite allocation as a compact independent trade summary");
    check(rank_opportunities(Json::array({losing_target}), false, true, false).empty() &&
              rank_opportunities(Json::array({profitable_depth}), false, true, false) == Json::array({profitable_depth}),
          "positive filtering follows the selected pricing objective");
    const auto newer_depth = opportunity_row(depth_event, depth_opts, 100901, true);
    check(newer_depth.at("current") == true && newer_depth.at("alternative").at("status") == "expired" &&
              newer_depth.at("alternative").at("profit_quote").is_null() && newer_depth.at("next_change_ms") == 100941 &&
              opportunity_row(depth_event, depth_opts, 100941, true).at("status") == "expired",
          "the older split leg expires the target before the independently priced smaller trade");
    mixed(depth_event)["allocation"]["book_uses"][0]["fee_bps"] = nullptr;
    const auto depth_fee_gap = opportunity_row(depth_event, depth_opts, 100100, true);
    check(depth_fee_gap.at("reason") == "trading_fees_unverified" && depth_fee_gap.at("profit_quote").is_null() &&
              depth_fee_gap.at("alternative").at("profit_quote") == "-4",
          "a selected fee gap suppresses only the affected scenario");

    const auto losing_book = book("okx", "9", "13", "10");
    const auto no_depth_event = scan_event(opts, {direct.front(), losing_book});
    const auto no_depth = opportunity_row(no_depth_event, opts, 100100, true);
    check(no_depth.at("status") == "no_positive_fill_found" && no_depth.at("current") == false &&
              no_depth.at("profit_quote").is_null() && no_depth.at("alternative").at("profit_quote") == "-10" &&
              opportunity_row(no_depth_event, opts, 100941, true).at("status") == "expired",
          "fresh searched depth with no positive fill is distinct from unpriced or expired evidence");

    auto obscure = event;
    obscure["snapshot"]["report_quote"] = "USD";
    const auto wrong_quote = opportunity_row(obscure, opts, 100100);
    check(wrong_quote.at("reason") == "reporting_quote_mismatch" && wrong_quote.at("profit_quote").is_null(),
          "an inconsistent capture denomination cannot enter the common ranking");
    obscure = event;
    mixed(obscure)["budget_quote"] = "99.99";
    const auto wrong_budget = opportunity_row(obscure, opts, 100100);
    check(wrong_budget.at("reason") == "budget_mismatch" && wrong_budget.at("current") == false,
          "capture and watchlist budgets must agree exactly");
    obscure = event;
    mixed(obscure)["scope"] = "korea_overseas";
    check(opportunity_row(obscure, opts, 100100).at("reason") == "scope_mismatch",
          "a regional route set requires matching regional settings");
    auto regional_opts = opts;
    regional_opts.korea_overseas = true;
    regional_opts.pricing.venue_fee_bps["upbit"] = "0";
    const auto regional = opportunity_row(
        scan_event(regional_opts, {book("upbit", "8", "10", "10"), direct.back()}), regional_opts, 100100);
    check(regional.at("current") == true && regional.at("limited") == false &&
              regional.at("legs") == "upbit > okx",
          "regional plans match regional settings and use their own coverage counts");

    const auto failed = opportunity_row({{"event", "route_status"}, {"status", "failed"}, {"asset", "XRP"},
                                         {"reason", "read /private/user/file?api_key=secret"}}, opts, 100100);
    check(failed.at("status") == "failed" && failed.at("profit_quote").is_null() &&
              failed.dump().find("secret") == string::npos,
          "failed captures retain the asset and redact raw error details");
    check(opportunity_row(event, opts, 100940).at("current") == true &&
              opportunity_row(event, opts, 100941).at("status") == "expired" &&
              opportunity_row(event, opts, 100941).at("profit_quote").is_null() &&
              opportunity_row(event, opts, 99999).at("status") == "future",
          "ranking follows the target book deadline and rejects future captures");

    obscure = event;
    mixed(obscure)["allocation_at_target"]["book_uses"][0]["fee_bps"] = nullptr;
    const auto unpriced = opportunity_row(obscure, opts, 100100);
    check(unpriced.at("reason") == "trading_fees_unverified" && unpriced.at("current") == false &&
              unpriced.at("profit_quote").is_null(),
          "a missing selected order fee cannot be treated as zero");
    auto missing_fees = opts;
    missing_fees.pricing.venue_fee_bps.erase("okx");
    const auto no_net = opportunity_row(scan_event(missing_fees, direct), missing_fees, 100100);
    check(no_net.at("status") == "unavailable" && no_net.at("reason") == "trading_fees_unverified" &&
              no_net.at("limited") == true && no_net.at("profit_quote").is_null(),
          "a missing taker rate blocks a real scanner allocation and leaves a coverage gap");
    auto sci = options("100.1");
    sci.pricing.venue_fee_bps.clear();
    sci.pricing.fee_bps = "1e1";
    auto sci_event = scan_event(sci, direct);
    const auto sci_row = opportunity_row(sci_event, sci, 100100);
    check(mixed(sci_event).at("allocation_at_target").at("book_uses")[0].at("fee_bps") == "10" &&
              sci_row.at("profit_quote") == "9.79",
          "scientific fee input is selected by the allocator and published as exact fixed-point fee evidence");

    auto foreign = direct.front();
    foreign.market.quote = "KRW";
    foreign.market.id = "BTC-KRW";
    const auto fx_gap = opportunity_row(scan_event(opts, {foreign, direct.back()}), opts, 100100);
    check(fx_gap.at("reason") == "fx_unavailable" && fx_gap.at("limited") == true,
          "an absent required conversion is reported separately from unknown fees");
    auto aged = direct.front();
    aged.book.transport.requested_ms = 98000;
    aged.book.transport.received_ms = 98001;
    const auto clock_gap = opportunity_row(scan_event(opts, {aged, direct.back()}), opts, 100100);
    check(clock_gap.at("reason") == "books_stale_or_unsynchronized",
          "a fresh capture containing an expired book shows its market evidence gap");
    auto no_book = direct.front();
    no_book.book = {};
    auto failed_book_event = scan_event(opts, {no_book, direct.back()});
    failed_book_event["snapshot"]["acquisition"]["book_errors"] = 1;
    failed_book_event["snapshot"]["acquisition"]["books_received"] = 1;
    check(opportunity_row(failed_book_event, opts, 100100).at("reason") == "book_acquisition_failed",
          "a failed book is identified within a successful capture");

    obscure = event;
    obscure["snapshot"]["venues"][0]["markets_omitted"] = 1;
    check(opportunity_row(obscure, opts, 100100).at("limited") == true,
          "omitted market acquisition must be visible");
    obscure = event;
    mixed(obscure)["coverage"]["search_limits"]["truncated"] = true;
    mixed(obscure)["coverage"]["search_limits"]["directions_omitted"] = 1;
    const auto limited_depth = opportunity_row(obscure, opts, 100100, true);
    check(limited_depth.at("limited") == true &&
              limited_depth.at("coverage_gaps") == Json::array({"depth_search_limited", "directions_omitted"}),
          "truncated search and omitted directions retain their explicit coverage reasons");

    auto cycle_event = with_cycle(event);
    mixed(cycle_event)["allocation_at_target"]["valid_until_ms"] = 100200;
    const auto desk = opportunity_row(cycle_event, opts, 100201);
    check(desk.at("status") == "expired" && desk.at("current") == false && desk.at("cycle_current") == true &&
              desk.at("cycle_status") == "desk_supported" && desk.at("cycle_profit_quote") == "8" &&
              desk.at("cycle_deployed_quote") == "100" && desk.at("cycle_full") == true && desk.at("limited") == true &&
              desk.at("cycle_legs") == "kraken > okx" && desk.at("cycle_age_ms") == 281 &&
              desk.at("alternative").at("profit_quote") == "10",
          "fresh independently sized cycle evidence remains eligible after the target trade expires");
    const auto public_cycle = opportunity_row(cycle_event, opts, 100300);
    const auto expired_cycle = opportunity_row(cycle_event, opts, 100471);
    check(public_cycle.at("cycle_status") == "public_supported" && public_cycle.at("cycle_profit_quote") == "8" &&
              expired_cycle.at("cycle_status") == "historical" && expired_cycle.at("cycle_profit_quote").is_null(),
          "cycle evidence falls back to public at account expiry and becomes historical at funding expiry");
    check(opportunity_row(cycle_event, opts, 99999).at("cycle_status") == "future",
          "cycle evidence from a future capture is kept unranked");
    mixed(cycle_event)["rebalance_candidate"]["uses_full_cycle_budget"] = false;
    const auto unproven = opportunity_row(cycle_event, opts, 100201);
    check(unproven.at("cycle_current") == true && unproven.at("cycle_full") == false,
          "all-in debit alone does not supply an explicit full cycle proof");
    mixed(cycle_event)["rebalance_candidate"]["all_in_buy_debit_quote"] = "100.01";
    check(opportunity_row(cycle_event, opts, 100201).at("cycle_profit_quote").is_null(),
          "a cycle priced outside the shared budget cannot rank");

    auto stale = opportunity_row(event, opts, 100941);
    stale["asset"] = "STALE";
    stale["profit_quote"] = "100000";
    auto zero = scored_as(full, "ZERO", "-0");
    auto loss = scored_as(full, "LOSS", "-1");
    auto tie_b = scored_as(full, "TIEB", "0.10000000000000000000000000001");
    auto tie_a = scored_as(full, "TIEA", "0.10000000000000000000000000001000");
    auto tiny = scored_as(full, "TINY", "0." + string(80, '0') + "1");
    auto higher = scored_as(full, "HIGHER", "0.10000000000000000000000000002");
    auto earlier_exact = scored_as(full, "EXACTZ", "0.333333333333333333333333");
    auto later_exact = scored_as(full, "EXACTA", "0.333333333333333333333333");
    earlier_exact["profit_exact_quote"] = "1/3";
    later_exact["profit_exact_quote"] = "1000000000000000000000000000000/3000000000000000000000000000003";
    const Json rows = Json::array({failed, tie_b, zero, tiny, stale, later_exact, loss, earlier_exact, higher, tie_a});
    check(assets(rank_opportunities(rows, false, false, false)) ==
              std::vector<string>({"EXACTZ", "EXACTA", "HIGHER", "TIEA", "TIEB", "TINY", "ZERO", "LOSS", "STALE", "XRP"}),
          "ranking uses exact signed P&L before asset tiebreaks and retains unavailable rows at the bottom");
    check(assets(rank_opportunities(rows, false, true, false)) ==
              std::vector<string>({"EXACTZ", "EXACTA", "HIGHER", "TIEA", "TIEB", "TINY"}),
          "positive filtering excludes stale profits, unknown, breakeven and losses");
    check(rank_opportunities(Json::array({partial, failed, full}), false, false, true) == Json::array({full}),
          "full-only trade filtering requires a current full allocation");
    check(rank_opportunities(Json::array({expired_cycle, full, unproven, desk}), true, true, true) == Json::array({desk}),
          "cycle filters require a current supported cycle and explicit full all-in proof");
    auto exact_cycle_event = with_cycle(event);
    auto &candidate = mixed(exact_cycle_event).at("rebalance_candidate");
    auto &cycle_exact = candidate["allocation"]["closure"]["valuation"]["exact"]["profit"];
    candidate["profit"] = "0.333333333333333333333333";
    cycle_exact = earlier_exact.at("profit_exact_quote");
    auto exact_cycle_high = opportunity_row(exact_cycle_event, opts, 100100);
    exact_cycle_high["asset"] = "EXACTZ";
    cycle_exact = later_exact.at("profit_exact_quote");
    auto exact_cycle_low = opportunity_row(exact_cycle_event, opts, 100100);
    exact_cycle_low["asset"] = "EXACTA";
    check(exact_cycle_high.at("cycle_profit_exact_quote") == "1/3" &&
              assets(rank_opportunities(Json::array({exact_cycle_low, exact_cycle_high}), true, false, false)) ==
                  std::vector<string>({"EXACTZ", "EXACTA"}),
          "close repeating cycle profits rank by the underlying exact closure valuation");

    auto usd = scored_as(full, "USD", "999");
    usd["report_quote"] = "USD";
    auto larger_budget = scored_as(full, "BIG", "1000");
    larger_budget["budget_quote"] = "200";
    auto equivalent_budget = scored_as(full, "EQ", "0");
    equivalent_budget["budget_quote"] = "100.000";
    const auto mixed_groups = Json::array({larger_budget, equivalent_budget, usd, full});
    check(assets(rank_opportunities(mixed_groups, false, false, false)) ==
              std::vector<string>({"USD", "BTC", "EQ", "BIG"}),
          "different budgets or currencies form separate ranking cohorts with no cross-cohort P&L comparison");
}
