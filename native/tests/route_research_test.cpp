#include "arb/route_research.hpp"
#include "../src/mixed_quote.hpp"

#include <stdexcept>

namespace {
using namespace arb;

void check(bool condition, const string &message) {
    if (!condition)
        throw std::runtime_error("routes: " + message);
}

PriceInput book(const string &venue, const string &base, const string &quote, const string &bid,
                const string &ask, const string &depth = "30") {
    PriceInput input{venue, venue, {base + "-" + quote, base, quote, "spot", true}, {}};
    input.book.bids = Json::array({{bid, depth}});
    input.book.asks = Json::array({{ask, depth}});
    input.book.transport.requested_ms = 99940;
    input.book.transport.received_ms = 99970;
    input.book.exchange_ms = 99950;
    return input;
}

PricingOptions options() {
    PricingOptions result;
    result.as_of = 100000;
    result.max_age_ms = 1000;
    result.max_skew_ms = 100;
    return result;
}

Json find_route(const Json &report, const string &venue) {
    for (const auto &row : report.at("routes"))
        if (row.at("buy").at("venue") == venue)
            return row;
    throw std::runtime_error("missing buy route for " + venue);
}

void near(const Json &shown, const mpq_class &expected) {
    const auto actual = parse_decimal(shown.get<string>());
    check(abs(actual - expected) < mpq_class("1/100000000000000000000"),
          "directional quote depth and fees agree with exact walk: " + shown.dump());
}

void directional_krw() {
    std::vector<PriceInput> books = {book("korea", "ABC", "KRW", "1900", "2000"),
                                     book("global", "ABC", "USDT", "1.7", "1.8"),
                                     book("korea", "USDT", "KRW", "1300", "1350")};
    books[2].book.bids = Json::array({{"1300", "1"}, {"1250", "10"}});
    books[2].book.asks = Json::array({{"1350", "1"}, {"1450", "10"}});
    auto opt = options();
    opt.venue_fee_bps = {{"korea", "100"}, {"global", "200"}};
    const auto result = price_routes(books, opt, "ABC", "USDT");
    check(result.at("coverage").at("reporting_fee_adjusted_priced") == 2, "both directions valued");
    const auto buy_korea = find_route(result, "korea");
    check(buy_korea.at("execution").at("status") == "priced" &&
              buy_korea.at("execution").at("gross").at("profit").is_null(),
          "two pre-funded executions preserve their different native quotes");
    const auto &gross = buy_korea.at("reporting").at("gross");
    check(gross.at("cost") == "1.56" && gross.at("proceeds") == "1.7" && gross.at("profit") == "0.14" &&
              gross.at("buy_conversion").at("side") == "sell" &&
              gross.at("buy_conversion").at("marginal_price") == "1250",
          "cost acquires KRW by selling the necessary USDT into bids");
    const auto &net = buy_korea.at("reporting").at("fee_adjusted");
    near(net.at("cost"), 1 + (mpq_class("202000/99") - 1300) / 1250);
    check(net.at("proceeds") == "1.666" && net.at("buy_conversion").at("output_amount") == "2020",
          "both native taker fees and the FX taker fee contribute to the result");

    const auto buy_global = find_route(result, "global");
    const auto &reverse = buy_global.at("reporting").at("fee_adjusted");
    check(reverse.at("cost") == "1.836" && reverse.at("sell_conversion").at("side") == "buy",
          "reverse direction spends KRW proceeds at USDT asks");
    near(reverse.at("proceeds"), 1 + (mpq_class("188100/101") - 1350) / 1450);

    books[2].book.asks = Json::array({{"1350", "0.1"}});
    const auto shallow = price_routes(books, opt, "ABC", "USDT");
    check(
        find_route(shallow, "global").at("reporting").at("fee_adjusted").at("sell_conversion").at("reason") ==
                "fx_insufficient_depth" &&
            find_route(shallow, "korea").at("reporting").at("fee_adjusted").at("status") == "priced",
        "shallow asks leave the opposite conversion at bids eligible");
}

void affine_lots_and_currency_evidence() {
    std::vector<PriceInput> books = {
        book("japan", "ABC", "JPY", "148", "152"), book("west", "ABC", "USD", "1.2", "1.3"),
        book("japan", "USDT", "JPY", "150", "151"), book("west", "USD", "USDT", "0.98", "1.03")};
    books[2].market.details["size_step"] = "0.1";
    books[3].market.details["size_step"] = "0.5";
    auto opt = options();
    opt.fee_bps = "0";
    auto result = price_routes(books, opt, "ABC", "USDT");
    auto japan = find_route(result, "japan").at("reporting").at("fee_adjusted");
    check(japan.at("cost") == "1.1" && japan.at("proceeds") == "0.98" && japan.at("profit") == "-0.12",
          "FX acquisition rounds up while proceeds round down");
    check(japan.at("buy_conversion").at("residual_amount") == "13" &&
              japan.at("sell_conversion").at("residual_amount") == "0.2",
          "excluded FX dust remains denominated in each native quote");
    auto west = find_route(result, "west").at("reporting").at("fee_adjusted");
    check(west.at("cost") == "1.545" && west.at("proceeds") == "0.9" &&
              west.at("sell_conversion").at("residual_amount") == "12.1",
          "native-as-base and native-as-quote FX support lot rounding in reverse");

    books[3].venue = books[3].operator_id = "japan";
    result = price_routes(books, opt, "ABC", "USDT");
    check(find_route(result, "japan").at("reporting").at("gross").at("sell_conversion").at("reason") ==
              "missing_fx_market",
          "another venue's FX cannot price where the USD sale settles");

    books[3].venue = books[3].operator_id = "west";
    books[3].market.details["base_identity"] = "synthetic:USD";
    books[1].market.details["quote_identity"] = "fiat:USD";
    result = price_routes(books, opt, "ABC", "USDT");
    check(find_route(result, "japan").at("reporting").at("gross").at("sell_conversion").at("reason") ==
              "native_quote_identity_or_settlement",
          "identity conflict blocks a same-symbol FX join");
}

void unknown_and_restricted() {
    std::vector<PriceInput> books = {book("a", "ABC", "USD", "99", "100"),
                                     book("b", "ABC", "USD", "110", "111")};
    auto opt = options();
    auto result = price_routes(books, opt, "ABC", "USDT");
    auto row = find_route(result, "a");
    check(row.at("execution").at("gross").at("profit") == "10" &&
              row.at("reporting").at("gross").at("profit").is_null() &&
              row.at("reporting").at("gross").at("buy_conversion").at("reason") == "missing_fx_market",
          "USD cash comparison survives but USD/USDT parity is never assumed");
    check(row.at("reporting").at("fee_adjusted").at("reason") == "missing_asset_fee",
          "unknown taker fees remain unknown");

    books[1].market.details["base_settlement"] = "unrelated-ABC";
    result = price_routes(books, opt, "ABC", "USDT");
    check(find_route(result, "a").at("execution").at("reason") == "base_identity",
          "explicit conflicting base settlement blocks normalized ticker matches");

    books[1].market.details.erase("base_settlement");
    books[1].market.details["liquidity_source"] = "a";
    result = price_routes(books, opt, "ABC", "USDT");
    check(find_route(result, "a").at("execution").at("reason") == "shared_liquidity",
          "mirror operators cannot qualify a spread");

    books[1].market.details.erase("liquidity_source");
    books[1].book = Book{};
    result = price_routes(books, opt, "ABC", "USDT");
    check(find_route(result, "a").at("sell").at("reason") == "missing_book",
          "listed market with failed acquisition has a durable reason");
}

void timing_and_fx_proof() {
    std::vector<PriceInput> books = {book("a", "ABC", "USDT", "9", "10"),
                                     book("b", "ABC", "USDC", "12", "13"),
                                     book("b", "USDC", "USDT", "0.90", "0.95")};
    auto opt = options();
    opt.fee_bps = "50";
    books[2].book.exchange_ms = 99700;
    auto report = price_routes(books, opt, "ABC", "USDT");
    const auto stale_fx = find_route(report, "a");
    check(stale_fx.at("execution").at("status") == "priced" &&
              stale_fx.at("reporting").at("gross").at("reason") == "clock_skew",
          "fresh but nonsynchronous USDC FX blocks the reporting number");
    books[2].book.exchange_ms = 98900;
    report = price_routes(books, opt, "ABC", "USDT");
    check(find_route(report, "a").at("reporting").at("gross").at("sell_conversion").at("reason") == "stale",
          "expired USDC FX retains its book reason");

    books[2].book.exchange_ms = 99950;
    books.push_back(book("b", "USDT", "USDC", "0.90", "0.95"));
    books.back().market.tradable = false;
    report = price_routes(books, opt, "ABC", "USDT");
    check(find_route(report, "a").at("reporting").at("gross").at("proceeds") == "10.8",
          "later unavailable conversion does not erase valid pricing");
}

Json networks(const string &asset, const string &withdrawal_fee, const string &deposit_fee,
              bool deposit = true) {
    return {{"status", "reported"},
            {"checked_at_ms", 99900},
            {"source", "fixture"},
            {"networks", Json::array({{{"network", "ETH"},
                                       {"chain_id", "eip155:1"},
                                       {"asset_identity", "eip155:1/token:" + asset},
                                       {"withdrawal", true},
                                       {"deposit", deposit},
                                       {"withdrawal_minimum", "0"},
                                       {"deposit_minimum", "0"},
                                       {"withdrawal_fee", withdrawal_fee},
                                       {"withdrawal_fee_type", "fixed"},
                                       {"deposit_fee", deposit_fee}}})}};
}

void transfer_repricing() {
    std::vector<PriceInput> books = {book("a", "ABC", "USDT", "99", "100"),
                                     book("b", "ABC", "USDT", "130", "131")};
    books[0].book.asks = Json::array({{"100", "1"}, {"200", "2"}});
    auto opt = options();
    opt.fee_bps = "0";
    RouteFunding funding = {{{"a", "ABC"}, networks("ABC", "0.05", "0")},
                            {{"b", "ABC"}, networks("ABC", "0", "0.05")},
                            {{"a", "USDT"}, networks("USDT", "0", "10")},
                            {{"b", "USDT"}, networks("USDT", "1", "0")}};
    const auto report = price_routes(books, opt, "ABC", "USDT", funding);
    auto buy_a = find_route(report, "a");
    const auto &return_proof = buy_a.at("rebalance");
    check(buy_a.at("reporting").at("fee_adjusted").at("profit") == "30" &&
              return_proof.at("buy_replacement_size") == "1.1" &&
              return_proof.at("valuation").at("cost") == "120" &&
              return_proof.at("valuation").at("proceeds") == "119" &&
              return_proof.at("valuation").at("profit") == "-1",
          "both network directions' withdrawal and deposit fees change the actual inventory cycle");
    funding.at({"a", "USDT"}) = networks("USDT", "0", "10", false);
    buy_a = find_route(price_routes(books, opt, "ABC", "USDT", funding), "a");
    check(buy_a.at("reporting").at("fee_adjusted").at("profit") == "30" &&
              buy_a.at("rebalance").at("status") == "unavailable" &&
              buy_a.at("rebalance").at("return_transfer").at("status") == "suspended",
          "return suspension leaves the pre-funded observation independently priced");
    books[0].market.details["base_identity"] = books[1].market.details["base_identity"] =
        "eip155:1/token:other-ABC";
    buy_a = find_route(price_routes(books, opt, "ABC", "USDT", funding), "a");
    check(buy_a.at("rebalance").at("reason") == "base_transfer_identity_or_settlement",
          "a symbol-linked funding record cannot override the markets' explicit token identity");
}

void alternative_return_and_clock_budget() {
    std::vector<PriceInput> books = {
        book("a", "ABC", "USD", "99", "100"), book("b", "ABC", "USD", "110", "111"),
        book("a", "USDT", "USD", "0.99", "1", "300"), book("b", "USDT", "USD", "0.99", "1", "300")};
    auto opt = options();
    opt.fee_bps = "0";
    const RouteFunding funding = {{{"a", "ABC"}, networks("ABC", "0", "0")},
                                  {{"b", "ABC"}, networks("ABC", "0", "0")},
                                  {{"a", "USDT"}, networks("USDT", "0", "0")},
                                  {{"b", "USDT"}, networks("USDT", "1", "0")}};
    auto row = find_route(price_routes(books, opt, "ABC", "USDT", funding), "a");
    const auto &closure = row.at("rebalance");
    check(row.at("execution").at("fee_adjusted").at("profit") == "10" &&
              closure.at("return_currency") == "USDT" && closure.at("status") == "priced" &&
              closure.at("valuation").at("proceeds") == "109" &&
              closure.at("alternative_return").at("return_transfer").at("status") ==
                  "no_public_onchain_route",
          "same-native quote execution can separately prove a converted inventory return");

    books[0].book.transport.requested_ms = 99800;
    books[0].book.transport.received_ms = 100000;
    books[1].book.transport.requested_ms = 99900;
    books[1].book.transport.received_ms = 99900;
    books[1].book.exchange_ms = 99900;
    row = find_route(price_routes(books, opt, "ABC", "USDT", funding), "a");
    check(row.at("execution").at("reason") == "clock_skew" &&
              row.at("execution").at("snapshot_skew_ms") == 200 &&
              row.at("rebalance").at("reason") == "execution_unavailable",
          "all route stages use the full duration envelope of their evidence windows");
}

void bounded_candidate_coverage() {
    std::vector<PriceInput> books;
    for (int i = 0; i < 34; ++i)
        books.push_back(book("venue" + std::to_string(i), "ABC", "USDT", "99", "100"));
    const auto result = price_routes(books, options(), "ABC", "USDT");
    const auto &coverage = result.at("coverage");
    check(coverage.at("candidate_directions") == 1122 &&
              coverage.at("directions_evaluated") == result.at("routes").size() &&
              coverage.at("directions_omitted") == 98 && coverage.at("complete_candidate_coverage") == false,
          "oversized sessions bound pricing and report omitted comparisons");
}

Json find_target(const Json &report, const string &venue) {
    for (const auto &row : report.at("cross_quote_capacity").at("directions"))
        if (row.at("buy").at("venue") == venue)
            return row;
    throw std::runtime_error("missing quote target for " + venue);
}

void quote_target_exact_fees_and_slippage() {
    std::vector<PriceInput> books = {book("korea", "ABC", "KRW", "1900", "2000"),
                                     book("global", "ABC", "USDT", "1.75", "1.8"),
                                     book("korea", "USDT", "KRW", "1300", "1350")};
    books[1].book.bids = Json::array({{"1.75", "0.5"}, {"1.7", "4"}});
    books[2].book.bids = Json::array({{"1300", "1"}, {"1250", "10"}});
    auto opt = options();
    opt.venue_fee_bps = {{"korea", "100"}, {"global", "200"}};
    auto report = price_routes(books, opt, "ABC", "USDT", {}, "2");
    const auto row = find_target(report, "korea");
    const auto &valuation = row.at("valuation");
    const auto &fx = valuation.at("buy_conversion");
    const auto &buy = row.at("buy");
    const auto &sell = row.at("sell");
    const mpq_class size("5049/4040");
    check(row.at("status") == "priced" && row.at("outcome") == "profitable" &&
              row.at("target_reached") == true && row.at("budget_used") == "2" &&
              row.at("remaining_budget") == "0" && valuation.at("currency") == "USDT",
          "buy target covers both buy fees and reaches the exact reporting spend");
    near(row.at("size"), size);
    near(valuation.at("proceeds"), (mpq_class("7/8") + (size - mpq_class("1/2")) * 17 / 10) * 98 / 100);
    near(sell.at("slippage_amount"), (size - mpq_class("1/2")) / 20);
    check(buy.at("quote") == "KRW" && buy.at("fee_inclusive_amount") == "2524.5" &&
              buy.at("slippage_amount") == "0" && sell.at("slippage_currency") == "USDT" &&
              fx.at("input_amount") == "2" && fx.at("output_amount") == "2524.5" &&
              fx.at("best_price") == "1300" && fx.at("fee_amount") == "25.5" &&
              fx.at("slippage_amount") == "50" && fx.at("slippage_currency") == "KRW",
          "each fee and same-side top-price slippage retain their currency");
    report.erase("cross_quote_capacity");
    check(report == price_routes(books, opt, "ABC", "USDT"),
          "the target report leaves the fixed-size proof unchanged");
}

void quote_target_lots_and_open_bound() {
    std::vector<PriceInput> books = {book("global", "ABC", "USDT", "0.9", "1"),
                                     book("korea", "ABC", "KRW", "2000", "2050"),
                                     book("korea", "USDT", "KRW", "990", "1000")};
    books[0].market.details["size_step"] = "0.2";
    books[1].market.details["size_step"] = "0.3";
    books[2].market.details.update({{"size_step", "1"}, {"max_notional", "1000"}});
    auto opt = options();
    opt.fee_bps = "0";
    const auto report = price_routes(books, opt, "ABC", "USDT", {}, "2.45");
    const auto row = find_target(report, "global");
    check(find_route(report, "global").at("sell").at("reason") == "size_constraint" &&
              row.at("status") == "priced" && row.at("target_reached") == false && row.at("size") == "0.6" &&
              row.at("remaining_budget") == "1.85" && row.at("reason") == "sell_conversion_capacity" &&
              row.at("valuation").at("sell_conversion").at("residual_amount") == "200",
          "shared asset lot lattice and rounded FX sale limit a budget independently of the fixed size");

    books = {book("a", "ABC", "USD", "0.9", "1"), book("b", "ABC", "USD", "1", "1.1"),
             book("a", "USD", "USDT", "1", "1.1"), book("b", "USD", "USDT", "1", "1.1")};
    books[0].market.details["min_notional"] = "1.1";
    books[3].market.details.update({{"size_step", "1"}, {"max_size", "1"}});
    const auto open_report = price_routes(books, opt, "ABC", "USDT", {}, "3");
    const auto open = find_target(open_report, "a");
    check(open_report.at("cross_quote_capacity").at("coverage").at("candidate_directions") == 2 &&
              open.at("status") == "priced" && open.at("reason") == "sell_conversion_open_lot_limit" &&
              open.at("size") == "1.55" && open.at("budget_used") == "1.705" &&
              open.at("outcome") == "loss" &&
              open.at("valuation").at("sell_conversion").at("residual_amount") == "0.55",
          "same-native quotes can require two FX fills and an exclusive sell lot admits interior sizes");

    books[0].market.details.clear();
    books[2].book.bids = Json::array({{"0.9", "30"}});
    books[2].book.asks = Json::array({{"1", "30"}});
    books[2].market.details["size_step"] = "0.4";
    const auto rounded = find_target(price_routes(books, opt, "ABC", "USDT", {}, "2"), "a");
    check(rounded.at("status") == "priced" && rounded.at("target_reached") == true &&
              rounded.at("size") == "1.8" && rounded.at("budget_used") == "2" &&
              rounded.at("valuation").at("buy_conversion").at("residual_amount") == "0.2",
          "the open sell bound still reaches the budget when the buy FX rounds to the affordable last lot");
}

void quote_target_coverage_and_constraints() {
    std::vector<PriceInput> books = {book("a", "ABC", "USDT", "9", "10", "2"),
                                     book("b", "ABC", "USDC", "12", "13", "1"),
                                     book("b", "USDC", "USDT", "0.9", "0.95")};
    auto opt = options();
    check(find_target(price_routes(books, opt, "ABC", "USDT", {}, "50"), "a").at("reason") ==
              "missing_asset_fee",
          "cross-quote target does not assume an unknown fee");
    opt.fee_bps = "0";
    const auto full = price_routes(books, opt, "ABC", "USDT", {}, "50");
    const auto limited = find_target(full, "a");
    check(limited.at("reason") == "sell_depth" && limited.at("size") == "1" &&
              limited.at("budget_used") == "10" && limited.at("remaining_budget") == "40" &&
              limited.at("valuation").at("profit") == "0.8",
          "shallow sell depth leaves a reliable partial target and corresponding profit");

    books[2].book.exchange_ms = 99700;
    auto row = find_target(price_routes(books, opt, "ABC", "USDT", {}, "50"), "a");
    check(row.at("status") == "unresolved" && row.at("reason") == "clock_skew" &&
              row.at("snapshot_skew_ms") == 270 && row.at("valuation").at("profit").is_null(),
          "combined asset and FX observation envelope gates target pricing");
    books[2].book.exchange_ms = 98900;
    row = find_target(price_routes(books, opt, "ABC", "USDT", {}, "50"), "a");
    check(row.at("reason") == "sell_conversion_unavailable" &&
              row.at("valuation").at("sell_conversion").at("reason") == "stale",
          "stale FX remains explicitly unresolved");

    for (int i = 0; i < 8; ++i) {
        auto other = books[2];
        other.market.id += std::to_string(i);
        if (i == 7)
            other.book.exchange_ms = 99950;
        books.push_back(std::move(other));
    }
    const auto capped = price_routes(books, opt, "ABC", "USDT", {}, "50");
    const auto &coverage = capped.at("cross_quote_capacity").at("coverage");
    check(coverage.at("complete_candidate_coverage") == false &&
              coverage.at("directions_with_omitted_conversion_alternatives") == 2 &&
              coverage.at("directions_priced") == 2 &&
              capped.at("cross_quote_capacity").at("directions").front().at("outcome") == "profitable",
          "the bounded FX search prefers usable books and ranks profitable results first");

    books.resize(2);
    books[1].market.quote = "USDT";
    const auto same_quote = price_routes(books, opt, "ABC", "USDT", {}, "50");
    check(same_quote.at("cross_quote_capacity").at("directions").empty(),
          "reporting-quote pairs belong only to the direct capacity calculation");
}

void mixed_residuals_and_profit_prefix() {
    using namespace arb::detail;
    std::vector<PriceInput> inputs = {book("buy", "ABC", "USDT", "2", "3"),
                                      book("sell", "ABC", "USDT", "5", "6")};
    inputs[0].book.asks = Json::array({{"3", "0.5"}, {"6", "10"}});
    inputs[0].market.details["max_notional"] = "4.5";
    auto opt = options();
    opt.fee_bps = "0";
    const MixedQuoteBooks books(inputs, opt, "ABC", "USDT");
    const auto first = books.quote({0}, {1}, {}, 1, {.evidence = true});
    check(first.priced && first.size == mpq_class("1/3") && first.cost == 1 &&
              first.proceeds == mpq_class("5/3") && first.evidence.at("valuation").at("cost") == "1",
          "direct mixed orders retain nonterminating matched size and spend exactly");
    const auto remainder = books.quote({0, 0, first.size}, {1, first.size}, {}, 10);
    check(remainder.priced && remainder.size == mpq_class("2/3") && remainder.cost == mpq_class("7/2") &&
              remainder.orders[0].notional == mpq_class("7/2") &&
              remainder.reason == "buy_order_constraint",
          "original gross notional cap still holds after depletion by a rational base prefix");

    const auto positive = books.quote({0, 0, first.size}, {1, first.size}, {}, 10,
                                      {.sizing = MixedSizing::profitable});
    check(positive.priced && positive.size == mpq_class("1/6") && positive.proceeds == mpq_class("5/6") &&
              positive.reason == "positive_marginal_limit",
          "profit-only quote stops exactly before the next unprofitable residual asset level");
    const auto exact = books.quote({0}, {1}, {}, 10,
                                   {.sizing = MixedSizing::exact, .maximum_size = mpq_class("1/7")});
    check(exact.priced && exact.size == mpq_class("1/7") && exact.evidence.is_null(),
          "an exact rational size cap can be applied without constructing evidence");
}

void mixed_fx_orders_and_selection() {
    using namespace arb::detail;
    std::vector<PriceInput> inputs = {
        book("buy", "ABC", "JPY", "149", "151"), book("sell", "ABC", "JPY", "170", "171"),
        book("buy", "USDT", "JPY", "150", "152"), book("sell", "JPY", "USDT", "0.0066", "0.0067", "500"),
        book("sell", "JPY", "USDT", "0.0067", "0.0068", "500"),
        book("buy", "JPY", "USDT", "0.0065", "0.0067", "500"),
        book("sell", "USDT", "JPY", "148", "149")};
    for (auto &input : inputs)
        input.market.details["base_identity"] = "instrument:" + input.market.base;
    for (auto &input : inputs)
        input.market.details["quote_identity"] = "instrument:" + input.market.quote;
    inputs[2].book.bids = Json::array({{"150", "1"}, {"149", "20"}});
    inputs[2].book.exchange_ms = 99910;
    auto opt = options();
    opt.fee_bps = "100";
    opt.require_verified_identity = true;
    const MixedQuoteBooks books(inputs, opt, "ABC", "USDT");
    const std::vector<MixedDepth> fx = {{2}, {3}, {4}};
    const auto requested = MixedQuoteOptions{.sizing = MixedSizing::exact, .maximum_size = mpq_class(2),
                                             .evidence = true};
    const auto quoted = books.quote({0}, {1}, fx, 10, requested);
    const mpq_class buy_fx_base = 1 + (mpq_class("30502/99") - 150) / 149;
    check(quoted.priced && quoted.size == 2 && quoted.orders.size() == 4 &&
              quoted.orders[2].input_index == 2 && !quoted.orders[2].buy &&
              quoted.orders[2].size == buy_fx_base && quoted.orders[2].notional == mpq_class("30502/99") &&
              quoted.orders[2].fee == mpq_class("15251/4950") && quoted.cost == buy_fx_base,
          "consuming FX bids acquires the exact local quote net of the FX quote fee");
    check(quoted.orders[3].input_index == 4 && !quoted.orders[3].buy &&
              quoted.orders[3].size == mpq_class("1683/5") &&
              quoted.proceeds == quoted.orders[3].notional - quoted.orders[3].fee &&
              quoted.base_identity == "instrument:ABC" && quoted.reporting_identity == "instrument:USDT" &&
              quoted.window->oldest == 99910 &&
              quoted.evidence.at("valuation").at("buy_conversion").at("slippage_currency") == "JPY",
          "same-spend conversion selection takes the stronger sale and preserves identities, clocks and fees");
    const std::vector<MixedDepth> inverse = {{5}, {6}};
    const auto inverted = books.quote({0}, {1}, inverse, 10, requested);
    check(inverted.priced && inverted.orders[2].buy && inverted.orders[3].buy &&
              inverted.orders[2].size == mpq_class("15251/50") &&
              inverted.cost == inverted.orders[2].notional + inverted.orders[2].fee &&
              inverted.orders[3].notional + inverted.orders[3].fee == mpq_class("1683/5") &&
              inverted.proceeds == inverted.orders[3].size,
          "the inverse FX markets buy the native quote and then buy the reporting currency, with exact fees");
    const auto excluded = books.quote({0}, {1}, fx, 10,
                                      {.window = ObservationWindow{99840, 99850}});
    check(!excluded.priced && excluded.reason == "clock_skew",
          "mixing another allocation's observation envelope cannot exceed the skew limit");
}

void mixed_fx_lot_breakpoints() {
    using namespace arb::detail;
    std::vector<PriceInput> inputs = {
        book("buy", "ABC", "USDT", "0.8", "0.9", "11"),
        book("sell", "ABC", "KRW", "101", "103", "11"),
        book("sell", "USDT", "KRW", "99", "100")};
    inputs[0].market.details["size_step"] = "1";
    inputs[2].market.details["size_step"] = "10";
    auto opt = options();
    opt.fee_bps = "0";
    const std::vector<MixedDepth> fx = {{2}};
    const MixedQuoteBooks books(inputs, opt, "ABC", "USDT");
    const auto full = books.quote({0}, {1}, fx, mpq_class("99/10"));
    const auto positive = books.quote({0}, {1}, fx, mpq_class("99/10"), {.sizing = MixedSizing::profitable});
    check(full.priced && full.size == 11 && full.cost == mpq_class("99/10") && full.proceeds == 10 &&
              positive.priced && positive.size == 10 && positive.cost == 9 && positive.proceeds == 10,
          "positive-only sizing drops the asset lot that would add native dust without more reporting quote");

    inputs[2].book.asks = Json::array({{"100", "1"}, {"125", "20"}});
    inputs[2].market.details.erase("size_step");
    const MixedQuoteBooks repriced(inputs, opt, "ABC", "USDT");
    const auto at_bad_fx = repriced.quote({0}, {1}, fx, 10, {.sizing = MixedSizing::profitable});
    check(!at_bad_fx.priced && at_bad_fx.reason == "no_matching_order_size",
          "positive FX depth before a worsening exchange rate cannot support one complete asset lot");
}

void mixed_fx_residual_limits() {
    using namespace arb::detail;
    std::vector<PriceInput> inputs = {
        book("buy", "ABC", "KRW", "85", "90"), book("sell", "ABC", "USDT", "2", "3"),
        book("buy", "KRW", "USDT", "0.009", "0.01")};
    inputs[2].book.asks = Json::array({{"0.01", "50"}, {"0.02", "100"}});
    inputs[2].market.details["max_notional"] = "1.5";
    auto opt = options();
    opt.fee_bps = "0";
    const MixedQuoteBooks books(inputs, opt, "ABC", "USDT");
    const std::vector<MixedDepth> fx = {{2}};
    const auto first = books.quote({0}, {1}, fx, 10,
                                   {.sizing = MixedSizing::exact, .maximum_size = mpq_class("2/3")});
    check(first.priced && first.orders[2].size == 60 && first.cost == mpq_class("7/10"),
          "FX acquisition crosses its top level exactly");
    const std::vector<MixedDepth> used_fx = {{2, 0, first.orders[2].size}};
    const auto second = books.quote({0, 0, first.size}, {1, first.size}, used_fx, 10);
    check(second.priced && second.size == mpq_class("4/9") && second.orders[2].size == 40 &&
              second.cost == mpq_class("4/5") && second.reason == "buy_conversion_capacity",
          "later tranches share the remaining FX depth and original FX notional maximum");

    const auto continuous = std::vector<PriceInput>{
        book("buy", "ABC", "USDT", "0.8", "0.9"), book("sell", "ABC", "KRW", "100", "102"),
        book("sell", "USDT", "KRW", "99", "100")};
    auto rounded = continuous;
    rounded[2].market.details["size_step"] = "1";
    rounded[2].market.details["max_size"] = "2";
    const MixedQuoteBooks rounded_books(rounded, opt, "ABC", "USDT");
    const auto near_open_bound = rounded_books.quote({0}, {1}, fx, 10,
                                   {.sizing = MixedSizing::exact, .maximum_size = mpq_class("29/10")});
    check(near_open_bound.priced && near_open_bound.size == mpq_class("29/10") &&
              near_open_bound.proceeds == 2,
          "a feasible exact size below an exclusive next FX lot can exceed the generic interior size");
}

void mixed_fx_last_visible_disposal_lot() {
    using namespace arb::detail;
    std::vector<PriceInput> inputs = {
        book("buy", "ABC", "USDT", "99", "100", "10000"),
        book("sell", "ABC", "KRW", "180000", "180200", "10000"),
        book("sell", "USDT", "KRW", "1499", "1500", "1197601")};
    inputs[0].market.details["size_step"] = "1";
    inputs[2].market.details["size_step"] = "1";
    auto opt = options();
    opt.fee_bps = "10";
    const MixedQuoteBooks books(inputs, opt, "ABC", "USDT");
    const std::vector<MixedDepth> initial_fx = {{2}};
    const auto first = books.quote({0}, {1}, initial_fx, 2000000,
                                   {.sizing = MixedSizing::exact, .maximum_size = mpq_class(6000)});
    check(first.priced && first.orders[2].size == 718561, "first disposal consumes its rounded visible lots");
    const std::vector<MixedDepth> remaining_fx = {{2, 0, first.orders[2].size}};
    const auto last = books.quote({0, 0, first.size}, {1, first.size}, remaining_fx, 2000000,
                                  {.sizing = MixedSizing::exact, .maximum_size = mpq_class(4000),
                                   .evidence = true});
    check(last.priced && last.size == 4000 && last.proceeds == 479040 && last.orders[2].size == 479040 &&
              last.orders[2].notional == 718560000 && last.orders[2].fee == 718560 &&
              last.evidence.at("valuation").at("sell_conversion").at("residual_amount") == "1440",
          "the last visible FX lot is executable when fee-inclusive native dust cannot buy one more lot");

    const auto &legacy = find_target(price_routes(inputs, opt, "ABC", "USDT", {}, "2000000"), "buy");
    check(legacy.at("size") == "9999", "standalone 1.5 reporting retains its visible cash limit");

    opt.fee_bps = "0";
    std::vector<PriceInput> threshold = {book("buy", "ABC", "USDT", "0.8", "0.9"),
                                         book("sell", "ABC", "KRW", "100", "102"),
                                         book("sell", "USDT", "KRW", "99", "100")};
    threshold[2].book.asks = Json::array({{"100", "1"}, {"110", "1"}});
    threshold[2].market.details["size_step"] = "1";
    const MixedQuoteBooks buy_fx(threshold, opt, "ABC", "USDT");
    const auto below = buy_fx.quote({0}, {1}, initial_fx, 10,
                                   {.sizing = MixedSizing::exact, .maximum_size = mpq_class("319/100"),
                                    .evidence = true});
    const auto at = buy_fx.quote({0}, {1}, initial_fx, 10,
                                {.sizing = MixedSizing::exact, .maximum_size = mpq_class("16/5")});
    check(below.priced && below.orders[2].size == 2 && below.orders[2].notional == 210 &&
              below.evidence.at("valuation").at("sell_conversion").at("residual_amount") == "109" &&
              !at.priced && at.reason == "requested_size_unavailable",
          "the exclusive native-quote dust threshold uses the last observed ask across different prices");

    auto inverse = threshold;
    inverse[2] = book("sell", "KRW", "USDT", "0.01", "0.011", "200");
    inverse[2].market.details["size_step"] = "100";
    const MixedQuoteBooks sell_fx(inverse, opt, "ABC", "USDT");
    const auto below_base = sell_fx.quote({0}, {1}, initial_fx, 10,
                                        {.sizing = MixedSizing::exact, .maximum_size = mpq_class("29/10"),
                                         .evidence = true});
    const auto at_base = sell_fx.quote({0}, {1}, initial_fx, 10,
                                     {.sizing = MixedSizing::exact, .maximum_size = mpq_class(3)});
    check(below_base.priced && !below_base.orders[2].buy && below_base.orders[2].size == 200 &&
              below_base.proceeds == 2 &&
              below_base.evidence.at("valuation").at("sell_conversion").at("residual_amount") == "90" &&
              !at_base.priced,
          "a native-base disposal retains sublot base dust and cannot round past visible bids");
}
} // namespace

void test_route_research() {
    directional_krw();
    affine_lots_and_currency_evidence();
    unknown_and_restricted();
    timing_and_fx_proof();
    transfer_repricing();
    alternative_return_and_clock_budget();
    bounded_candidate_coverage();
    quote_target_exact_fees_and_slippage();
    quote_target_lots_and_open_bound();
    quote_target_coverage_and_constraints();
    mixed_residuals_and_profit_prefix();
    mixed_fx_orders_and_selection();
    mixed_fx_lot_breakpoints();
    mixed_fx_residual_limits();
    mixed_fx_last_visible_disposal_lot();
}
