#include "arb/capacity.hpp"

#include <stdexcept>

namespace {
using namespace arb;

void check(bool condition, const string &message) {
    if (!condition)
        throw std::runtime_error("capacity: " + message);
}

PricingOptions options() {
    return {.fee_bps = "0", .max_age_ms = 5000, .max_skew_ms = 100, .as_of = 100000};
}

PriceInput book(const string &venue, const string &bid, const string &ask,
                const string &size = "10", Millis received = 99990) {
    Market market{"ABC-USD", "ABC", "USD", "spot", true};
    Book depth;
    depth.bids = Json::array({{bid, size}});
    depth.asks = Json::array({{ask, size}});
    depth.transport.requested_ms = received - 10;
    depth.transport.received_ms = received;
    return {venue, venue, std::move(market), std::move(depth)};
}

Json report(const std::vector<PriceInput> &books, const string &budget,
            const PricingOptions &opts = options()) {
    return price_capacity(books, opts, "ABC", "USD", budget);
}

const Json &route(const Json &report, const string &buy, const string &sell) {
    for (const auto &row : report.at("routes"))
        if (row.at("buy_venue") == buy && row.at("sell_venue") == sell)
            return row;
    throw std::runtime_error("capacity: missing " + buy + " to " + sell + " route");
}

const Json &leg(const Json &allocation, const string &venue, const string &side) {
    for (const auto &leg : allocation.at("venue_legs"))
        if (leg.at("venue") == venue && leg.at("side") == side)
            return leg;
    throw std::runtime_error("capacity: missing " + side + " leg at " + venue);
}

const Json &quality(const Json &report, const string &venue) {
    for (const auto &row : report.at("book_quality"))
        if (row.at("venue") == venue)
            return row.at("quality");
    throw std::runtime_error("capacity: missing quality for " + venue);
}

void fees_turn_budget_into_equal_base() {
    const auto x = book("x", "90", "100"), y = book("y", "110", "120");
    auto opts = options();
    opts.fee_bps = "100";
    opts.venue_fee_bps["y"] = "200";
    const auto result = report({x, y}, "1010", opts);
    const auto &target = route(result, "x", "y").at("target_fill");
    check(target.at("status") == "full" && target.at("filled_base") == "10", "both sides fill 10 base");
    check(target.at("buy_debit_quote") == "1010" && target.at("sell_proceeds_quote") == "1078" &&
              target.at("net_profit_quote") == "68" && target.at("trading_fees_quote") == "32",
          "fee-inclusive budget, net sell proceeds and P&L");
    check(target.at("buy").at("fee_quote") == "10" && target.at("sell").at("fee_quote") == "22" &&
              target.at("snapshot_skew_ms") == 10 && target.at("valid_until_ms") == 104980,
          "fees and observation evidence by leg");
    for (const char *key : {"allocation", "allocation_at_target"}) {
        const auto &plan = result.at(key);
        check(plan.at("filled_base") == "10" && plan.at("net_profit_quote") == "68" &&
                  plan.at("trading_fees_quote") == "32" &&
                  plan.at("unused_budget_quote") == "0" && plan.at("fill_fraction") == "1",
              string(key) + " should price the same full candidate plan");
    }
}

void full_at_a_loss_and_profitable_prefix() {
    auto a = book("a", "90", "100"), b = book("b", "105", "120");
    a.book.asks = Json::array({{"100", "1"}, {"110", "1"}});
    b.book.bids = Json::array({{"105", "1"}, {"101", "1"}});
    const auto result = report({a, b}, "210");
    const auto &row = route(result, "a", "b");
    const auto &target = row.at("target_fill");
    const auto &profitable = row.at("profitable_capacity");
    check(target.at("status") == "full" && target.at("net_profit_quote") == "-4",
          "standalone target remains visible with loss");
    check(profitable.at("status") == "partial" && profitable.at("buy_debit_quote") == "100" &&
              profitable.at("net_profit_quote") == "5" && profitable.at("reason") == "nonpositive_marginal",
          "profitable capacity ends before the loss-making level");
    check(target.at("buy").at("vwap") == "105" && target.at("buy").at("slippage_quote") == "10" &&
              target.at("sell").at("vwap") == "103" && target.at("sell").at("slippage_quote") == "4" &&
              target.at("slippage_quote") == "14" && result.at("allocation_at_target").at("slippage_quote") == "14",
          "measure slippage against each leg's top");
    check(result.at("allocation").at("buy_debit_quote") == "100" &&
              result.at("allocation_at_target").at("buy_debit_quote") == "210" &&
              result.at("allocation_at_target").at("net_profit_quote") == "-4",
          "split targets and positive-only allocations use the same snapshot independently");

    a.book.asks.edit([](Json &levels) { levels.at(1).at(0) = "101"; });
    const auto flat = report({a, b}, "201");
    check(flat.at("allocation").at("filled_base") == "1" &&
              flat.at("allocation_at_target").at("filled_base") == "2",
          "strictly positive excludes a fee-adjusted flat tail despite positive total return");
}

void simultaneous_thin_routes_share_prefixes() {
    const auto a = book("a", "90", "100", "1"), b = book("b", "91", "101", "1");
    const auto x = book("x", "110", "120", "1.5"), y = book("y", "109", "121", "0.5");
    const auto result = report({y, b, x, a}, "201");
    const auto &plan = result.at("allocation");
    check(plan.at("status") == "full" && plan.at("tranches").size() == 3 && plan.at("filled_base") == "2",
          "a split fills the budget when neither individual route can");
    check(leg(plan, "a", "buy").at("quantity_base") == "1" &&
              leg(plan, "b", "buy").at("quantity_base") == "1" &&
              leg(plan, "x", "sell").at("quantity_base") == "1.5" &&
              leg(plan, "y", "sell").at("quantity_base") == "0.5",
          "a book side only contributes its actual available quantity across routes");
    check(plan.at("net_profit_quote") == "18.5", "paired depth reconciles to venue totals");
    check(plan == report({a, x, b, y}, "201").at("allocation"), "input order changes no allocation");
}

void common_lots_and_consolidated_limits() {
    auto a = book("a", "90", "100", "2"), b = book("b", "110", "120", "2");
    a.market.details["size_step"] = "0.2";
    b.market.details["size_step"] = "0.3";
    const auto lot = report({a, b}, "100");
    const auto &target = route(lot, "a", "b").at("target_fill");
    check(target.at("paired_size_step") == "0.6" && target.at("filled_base") == "0.6" &&
              target.at("buy_debit_quote") == "60" && target.at("unused_budget_quote") == "40" &&
              target.at("reason") == "lot_rounding" && lot.at("allocation").at("reason") == "lot_rounding",
          "round equal amounts down to a common lot and disclose an unspendable remainder");

    a.market.details = {{"size_step", "0.5"}, {"max_notional", "150"}};
    b.market.details = {{"size_step", "0.5"}, {"max_size", "1"}};
    const auto c = book("c", "109", "121", "2");
    const auto constrained = report({a, b, c}, "200");
    const auto &plan = constrained.at("allocation");
    check(plan.at("status") == "partial" && leg(plan, "a", "buy").at("quantity_base") == "1.5" &&
              leg(plan, "b", "sell").at("quantity_base") == "1" &&
              leg(plan, "c", "sell").at("quantity_base") == "0.5",
          "maximum sizes and notionals apply across consolidated side orders");
    a.market.details["min_size"] = "2";
    a.book.asks = Json::array({{"100", "1"}, {"116", "1"}});
    a.market.details.erase("max_notional");
    b.market.details.erase("max_size");
    const auto minimum = report({a, b}, "216");
    const auto &minimum_route = route(minimum, "a", "b");
    check(minimum_route.at("target_fill").at("filled_base") == "2" &&
              minimum_route.at("profitable_capacity").at("reason") == "order_minimum" &&
              minimum.at("allocation").at("status") == "none",
          "a minimum-sized tranche cannot cross the cutoff even if its cumulative net is positive");
}

void eligibility_and_evidence() {
    auto x = book("x", "90", "100"), y = book("y", "110", "120");
    auto opts = options();
    opts.fee_bps.reset();
    const auto unknown = report({x, y}, "100", opts);
    check(route(unknown, "x", "y").at("reason") == "missing_fee" &&
              unknown.at("allocation").at("status") == "unavailable" &&
              unknown.at("allocation").at("reason") == "missing_fee" &&
              unknown.at("allocation").at("net_profit_quote").is_null(),
          "unpriced fee assumptions are not measured zero");
    opts.fee_bps = "1000";
    const auto loss = report({x, y}, "100", opts);
    check(loss.at("allocation").at("status") == "none" &&
              loss.at("allocation").at("reason") == "no_positive_marginal_fill" &&
              loss.at("allocation").at("net_profit_quote") == "0",
          "known fee-only loss is separate from absent pricing");

    auto malformed = book("malformed", "90", "100");
    malformed.book.asks.push_back({"100.000", "1"});
    auto fx = book("fx", "110", "120");
    fx.market.quote = "USDT";
    auto settle = book("settle", "110", "120");
    settle.market.details["quote_settlement"] = "USD Bundle";
    auto stale = book("stale", "110", "120", "1", 93000);
    auto restricted = book("restricted", "110", "120");
    restricted.market.details["order_flags"] = {{"post_only", true}};
    auto duplicate = book("duplicate", "110", "120");
    auto missing = book("missing", "110", "120");
    missing.book = {};
    const auto unavailable = report({x, malformed, fx, settle, stale, restricted, duplicate, duplicate, missing}, "100");
    check(quality(unavailable, "malformed") == "invalid_book_or_metadata" &&
              quality(unavailable, "fx") == "requires_fx" &&
              quality(unavailable, "settle") == "reporting_quote_settlement" &&
              quality(unavailable, "stale") == "stale" &&
              quality(unavailable, "restricted") == "restricted" &&
              quality(unavailable, "duplicate") == "duplicate_market" &&
              quality(unavailable, "missing") == "missing_book" &&
              unavailable.at("allocation_at_target").at("reason") == "no_qualified_routes",
          "report relevant exclusions without manufacturing usable depth");

    opts = options();
    opts.require_verified_identity = true;
    const auto no_pins = report({x, y}, "100", opts);
    check(route(no_pins, "x", "y").at("reason") == "identity", "strict identity requires both pins");
    x.market.details["base_identity"] = y.market.details["base_identity"] = "chain:abc";
    x.market.details["quote_identity"] = y.market.details["quote_identity"] = "fiat:usd";
    check(report({x, y}, "100", opts).at("allocation").at("status") == "full", "matching identity pins qualify");
}

void simultaneous_aliases_identity_and_clocks() {
    auto a = book("a", "80", "100", "1"), x = book("x", "112", "125", "1");
    auto b = book("b", "85", "101", "1"), y = book("y", "110", "120", "1");
    auto alias = book("mirror", "80", "100", "1");
    alias.operator_id = a.operator_id;
    alias.market.details["liquidity_source"] = b.operator_id;
    alias.market.tradable = false;
    const auto shared = report({a, b, x, y, alias}, "201");
    check(route(shared, "a", "b").at("reason") == "shared_liquidity" &&
              shared.at("allocation").at("filled_base") == "1",
          "bridge aliases share physical liquidity even across different sellers");

    a.market.details["base_identity"] = x.market.details["base_identity"] = "chain:abc";
    b.market.details["base_identity"] = y.market.details["base_identity"] = "chain:fork";
    const auto forked = report({a, b, x, y}, "201");
    check(forked.at("allocation").at("filled_base") == "1" &&
              route(forked, "a", "y").at("reason") == "identity",
          "incompatible identity groups cannot be combined");

    a.market.details.clear();
    x.market.details.clear();
    b.market.details.clear();
    y.market.details.clear();
    a.book.transport.requested_ms = x.book.transport.requested_ms = 99600;
    a.book.transport.received_ms = x.book.transport.received_ms = 99610;
    const auto skew = report({a, b, x, y}, "201");
    check(skew.at("allocation").at("filled_base") == "1" &&
              route(skew, "a", "y").at("reason") == "clock_skew",
          "each leg must fit inside one aggregate observation window");
}

void alternative_opening_and_standalone_fallback() {
    auto a = book("a", "90", "100", "0.6"), b = book("b", "99", "108", "1");
    auto x = book("x", "110", "120", "1"), y = book("y", "101", "121", "0.6");
    a.market.details["size_step"] = x.market.details["size_step"] = "0.2";
    b.market.details["size_step"] = "0.5";
    y.market.details["size_step"] = "0.3";
    const auto alternative = report({a, b, x, y}, "168");
    check(alternative.at("allocation").at("filled_base") == "0.6" &&
              alternative.at("allocation").at("net_profit_quote") == "6",
          "higher net profit can use less of the quote budget");
    check(alternative.at("allocation_at_target").at("filled_base") == "1.6" &&
              alternative.at("allocation_at_target").at("net_profit_quote") == "2.6" &&
              alternative.at("allocation_at_target").at("status") == "full" &&
              alternative.at("allocation_at_target").at("strategy") == "greedy_alternate_opening",
          "an alternate opening avoids a greedy matched-bid trap with distinct roles");

    a = book("a", "50", "99", "0.2");
    b = book("b", "49", "100", "1");
    b.market.details["size_step"] = "1";
    x = book("x", "120", "500", "1");
    y = book("y", "119", "600", "1");
    const auto fallback = report({a, b, x, y}, "100");
    check(fallback.at("allocation_at_target").at("status") == "full" &&
              fallback.at("allocation_at_target").at("strategy") == "standalone_fallback" &&
              fallback.at("allocation_at_target").at("net_profit_quote") == "20",
          "combined target must not miss a known full-budget standalone result");
}

void target_cannot_churn_reciprocal_paths() {
    const auto a = book("a", "100", "110", "1"), b = book("b", "100", "110", "1");
    const auto result = report({a, b}, "220");
    check(route(result, "a", "b").at("target_fill").at("filled_base") == "1" &&
              route(result, "b", "a").at("target_fill").at("filled_base") == "1",
          "both standalone directions remain available as alternatives");
    const auto &plan = result.at("allocation_at_target");
    check(plan.at("status") == "partial" && plan.at("filled_base") == "1" &&
              plan.at("buy_debit_quote") == "110" && plan.at("net_profit_quote") == "-10" &&
              plan.at("tranches").size() == 1 && plan.at("venue_legs").size() == 2 &&
              result.at("assumptions").at("source_side") == "one_direction_per_venue",
          "simultaneous capacity counts a physical venue in a single inventory direction");
}

void unchanged_candidate_still_obeys_remaining_budget() {
    const auto a = book("a", "90", "100", "1");
    auto b = book("b", "91", "101", "2");
    const auto x = book("x", "110", "120", "1"), y = book("y", "109", "121", "3");
    b.market.details["size_step"] = "0.01";
    const auto result = report({a, b, x, y}, "150");
    const auto &plan = result.at("allocation");
    check(plan.at("buy_debit_quote") == "149.49" && plan.at("unused_budget_quote") == "0.51" &&
              plan.at("reason") == "lot_rounding" && plan.at("net_profit_quote") == "13.92" &&
              leg(plan, "y", "sell").at("quantity_base") == "0.49",
          "unrelated fills still clip a feasible cached tranche to the remaining budget");
}
} // namespace

void test_capacity() {
    fees_turn_budget_into_equal_base();
    full_at_a_loss_and_profitable_prefix();
    simultaneous_thin_routes_share_prefixes();
    common_lots_and_consolidated_limits();
    eligibility_and_evidence();
    simultaneous_aliases_identity_and_clocks();
    alternative_opening_and_standalone_fallback();
    target_cannot_churn_reciprocal_paths();
    unchanged_candidate_still_obeys_remaining_budget();
}
