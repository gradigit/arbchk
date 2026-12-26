#include "arb/account_limits.hpp"
#include "arb/mixed_capacity.hpp"
#include "../src/mixed_quote.hpp"

#include <stdexcept>

namespace {
using namespace arb;

void check(bool condition, const string &message) {
    if (!condition)
        throw std::runtime_error(message);
}

PriceInput market(const string &venue, const string &base, const string &quote, const string &bid,
                  const string &ask, const string &depth) {
    PriceInput result{venue, venue, {base + "-" + quote, base, quote, "spot", true}, {}};
    result.market.details["size_step"] = "1";
    result.book.bids = Json::array({{bid, depth}});
    result.book.asks = Json::array({{ask, depth}});
    result.book.transport.requested_ms = 99940;
    result.book.transport.received_ms = 99970;
    return result;
}

PricingOptions options() {
    PricingOptions result;
    result.as_of = 100000;
    result.max_age_ms = 1000;
    result.max_skew_ms = 100;
    result.fee_bps = "0";
    return result;
}

const Json &find_use(const Json &plan, const string &venue, const string &role) {
    for (const auto &row : plan.at("book_uses"))
        if (row.at("venue") == venue && row.at("role") == role)
            return row;
    throw std::runtime_error("missing " + venue + " " + role + " order");
}

const Json &find_flow(const Json &plan, const string &venue, const string &currency) {
    for (const auto &row : plan.at("venue_flows"))
        if (row.at("venue") == venue && row.at("currency") == currency)
            return row.at("amount");
    throw std::runtime_error("missing " + venue + " " + currency + " inventory");
}

Json funding_record(const string &asset, bool deposit = true) {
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
                                      {"withdrawal_fee", "0"},
                                      {"withdrawal_fee_type", "fixed"},
                                      {"deposit_fee", "0"}}})}};
}

void enclosing_book_window_uses_full_skew() {
    std::vector<PriceInput> books = {market("coinone", "ABC", "KRW", "1300", "1400", "300"),
                                     market("coinone", "USDT", "KRW", "990", "1000", "300"),
                                     market("gate", "ABC", "USDT", "0.99", "1", "200"),
                                     market("coinbase", "ABC", "USDT", "0.98", "0.99", "200")};
    // Gate's 2,308 ms interval contains both Korean books. Cross-end distances fit in two seconds.
    books[0].book.transport = {nullptr, 101370, 101648, 101000};
    books[0].book.exchange_ms = 101586;
    books[1].book.transport = {nullptr, 101348, 101348, {}};
    books[1].book.exchange_ms = 101333;
    books[2].book.transport = {nullptr, 101498, 102327, 102000};
    books[2].book.exchange_ms = 100019;
    books[3].book.transport = {nullptr, 101370, 101633, 101000};
    books[3].book.exchange_ms = 100671;
    auto opt = options();
    opt.as_of = 102327;
    opt.max_age_ms = 15000;
    opt.max_skew_ms = 2000;
    const auto pairs = detail::regional_clock_compatible_pairs(books, opt, "ABC", "USDT");
    const auto report = price_mixed_capacity(books, opt, "ABC", "USDT", "100", {}, true);
    const auto &coverage = report.at("coverage");
    check(pairs == 1 && coverage.at("search_limits").at("direction_variants_considered") == 2 &&
              coverage.at("exclusions").at("clock_skew") == 2,
          "a nested over-budget direct book made the scanner and allocator disagree on synchronized coverage");

    books[2].book.exchange_ms = 100327;
    const auto at_limit = price_mixed_capacity(books, opt, "ABC", "USDT", "100", {}, true);
    check(detail::regional_clock_compatible_pairs(books, opt, "ABC", "USDT") == 2 &&
              at_limit.at("coverage").at("search_limits").at("direction_variants_considered") == 4,
          "coverage must include a nested window exactly at the skew limit");
}

