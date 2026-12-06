#include "arb/wire.hpp"

#include <limits>
#include <stdexcept>

namespace {
using namespace arb;

void require(bool valid, const char *message) {
    if (!valid)
        throw std::runtime_error(message);
}

template <class Error = std::invalid_argument, class Function>
void rejects(Function call, const char *message) {
    try {
        call();
    } catch (const Error &) {
        return;
    }
    throw std::runtime_error(message);
}

void products() {
    struct SpotProduct {
        const char *venue, *quote, *product;
        std::size_t depth;
    };
    constexpr SpotProduct products[] = {
        {"binance", "usdt", "BTCUSDT", 20}, {"binancetr", "try", "BTC_TRY", 20},
        {"bingx", "usdt", "BTC-USDT", 100}, {"bitget", "usdt", "BTCUSDT", 15},
        {"bithumb", "krw", "KRW-BTC", 15}, {"bitstamp", "usd", "btcusd", 100},
        {"bybit", "usdt", "BTCUSDT", 50}, {"coinbase", "usd", "BTC-USD", 50},
        {"coinone", "krw", "KRW/BTC", 16}, {"cryptocom", "usdt", "BTC_USDT", 50},
        {"digitalx", "krw", "btc_krw", 30}, {"gate", "usdt", "BTC_USDT", 100},
        {"htx", "usdt", "btcusdt", 150}, {"kraken", "usd", "BTC/USD", 10},
        {"kucoin", "usdt", "BTC-USDT", 50}, {"lbank", "usdt", "BTC_USDT", 200},
        {"mexc", "usdt", "BTCUSDT", 20}, {"okx", "usdt", "BTC-USDT", 400},
        {"tokocrypto", "idr", "BTC_IDR", 20}, {"upbit", "krw", "KRW-BTC", 30},
        {"xt", "usdt", "btc_usdt", 50},
    };
    for (const auto &p : products) {
        require(wire_product(p.venue, "btc", p.quote) == p.product, "wrong native wire product");
        require(live_book_supported(p.venue) && live_trade_supported(p.venue) && live_depth_limit(p.venue) == p.depth,
                "wrong live channel or depth capability");
        validate_wire_product(p.venue, p.product);
    }
    require(!wire_supported("kraken") && !wire_supported("coinbase") && wire_supported("upbit"),
            "wrong legacy decoder routing");
    require(live_book_supported("bitfinex") && live_trade_supported("bitfinex") && live_depth_limit("bitfinex") == 25,
            "wrong Bitfinex live capability");
    validate_wire_product("bitfinex", "tBTCUST");
    validate_wire_product("bitfinex", "tAVAX:UST");
    rejects([] { validate_wire_product("bitfinex", "fBTCUST"); }, "accepted non-spot Bitfinex product");
    rejects([] { validate_wire_product("bitfinex", "tBTCUSDT"); }, "accepted ambiguous Bitfinex product");
    rejects([] { validate_wire_product("bitfinex", "tTESTBTC:TESTUSD"); }, "accepted Bitfinex paper product");
    rejects([] { validate_wire_product("okx", "BTC-USDT-SWAP"); }, "accepted derivative product on spot channel");
    require(wire_product("bingx", "quick-old", "usdt") == "QUICK-OLD-USDT", "lost BingX hyphenated base");
    rejects([] { validate_wire_product("bingx", "QUICK--USDT"); }, "accepted empty BingX base segment");
    rejects([] { validate_wire_product("upbit", "KRW-BTC.15"); }, "accepted an Upbit channel suffix");
    rejects([] { validate_wire_product("kraken", "BTC//USD"); }, "accepted stray product separator");
    rejects([] { validate_wire_product("binance", "BTCUSDT@depth"); }, "accepted stream suffix inside product");
    rejects([] { validate_wire_product("bybit", "spot/BTCUSDT"); }, "accepted a product with a path segment");
    rejects([] { wire_product("mexc", "", "USDT"); }, "accepted empty base for concatenated product");
    rejects([] { validate_wire_product("mexc", string("BTC\xf0\x9f")); }, "accepted incomplete UTF-8 product");
    require(wire_product("mexc", "小狗", "usdt") == "小狗USDT", "lost exact UTF-8 product");
    require(wire_product("tokocrypto", "币安人生", "usdt") == "币安人生_USDT", "lost Tokocrypto UTF-8 product");
    require(wire_product("mexc", "gold(xaut)", "usdt") == "GOLD(XAUT)USDT", "lost native MEXC parenthesized base");
    validate_wire_product("mexc", "GOLD(XAUT)USDT");
    rejects([] { validate_wire_product("mexc", "GOLD(XAUT)"); }, "accepted missing quote after MEXC parentheses");
    rejects([] { validate_wire_product("mexc", "GOLD(XAUT)(X)USDT"); }, "accepted repeated MEXC parentheses");
    rejects([] { validate_wire_product("mexc", "GOLD(XAUT)USDT?topic=trade"); }, "accepted unsafe MEXC topic text");
    rejects([] { validate_wire_product("mexc", "GOLD(XAUTUSDT"); }, "accepted unbalanced MEXC parentheses");
    rejects([] { validate_wire_product("binance", "GOLD(XAUT)USDT"); }, "accepted MEXC-specific syntax on Binance");
    require(!wire_supported("gopax") && !live_book_supported("gopax") && !live_trade_supported("gopax") &&
                live_depth_limit("gopax") == 0 && !live_unavailability("gopax").empty(),
            "advertised GOPAX live feed without market evidence");
    rejects<WireSubscriptionRejected>([] { make_wire_feed("gopax", "BTC-KRW", true, {}); },
                                      "GOPAX book failure did not carry subscription reason");
    rejects<WireSubscriptionRejected>([] { make_wire_feed("gopax", "BTC-KRW", false, {}); },
                                      "GOPAX tape failure did not carry subscription reason");
    require(!wire_supported("missing") && !live_book_supported("missing") && !live_trade_supported("missing"),
            "unknown venue advertised live channels");
}

void books() {
    const auto bids = parse_wire(R"([[100.000000000000000001, 1e-20], [99, "4.250"]])");
    const auto asks = parse_wire(R"([[100.000000000000000002, "1.123e-20"], [110, 8]])");
    constexpr Millis received = 1700001330000LL;
    const auto book = wire_book(bids, asks, received - 7, received, 1);
    require(book.bids == parse_wire(R"([["100.000000000000000001", "1e-20"]])") &&
                book.asks == parse_wire(R"([["100.000000000000000002", "1.123e-20"]])"),
            "wire book changed exact prices and quantities or ignored cap");
    require(book.exchange_ms == received - 7 && book.transport.requested_ms == received &&
                book.transport.received_ms == received && book.transport.body.is_null() && !book.transport.http_ms,
            "wire book lost timestamp provenance");
    const auto untimed = wire_book(bids, asks, std::nullopt, received, 50);
    require(!untimed.exchange_ms && untimed.bids[1] == Json::array({"99", "4.250"}) &&
                untimed.asks[1] == Json::array({"110", "8"}),
            "wire book invented exchange time or lost integer normalization");
    const auto trial = [&](const Json &left, const Json &right) { wire_book(left, right, received, received, 1); };
    rejects([&] { trial(parse_wire(R"([[100, 1], [101, 1]])"), asks); }, "unsorted tail escaped depth cap");
    rejects([&] { trial(bids, parse_wire(R"([[101, 1], [101.00, 1]])")); }, "duplicate tail escaped cap");
    rejects([&] { trial(bids, parse_wire(R"([[101, 1], [102, 0]])")); }, "nonpositive tail escaped cap");
    rejects([&] { trial(bids, parse_wire(R"([[101, 1], [102, true]])")); }, "non-decimal tail escaped cap");
    rejects([&] { trial(bids, parse_wire(R"([[101, 1], [102, 1, 0]])")); }, "malformed tail escaped cap");
    rejects([&] { trial(bids, parse_wire(R"([[100.000000000000000001, 1]])")); }, "accepted locked book");
    rejects([&] { trial(bids, parse_wire(R"([[100, 1]])")); }, "accepted crossed book");
    rejects([&] { trial(Json::array(), asks); }, "accepted one-sided book");
    rejects([&] { wire_book(bids, asks, received, received, 0); }, "accepted zero depth limit");
    rejects([&] { wire_book(bids, asks, 0, received, 1); }, "accepted nonpositive exchange time");
    rejects([&] { wire_book(bids, asks, received + 2001, received, 1); }, "accepted future exchange time");
    rejects([&] { wire_book(bids, asks, std::nullopt, 0, 1); }, "accepted nonpositive receive time");
}

void trades() {
    constexpr auto id = std::numeric_limits<std::uint64_t>::max();
    constexpr Millis time = 1700001330000LL;
    const auto trade = wire_trade(id, "100.000000000000000001", 2, time, "sell", "taker");
    require(trade.at("id") == "18446744073709551615" && trade.at("price") == "100.000000000000000001" &&
                trade.at("amount") == "2" && trade.at("time_ms") == time && trade.at("side") == "sell" &&
                trade.at("side_basis") == "taker",
            "wire trade lost price, quantity, ID, time or side provenance");
    const auto unoriented = wire_trade("00000000-0000-4000-8000-000000000003", "5", "1e-19", time,
                                       nullptr, "unreported");
    require(unoriented.at("id") == "00000000-0000-4000-8000-000000000003" &&
                unoriented.at("side").is_null() && unoriented.at("side_basis") == "unreported",
            "wire trade lost an opaque ID or explicit unknown side");
    rejects([&] { wire_trade(nullptr, 5, 1, time, "buy", "taker"); }, "accepted missing native trade ID");
    rejects([&] { wire_trade(-1, 5, 1, time, "buy", "taker"); }, "accepted negative integer native trade ID");
    rejects([&] { wire_trade(" ", 5, 1, time, "buy", "taker"); }, "accepted blank trade ID");
    rejects([&] { wire_trade(1.5, 5, 1, time, "buy", "taker"); }, "accepted lossy native trade ID");
    rejects([&] { wire_trade(1, 5, "0", time, "buy", "taker"); }, "accepted zero quantity trade");
    rejects([&] { wire_trade(1, "5foo", 1, time, "buy", "taker"); }, "accepted partial trade price");
    rejects([] { wire_trade(1, 5, 1, 0, "buy", "taker"); }, "accepted nonpositive trade time");
    rejects([&] { wire_trade(1, 5, 1, time, "maker", "taker"); }, "accepted an unnormalized side");
    rejects([&] { wire_trade(1, 5, 1, time, nullptr, ""); }, "accepted an unsourced null side");
}
} // namespace

void test_wire() {
    products();
    books();
    trades();
}
