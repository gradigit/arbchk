#include "arb/pricing.hpp"

#include <algorithm>
#include <cstdint>
#include <random>
#include <stdexcept>

namespace {
using namespace arb;

void check(bool condition, const string &message) {
    if (!condition)
        throw std::runtime_error("pricing: " + message);
}

PricingOptions options() {
    PricingOptions options;
    options.as_of = 100000;
    options.max_age_ms = 5000;
    options.max_skew_ms = 100;
    return options;
}

PriceInput book(string venue, string bid, string ask) {
    Market market{"ABC-USD", "ABC", "USD", "spot", true};
    Book book;
    book.bids = Json::array({Json::array({bid, "10"})});
    book.asks = Json::array({Json::array({ask, "10"})});
    book.transport.requested_ms = 99950;
    book.transport.received_ms = 99990;
    book.exchange_ms = 99970;
    return {venue, venue, std::move(market), std::move(book)};
}

const Json &only_spread(const Json &result) {
    const auto &rows = result.at("spot_spreads");
    check(rows.size() == 1, "expected exactly one positive directed observation");
    return rows.at(0);
}

void excluded(const PriceInput &buy, const PriceInput &sell, const PricingOptions &opts,
              const string &reason) {
    const Json result = price_spreads({buy, sell}, opts);
    check(result.at("spot_spreads").empty(), reason + " yielded a spread");
    check(result.at("spot_comparison_coverage").at("evaluated") == 0, reason + " counted as evaluated");
}

void exact_costs_and_fees() {
    auto buy = book("x", "90", "100");
    buy.book.asks = Json::array({{"100", "0.25"}, {"102", "1"}});
    auto sell = book("y", "110", "120");
    sell.book.bids = Json::array({{"110", "0.25"}, {"108", "1"}});
    auto opts = options();
    opts.fee_bps = "10";
    opts.venue_fee_bps["y"] = "20";
    const auto result = price_spreads({buy, sell}, opts);
    const auto &row = only_spread(result);
    check(row.at("buy_cost_quote") == "101.5" && row.at("sell_proceeds_quote") == "108.5",
          "both fills must walk depth to the same base size");
    check(row.at("gross_quote") == "7" && row.at("fee_adjusted_quote") == "6.6815",
          "fee on each leg's own notional, with per-venue override");
    check(row.at("buy_vwap") == "101.5" && row.at("sell_vwap") == "108.5", "weighted average prices");
    check(row.at("identity_basis") == "normalized_ticker", "unbound ticker provenance");
    const auto &counts = result.at("spot_comparison_coverage");
    check(counts.at("evaluated") == 2 && counts.at("positive_gross") == 1,
          "include feasible unprofitable directions in coverage");
    opts.fee_bps.reset();
    check(only_spread(price_spreads({buy, sell}, opts)).at("fee_adjusted_quote").is_null(),
          "one missing fee leaves net unknown");
    opts.fee_bps = "500";
    opts.venue_fee_bps.clear();
    check(only_spread(price_spreads({buy, sell}, opts)).at("fee_adjusted_quote") == "-3.5",
          "positive gross and negative net remain distinct");
    buy.book.asks.edit([](Json &levels) { levels.at(1).at(1) = "0.749999999999999999"; });
    const auto shallow = price_spreads({buy, sell}, opts);
    check(shallow.at("spot_spreads").empty() && shallow.at("spot_comparison_coverage").at("evaluated") == 1,
          "one-tick depth shortfall excludes only the affected direction");

    buy = book("x", "99", "100.00000000000000001");
    sell = book("y", "100.00000000000000002", "101");
    check(only_spread(price_spreads({buy, sell}, opts)).at("gross_quote") == "0.00000000000000001",
          "preserve sub-double spreads through output");

    opts.size = "1e-128";
    buy = book("x", "1e127", "1e128");
    sell = book("y", "2e128", "3e128");
    const auto extreme_report = price_spreads({buy, sell}, opts);
    const auto &extreme = only_spread(extreme_report);
    check(extreme.at("buy_cost_quote") == "1" && extreme.at("gross_quote") == "1" &&
              extreme.at("gross_bps") == "10000",
          "exact cancellation at both exponent limits");
}

void identity_and_operator_boundaries() {
    auto buy = book("x", "90", "100");
    auto sell = book("y", "110", "120");
    auto opts = options();
    auto alias = sell;
    alias.operator_id = buy.operator_id;
    excluded(buy, alias, opts, "venues belonging to one operator");
    alias = sell;
    alias.market.details["liquidity_source"] = buy.operator_id;
    excluded(buy, alias, opts, "different operators mirroring one liquidity source");
    auto other = sell;
    other.market.quote = "USDT";
    excluded(buy, other, opts, "different quotes");
    other = sell;
    other.market.type = "swap";
    excluded(buy, other, opts, "a perpetual contract");
    other = sell;
    other.market.tradable = false;
    excluded(buy, other, opts, "taker-restricted market");
    opts.require_verified_identity = true;
    excluded(buy, sell, opts, "unverified token and quote in strict mode");
    buy.market.details["base_identity"] = sell.market.details["base_identity"] = "chain:abc";
    excluded(buy, sell, opts, "one identity pin missing in strict mode");
    buy.market.details["quote_identity"] = sell.market.details["quote_identity"] = "fiat:usd";
    check(only_spread(price_spreads({buy, sell}, opts)).at("identity_basis") == "operator_pinned",
          "both token and quote identities proven by supplied pins");
    opts.require_verified_identity = false;
    sell.market.details["quote_identity"] = "chain:wrapped-usd";
    excluded(buy, sell, opts, "explicit quote identity mismatch in ticker mode");
    sell.market.details["quote_identity"] = "fiat:usd";
    sell.market.details["base_identity"] = "chain:fork-abc";
    excluded(buy, sell, opts, "explicit asset identity mismatch in ticker mode");
}

void quote_settlement() {
    auto buy = book("kraken", "90", "100");
    auto sell = book("cryptocom", "110", "120");
    const auto opts = options();
    buy.market.details["quote_settlement"] = "USD";
    check(only_spread(price_spreads({buy, sell}, opts)).at("quote") == "USD", "explicit fiat settlement");
    buy.market.details.erase("quote_settlement");
    sell.market.details["quote_settlement"] = "Crypto.com USD Bundle";
    auto result = price_spreads({buy, sell}, opts);
    check(result.at("spot_spreads").empty() &&
              result.at("spot_comparison_coverage").at("skipped_identity") == 2,
          "USD Bundle treated as fiat USD");
    buy.market.details["base_identity"] = sell.market.details["base_identity"] = "chain:abc";
    buy.market.details["quote_identity"] = sell.market.details["quote_identity"] = "fiat:usd";
    excluded(buy, sell, opts, "identity pins with conflicting settlement");
    buy.market.details["quote_settlement"] = "Crypto.com USD Bundle";
    check(only_spread(price_spreads({buy, sell}, opts)).at("gross_quote") == "10",
          "equal declared settlement should be comparable");
}

void malformed_books_and_clocks() {
    const auto opts = options();
    const auto sell = book("y", "110", "120");
    auto check_bad = [&](const string &reason, auto mutate) {
        auto buy = book("x", "90", "100");
        mutate(buy.book);
        excluded(buy, sell, opts, reason);
    };
    check_bad("locked", [](Book &b) { b.bids.edit([](Json &levels) { levels[0][0] = "100"; }); });
    check_bad("crossed", [](Book &b) { b.bids.edit([](Json &levels) { levels[0][0] = "101"; }); });
    check_bad("one-sided", [](Book &b) { b.bids.clear(); });
    check_bad("negative quantity", [](Book &b) { b.bids.edit([](Json &levels) { levels[0][1] = "-1"; }); });
    check_bad("out-of-order depth beyond requested fill", [](Book &b) { b.asks.push_back({"99", "1"}); });
    check_bad("duplicate price disguised by trailing zero",
              [](Book &b) { b.asks.push_back({"100.0", "1"}); });
    check_bad("string masquerading as a price level",
              [](Book &b) { b.bids.edit([](Json &levels) { levels[0] = "12"; }); });
    check_bad("old server timestamp", [](Book &b) { b.transport.http_ms = 80000; });
    check_bad("old event timestamp", [](Book &b) { b.exchange_ms = 80000; });
    check_bad("reversed transport interval", [](Book &b) { b.transport.requested_ms = 99999; });
    check_bad("receive after as_of", [](Book &b) { b.transport.received_ms = 100001; });
    check_bad("event clock far in the future", [](Book &b) { b.exchange_ms = 105000; });
    check_bad("different ages despite equal receipts", [](Book &b) { b.exchange_ms = 98000; });
    check_bad("request started too far before otherwise identical peer",
              [](Book &b) { b.transport.requested_ms = 98000; });
}

void venue_order_rules() {
    const auto opts = options();
    auto buy = book("x", "90", "100");
    const auto sell = book("y", "110", "120");
    for (const char *flag : {"post_only", "limit_only", "market_orders_disabled", "auction_mode"}) {
        buy.market.details = {{"order_flags", {{flag, true}}}};
        excluded(buy, sell, opts, string("restricted order flag ") + flag);
    }
    for (const auto &detail :
         {Json{{"min_size", "1.001"}}, Json{{"max_size", "0.999"}}, Json{{"size_step", "0.3"}},
          Json{{"min_notional", "100.001"}}, Json{{"max_notional", "89.999"}}}) {
        buy.market.details = detail;
        excluded(buy, sell, opts, "market order limit " + detail.dump());
    }
    buy.market.details = {{"min_size", "1"},
                          {"max_size", "1"},
                          {"size_step", "0.001"},
                          {"min_notional", "100"},
                          {"max_notional", "100"}};
    const auto accepted = price_spreads({buy, sell}, opts);
    check(accepted.at("spot_spreads").size() == 1 &&
              accepted.at("spot_comparison_coverage").at("evaluated") == 1,
          "inclusive notional bounds should be checked independently by direction");
}

void decimal_input_contract() {
    check(parse_decimal("1.20e-2") == Rational(3, 250), "decimal exponent");
    check(parse_decimal("-3.2E+1") == -32, "signed exponent");
    check(decimal_text(Rational(-1, 8)) == "-0.125", "exact terminating decimal");
    check(decimal_text(Rational(2, 3)) == "0." + string(24, '6'),
          "nonterminating ratios use the documented 24 significant digits");
    for (const string bad : {"", "NaN", "1e100000", "-inf", "1e", "1/7", "1..0"}) {
        bool rejected = false;
        try {
            (void)parse_decimal(bad);
        } catch (const std::exception &) {
            rejected = true;
        }
        check(rejected, "malformed decimal accepted: " + bad);
    }
    for (const string bad_fee : {"-10000", "10001", "nan"}) {
        auto opts = options();
        opts.fee_bps = bad_fee;
        bool rejected = false;
        try {
            (void)price_spreads({}, opts);
        } catch (const std::exception &) {
            rejected = true;
        }
        check(rejected, "invalid fee accepted: " + bad_fee);
    }
}

// Fixed-point oracle independent of the scanner's decimal parser, walking
// deliberately uneven levels on each leg and applying fees in integer units.
string fixed_text(std::int64_t units, int places) {
    const bool negative = units < 0;
    string digits = std::to_string(negative ? -units : units);
    if (digits.size() <= static_cast<size_t>(places))
        digits.insert(0, places + 1 - digits.size(), '0');
    digits.insert(digits.size() - places, ".");
    while (digits.back() == '0')
        digits.pop_back();
    if (digits.back() == '.')
        digits.pop_back();
    return negative ? "-" + digits : digits;
}

void integer_oracle() {
    std::mt19937 rng(0xA7B);
    for (int i = 0; i < 64; ++i) {
        auto buy = book("x", "80", "90");
        auto sell = book("y", "120", "130");
        auto opts = options();
        auto fee_buy = rng() % 101;
        auto fee_sell = rng() % 101;
        opts.venue_fee_bps = {{"x", std::to_string(fee_buy)}, {"y", std::to_string(fee_sell)}};
        int size = 51 + static_cast<int>(rng() % 200);
        opts.size = fixed_text(size, 2);
        auto levels = [&](BookSide &side, bool buying) {
            side = Json::array();
            int remaining = size;
            std::int64_t quote_ticks = 0;
            for (int level = 0; remaining > 0; ++level) {
                int price_cents = buying ? 9000 + 7 * level : 12000 - 11 * level;
                int lots = 1 + static_cast<int>(rng() % 50);
                side.push_back({fixed_text(price_cents, 2), fixed_text(lots, 2)});
                int take = std::min(lots, remaining);
                quote_ticks += static_cast<std::int64_t>(price_cents) * take;
                remaining -= take;
            }
            return quote_ticks;
        };
        const std::int64_t cost = levels(buy.book.asks, true);
        const std::int64_t proceeds = levels(sell.book.bids, false);
        const std::int64_t net =
            proceeds * (10000 - static_cast<int>(fee_sell)) - cost * (10000 + static_cast<int>(fee_buy));
        const auto report = price_spreads({buy, sell}, opts);
        const auto &row = only_spread(report);
        check(row.at("buy_cost_quote") == fixed_text(cost, 4), "buy-cost oracle");
        check(row.at("sell_proceeds_quote") == fixed_text(proceeds, 4), "sell-proceeds oracle");
        check(row.at("fee_adjusted_quote") == fixed_text(net, 8), "asymmetric fee oracle");
    }
}
} // namespace