void asset_book_cap_respects_scope() {
    std::vector<PriceInput> books = {market("binance", "ABC", "USDT", "9", "10", "10"),
                                     market("binance", "ABC", "USD", "9", "10", "10")};
    for (int i = 0; i < 46; ++i)
        books.push_back(market("peer" + std::to_string(i), "ABC", "USDT", "1", "1000", "10"));
    books.push_back(market("gate", "ABC", "USDT", "20", "21", "10"));
    books.push_back(market("coinone", "ABC", "USDT", "15", "16", "10"));

    const auto all = price_mixed_capacity(books, options(), "ABC", "USDT", "100", {}, false);
    const auto &all_plan = all.at("allocation");
    check(all.at("coverage").at("search_limits").at("asset_books_omitted") == 2 &&
              all_plan.at("net_profit_quote") == "100" && find_use(all_plan, "gate", "asset").at("side") == "sell",
          "all-selected capacity keeps input order within the one-book-per-venue priority");

    const auto regional = price_mixed_capacity(books, options(), "ABC", "USDT", "100", {}, true);
    const auto &regional_plan = regional.at("allocation");
    check(regional.at("coverage").at("search_limits").at("asset_books_omitted") == 2 &&
              regional_plan.at("net_profit_quote") == "50" &&
              find_use(regional_plan, "coinone", "asset").at("side") == "sell",
          "Korea-overseas capacity preserves a Korean book at the cap for the cross-region match");
}

void overseas_buy_shared_korean_asks() {
    std::vector<PriceInput> books = {market("upbit", "ABC", "KRW", "180000", "181000", "20000"),
                                     market("upbit", "USDT", "KRW", "1499", "1500", "1197601"),
                                     market("coinbase", "ABC", "USDT", "99", "100", "6000"),
                                     market("gate", "ABC", "USDT", "99", "100", "6000"),
                                     market("bithumb", "ABC", "KRW", "300000", "300001", "20000")};
    books.back().market.tradable = false;
    auto opt = options();
    opt.venue_fee_bps["upbit"] = "10";
    const auto unknown = price_mixed_capacity(books, opt, "ABC", "USDT", "1000000", {}, true);
    const auto &target = unknown.at("allocation_at_target");
    check(unknown.at("scope") == "korea_overseas" && target.at("status") == "full" &&
              target.at("buy_debit_quote") == "1000000" && target.at("filled_base") == "10000" &&
              target.at("route_count") == 2,
          "the million-USDT buy is sourced from both overseas books");
    check(find_use(target, "upbit", "asset").at("quantity_base") == "10000" &&
              find_use(target, "upbit", "fx").at("side") == "buy" &&
              find_use(target, "upbit", "fx").at("quantity_base") == "1197601" &&
              target.at("net_profit_quote") == "197601" && find_flow(target, "upbit", "KRW") == "2098.5",
          "both tranches consume the same Korean asset and fee-adjusted FX asks and retain lot dust");
    check(unknown.at("comparison").at("standalone_at_target").at("buy_debit_quote") == "725934" &&
              unknown.at("comparison").at("standalone_positive").at("buy_debit_quote") == "600000" &&
              unknown.at("coverage").at("usable_korean_asset_books") == 1 &&
              unknown.at("coverage").at("book_quality").at("restricted") == 1,
          "single route comparison and Korean exclusions stay visible");
    check(target.at("closure").at("evaluates_full_target") == true &&
              target.at("closure").at("covers_full_target") == false &&
              target.at("closure").at("status") == "unresolved" &&
              target.at("closure").at("inventory_restored").is_null(),
          "a full trading fill does not prove an inventory return");

    RouteFunding funding;
    for (const auto *venue : {"upbit", "coinbase", "gate"}) {
        funding[{venue, "ABC"}] = funding_record("ABC");
        funding[{venue, "USDT"}] = funding_record("USDT");
    }
    funding.at({"gate", "USDT"}) = funding_record("USDT", false);
    const auto blocked = price_mixed_capacity(books, opt, "ABC", "USDT", "1000000", funding, true);
    const auto &blocked_closure = blocked.at("allocation_at_target").at("closure");
    check(blocked_closure.at("status") == "blocked" && blocked_closure.at("covers_full_target") == false &&
              blocked_closure.at("return_transfers").size() == 2 && blocked_closure.at("valuation").is_null(),
          "a suspended return to one buy venue blocks closure of the whole selected split");
    funding.at({"gate", "USDT"}) = funding_record("USDT");
    const auto public_only = price_mixed_capacity(books, opt, "ABC", "USDT", "1000000", funding, true);
    const auto &closure = public_only.at("allocation_at_target").at("closure");
    check(closure.at("status") == "priced" && closure.at("covers_full_target") == true &&
              closure.at("desk_supported") == false,
          "public return evidence does not establish desk eligibility");

    books[1].book.asks.edit([](Json &levels) { levels[0][1] = "800000"; });
    const auto shallow = price_mixed_capacity(books, opt, "ABC", "USDT", "1000000", {}, true);
    const auto &profitable = shallow.at("allocation");
    check(profitable.at("status") == "partial" &&
              parse_decimal(find_use(profitable, "upbit", "fx").at("quantity_base").get<string>()) <= 800000 &&
              profitable.at("route_count") == 2,
          "positive split falls short when the shared FX ladder falls short");
}

