#include "arb/api.hpp"

#include <algorithm>
#include <stdexcept>
#include <unordered_map>

namespace {
using namespace arb;
#include "extra_b/bitkub.inc"
#include "extra_b/deribit.inc"
#include "extra_b/hyperliquid.inc"
#include "extra_b/hip3.inc"
#include "extra_b/whitebit.inc"

void bitvavo_check(bool ok) {
    if (!ok)
        throw std::runtime_error("Bitvavo fixture failed");
}

void test_bitvavo() {
    const auto adapters = extra_b();
    const auto entry =
        std::find_if(adapters.begin(), adapters.end(), [](const Adapter &a) { return a.id == "bitvavo"; });
    bitvavo_check(entry != adapters.end());
    const auto &venue = *entry;
    auto markets = parse_wire(
        R"([{"market":"BTC-EUR","base":"BTC","quote":"EUR","status":"trading","orderTypes":["market","limit"]},{"market":"SOL-EUR","base":"SOL","quote":"EUR","status":"auction","orderTypes":["market"]},{"market":"OLD-EUR","base":"OLD","quote":"EUR","status":"trading","orderTypes":["limit"]},{"market":"X","base":"Y","quote":"Z","status":"trading"}])");
    markets.at(0).update({{"minOrderInBaseAsset", "0.00011970"},
                          {"minOrderInQuoteAsset", "5"},
                          {"maxOrderInBaseAsset", "9"},
                          {"maxOrderInQuoteAsset", "400000"},
                          {"quantityDecimals", 8}});
    auto book = parse_wire(
        R"({"market":"BTC-EUR","bids":[["123.456789123456789","0.003"]],"asks":[["124","0.004"]],"timestamp":1700000000123000001})");
    const auto tape = parse_wire(
        R"([{"id":"one","timestamp":1000,"side":"sell","price":"5","amount":"0.1"},{"id":"two","timestamp":2000,"side":"buy","price":"5.01","amount":"0.2"}])");
    Get get = [&](const string &url) -> Response {
        if (url == "https://api.bitvavo.com/v2/markets")
            return {markets, 0, 0, {}};
        if (url == "https://api.bitvavo.com/v2/BTC-EUR/book?depth=50")
            return {book, 1, 2, {}};
        if (url == "https://api.bitvavo.com/v2/BTC-EUR/trades?limit=1")
            return {tape, 0, 0, {}};
        throw std::logic_error("Unexpected fixture request");
    };
    auto catalog = venue.catalog(get);
    bitvavo_check(!catalog.complete && catalog.markets.size() == 3 && !catalog.issues.empty());
    bitvavo_check(catalog.markets[0].tradable && !catalog.markets[1].tradable &&
                  !catalog.markets[2].tradable);
    const auto &btc = catalog.markets[0];
    bitvavo_check(btc.details.at("min_size") == "0.00011970" && btc.details.at("min_notional") == "5" &&
                  btc.details.at("max_size") == "9" && btc.details.at("max_notional") == "400000" &&
                  btc.details.at("size_step") == "1e-8");
    auto levels = venue.book(get, btc);
    bitvavo_check(levels.bids[0][0] == "123.456789123456789" && levels.exchange_ms == 1700000000123);
    auto trades = venue.trades(get, btc, 1);
    bitvavo_check(trades.size() == 1 && trades[0]["side"] == "buy" && trades[0]["id"] == "two");
    book["market"] = "ETH-EUR";
    try {
        venue.book(get, btc);
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("Bitvavo misrouted book accepted");
}
} // namespace

void test_extra_b() {
    test_bitvavo();
    test_bitkub();
    test_deribit();
    test_hyperliquid();
    test_hip3();
    test_whitebit();
}