void unconfirmed_taker_permission() {
    auto buy = book("x", "90", "100");
    const auto sell = book("y", "110", "120");
    auto opts = options();
    buy.market.tradable = false;
    buy.market.details = {{"taker_status", "unknown"}, {"market_warning", "NONE"}};
    const auto result = price_spreads({buy, sell}, opts);
    const auto &row = only_spread(result);
    check(row.at("buy_taker_basis") == "assumed" && row.at("sell_taker_basis") == "confirmed",
          "an unpublished permission is priced and labelled");
    opts.require_confirmed_taker = true;
    excluded(buy, sell, opts, "unpublished permission under the strict option");
    opts.require_confirmed_taker = false;
    for (const char *flag : {"post_only", "cancel_only", "trading_disabled"}) {
        buy.market.details = {{"taker_status", "unknown"}, {flag, true}};
        excluded(buy, sell, opts, string("published restriction ") + flag);
        check(string(taker_basis(buy.market)) == "unavailable", "a restriction outranks an assumption");
    }
    for (const auto &details : {Json{{"taker_status", "disabled"}}, Json{{"taker_status", 1}}, Json::object(), Json()}) {
        buy.market.details = details;
        check(!taker_allowed(buy.market, opts), "only an explicit unknown status is assumed");
    }
}

void test_pricing() {
    decimal_input_contract();
    exact_costs_and_fees();
    identity_and_operator_boundaries();
    quote_settlement();
    malformed_books_and_clocks();
    venue_order_rules();
    unconfirmed_taker_permission();
    integer_oracle();
}