void korean_buy_shared_korean_bids() {
    std::vector<PriceInput> books = {market("bithumb", "ABC", "KRW", "890", "900", "10"),
                                     market("bithumb", "USDT", "KRW", "1000", "1001", "10"),
                                     market("coinbase", "ABC", "USDT", "2", "2.1", "5"),
                                     market("gate", "ABC", "USDT", "1.9", "2", "5")};
    const auto results = price_mixed_capacity(books, options(), "ABC", "USDT", "10", {}, true);
    const auto &target = results.at("allocation_at_target");
    check(target.at("route_count") == 2 && target.at("cost") == "10" && target.at("proceeds") == "19.5" &&
              find_use(target, "bithumb", "fx").at("side") == "sell" &&
              find_use(target, "bithumb", "fx").at("quantity_base") == "10" &&
              find_flow(target, "bithumb", "KRW") == "1000",
          "the reverse split consumes shared FX bids and excludes acquisition dust");
    check(target.at("original_top").at("cost") == "9" && target.at("original_top").at("execution_gap") == "1",
          "original-top fee-adjusted benchmark isolates the asset and FX rounding gap");
}

void no_positive_fill_is_a_measured_result() {
    const std::vector<PriceInput> books = {market("upbit", "ABC", "USDT", "9", "10", "4"),
                                          market("gate", "ABC", "USDT", "9", "10", "4")};
    const auto report = price_mixed_capacity(books, options(), "ABC", "USDT", "30", {}, true);
    check(report.at("allocation_at_target").at("profit") == "-3" &&
              report.at("allocation").at("status") == "no_positive_fill_found" &&
              report.at("allocation").at("buy_debit_quote") == "0" &&
              report.at("allocation").at("unused_budget_quote") == "30",
          "a loss at the target remains distinguishable from no eligible quote evidence");
    const auto missing = price_mixed_capacity({books.front()}, options(), "ABC", "USDT", "30", {}, true);
    check(missing.at("allocation").at("status") == "unavailable" &&
              missing.at("allocation").at("conservative_snapshot_profit_quote").is_null(),
          "a missing counterparty remains unresolved");
}

void repriced_alternative_reserves_replacement_budget() {
    std::vector<PriceInput> books = {market("upbit", "ABC", "KRW", "1300", "1400", "300"),
                                     market("upbit", "USDT", "KRW", "990", "1000", "300"),
                                     market("coinbase", "ABC", "USDT", "0.98", "0.99", "200"),
                                     market("gate", "ABC", "USDT", "0.99", "1", "200")};
    books[0].market.details.erase("size_step");
    books[2].market.details.erase("size_step");
    RouteFunding funding;
    for (const auto *venue : {"upbit", "coinbase", "gate"}) {
        funding[{venue, "ABC"}] = funding_record("ABC");
        funding[{venue, "USDT"}] = funding_record("USDT");
    }
    funding.at({"gate", "ABC"}).at("networks")[0]["withdrawal_fee"] = "1";
    funding.at({"coinbase", "USDT"}) = funding_record("USDT", false);
    const auto results = price_mixed_capacity(books, options(), "ABC", "USDT", "100", funding, true);
    const auto &target = results.at("allocation_at_target");
    const auto &candidate = results.at("rebalance_candidate");
    check(target.at("routes")[0].at("buy").at("venue") == "coinbase" &&
              target.at("closure").at("status") == "blocked",
          "the market-only winner remains visible when its quote return is suspended");
    check(candidate.at("status") == "public_supported" && candidate.at("execution_resized_for_fees") == true &&
              candidate.at("uses_full_cycle_budget") == true && candidate.at("buy_debit_quote") == "99" &&
              candidate.at("all_in_buy_debit_quote") == "100" && candidate.at("profit") == "28" &&
              candidate.at("allocation").at("routes")[0].at("buy").at("venue") == "gate",
          "the weaker alternate closes the full capital envelope after reserving the actual base fee");
}

void smaller_candidate_respects_observed_chain_cap() {
    const std::vector<PriceInput> books = {market("upbit", "ABC", "KRW", "1300", "1400", "300"),
                                          market("upbit", "USDT", "KRW", "990", "1000", "300"),
                                          market("gate", "ABC", "USDT", "0.99", "1", "200")};
    RouteFunding funding;
    for (const auto *venue : {"upbit", "gate"}) {
        funding[{venue, "ABC"}] = funding_record("ABC");
        funding[{venue, "USDT"}] = funding_record("USDT");
    }
    funding.at({"upbit", "USDT"}).at("networks")[0]["withdrawal_maximum"] = "65";
    const auto result = price_mixed_capacity(books, options(), "ABC", "USDT", "100", funding, true);
    const auto &candidate = result.at("rebalance_candidate");
    check(result.at("allocation_at_target").at("closure").at("reason") == "return_transfer_amount_above_maximum" &&
              candidate.at("status") == "public_supported" &&
              candidate.at("resize_reason") == "published_transfer_maximum" &&
              candidate.at("all_in_buy_debit_quote") == "50" && candidate.at("unused_budget_quote") == "50" &&
              candidate.at("profit") == "15" && candidate.at("uses_full_cycle_budget") == false,
          "a bounded smaller candidate is repriced end to end and respects the known quote return cap");

    auto &quote_wallet = funding.at({"upbit", "USDT"}).at("networks")[0];
    auto &base_wallet = funding.at({"gate", "ABC"}).at("networks")[0];
    base_wallet["withdrawal_minimum"] = "60";
    quote_wallet["withdrawal_maximum"] = "99";
    const auto narrow = price_mixed_capacity(books, options(), "ABC", "USDT", "100", funding, true);
    const auto &narrow_candidate = narrow.at("rebalance_candidate");
    check(narrow.at("allocation_at_target").at("closure").at("reason") == "return_transfer_amount_above_maximum" &&
              narrow_candidate.at("status") == "public_supported" &&
              narrow_candidate.at("resize_reason") == "published_transfer_maximum" &&
              narrow_candidate.at("all_in_buy_debit_quote") == "76" && narrow_candidate.at("profit") == "22",
          "public-cap resizing finds an executable lot above the base minimum even when half size is too small");

    auto curved = books;
    curved[0].book.bids = Json::array({{"1500", "50"}, {"1100", "250"}});
    curved[0].book.asks.edit([](Json &levels) { levels[0][0] = "1600"; });
    const auto depth = price_mixed_capacity(curved, options(), "ABC", "USDT", "100", funding, true);
    const auto &depth_candidate = depth.at("rebalance_candidate");
    check(depth_candidate.at("status") == "public_supported" &&
              depth_candidate.at("all_in_buy_debit_quote") == "66" &&
              depth_candidate.at("search").at("partial_size_attempts") == 2,
          "a conservative interior reprice handles richer remaining book levels after the first resize");

    quote_wallet.erase("withdrawal_maximum");
    quote_wallet["withdrawal_fee"] = "1";
    auto &quote_destination = funding.at({"gate", "USDT"}).at("networks")[0];
    quote_destination["deposit_maximum"] = "98";
    const auto deposit = price_mixed_capacity(books, options(), "ABC", "USDT", "100", funding, true);
    check(deposit.at("rebalance_candidate").at("all_in_buy_debit_quote") == "76" &&
              deposit.at("rebalance_candidate").at("profit") == "21",
          "deposit caps use the on-chain amount after the fixed withdrawal fee");
    quote_wallet["withdrawal_fee"] = "0";
    quote_destination.erase("deposit_maximum");
    base_wallet["withdrawal_minimum"] = "0";
    const auto balances = parse_account_limits(
        R"({"observed_at_ms":99900,"expires_at_ms":101000,"routes":[],"outbound":[],"trading_balances":{"gate":{"USDT":"0"}}})",
        options().as_of);
    const auto desk = price_mixed_capacity(books, options(), "ABC", "USDT", "100", funding, true, &balances);
    check(desk.at("allocation_at_target").at("closure").at("inventory_restored") == true &&
              desk.at("allocation_at_target").at("closure").at("opening_inventory").at("status") == "blocked" &&
              desk.at("rebalance_candidate").at("status") == "none_found" &&
              desk.at("rebalance_candidate").at("search").at("desk_blocked_candidates") > 0,
          "an explicit desk balance block cannot be offered as a public-supported candidate");
}
} // namespace

void unconfirmed_korean_books_are_priced() {
    std::vector<PriceInput> books = {market("bithumb", "ABC", "KRW", "139000", "140000", "100"),
                                     market("bithumb", "USDT", "KRW", "1400", "1401", "100000"),
                                     market("gate", "ABC", "USDT", "110", "111", "100")};
    for (auto *book : {&books[0], &books[1]}) {
        book->market.tradable = false;
        book->market.details["taker_status"] = "unknown";
    }
    auto opt = options();
    const auto priced = price_mixed_capacity(books, opt, "ABC", "USDT", "1000", {}, true);
    const auto &coverage = priced.at("coverage");
    check(priced.at("allocation").at("net_profit_quote") == "100" && coverage.at("assumed_taker_books") == 2,
          "books without published permissions are priced and counted");
    for (const auto &row : coverage.at("books")) {
        const bool confirmed = row.at("venue") == "gate";
        check(row.at("quality") == "usable" && row.at("taker_eligible_confirmed") == confirmed &&
                  row.at("taker_basis") == (confirmed ? "confirmed" : "assumed"),
              "an assumed book is never reported as confirmed");
    }
    opt.require_confirmed_taker = true;
    const auto strict = price_mixed_capacity(books, opt, "ABC", "USDT", "1000", {}, true);
    check(strict.at("allocation").at("status") == "unavailable" &&
              strict.at("coverage").at("book_quality").at("restricted") == 2 &&
              strict.at("coverage").at("assumed_taker_books") == 0,
          "the strict option leaves them out");
}

void test_mixed_capacity() {
    unconfirmed_korean_books_are_priced();
    enclosing_book_window_uses_full_skew();
    asset_book_cap_respects_scope();
    overseas_buy_shared_korean_asks();
    korean_buy_shared_korean_bids();
    no_positive_fill_is_a_measured_result();
    repriced_alternative_reserves_replacement_budget();
    smaller_candidate_respects_observed_chain_cap();
}
