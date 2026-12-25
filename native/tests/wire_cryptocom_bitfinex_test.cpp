#include "arb/wire.hpp"
#include "arb/quotes.hpp"
#include <algorithm>

namespace {
using namespace arb;

constexpr Millis observed_ms = 1700001467000;

void check(bool ok, const char *reason) {
    if (!ok)
        throw std::runtime_error(reason);
}

template <class Error = std::exception, class Test> void rejected(Test test, const char *reason) {
    try {
        test();
    } catch (const Error &) {
        return;
    }
    throw std::runtime_error(reason);
}

WireFrame decode(WireFeed &feed, const string &raw) {
    return feed.decode(raw, observed_ms);
}

WireFeed spot_feed(const string &venue, const string &product, const string &base, bool book) {
    const Market selected{product, base, "USDT", "spot", true};
    return make_wire_feed(venue, product, book, {}, &selected);
}

Json crypto_trade(Millis id, const char *product) {
    return {{"id", id},
            {"method", "subscribe"},
            {"code", 0},
            {"result",
             {{"instrument_name", "BTC_USDT"}, {"subscription", "trade.BTC_USDT"}, {"channel", "trade"},
              {"data",
               Json::array({{{"i", product}, {"d", "1000000000000000001"}, {"p", "100.04"},
                             {"q", "0.10001"}, {"t", 1700001466002}, {"s", "BUY"}}})}}}};
}

void test_crypto() {
    auto feed = spot_feed("cryptocom", "BTC_USDT", "BTC", true);
    check(feed.endpoint == "wss://stream.crypto.com/exchange/v1/market", "bad Crypto.com endpoint");
    const auto params = feed.open_subscription(observed_ms);
    check(params.at("nonce") == observed_ms && feed.open_subscription(observed_ms + 100).at("nonce") ==
              observed_ms + 100 &&
              params.at("params").at("channels") == Json::array({"book.BTC_USDT.50"}) &&
              params.at("params").at("book_subscription_type") == "SNAPSHOT" &&
              params.at("params").at("book_update_frequency") == 500,
          "bad Crypto.com snapshot request");
    const auto heartbeat = decode(feed, R"({"id":1700001466333,"method":"public/heartbeat","code":0})");
    check(heartbeat.reply && parse_wire(*heartbeat.reply) ==
              parse_wire(R"({"id":1700001466333,"method":"public/respond-heartbeat"})") && !heartbeat.confirmed,
          "Crypto.com heartbeat did not echo the request id");
    auto ack = decode(feed, R"({"id":1,"method":"subscribe","code":0,"channel":"book.BTC_USDT.50"})");
    check(ack.confirmed && !ack.book, "Crypto.com acknowledgement emitted a book");
    const string push = R"({"id":-1,"method":"subscribe","code":0,"result":{
        "instrument_name":"BTC_USDT","subscription":"book.BTC_USDT.50","channel":"book","depth":50,
        "data":[{"asks":[["101.01","0.00401","2"],["102.00","0.00400","1"]],
                "bids":[["100.00","0.00500","1"],["99.90","0.00600","1"]],
                "t":1700001466792,"tt":1700001466786,"u":400000000000001,"cs":0}]}})";
    const auto snapshot = decode(feed, push);
    check(snapshot.book && snapshot.book->bids.front() == Json::array({"100.00", "0.00500"}) &&
              snapshot.book->asks.back() == Json::array({"102.00", "0.00400"}) &&
              snapshot.sequence == 400000000000001 && snapshot.book->exchange_ms == 1700001466786,
          "Crypto.com lost book depth, precision, time, or sequence");
    check(decode(feed, push).book.has_value(), "Crypto.com rejected periodic unchanged snapshot");
    auto next = parse_wire(push);
    next["result"]["data"][0]["u"] = 400000000000101ULL;
    next["result"]["data"][0]["bids"][0][1] = "5";
    check(decode(feed, next.dump()).book->bids.front().at(1) == "5", "Crypto.com stalled on sequence jump");
    rejected([&] { decode(feed, push); }, "Crypto.com accepted a regressed book snapshot");
    auto fresh = spot_feed("cryptocom", "BTC_USDT", "BTC", true);
    check(decode(fresh, push).book.has_value(), "Crypto.com retained sequence across new session");
    next["result"]["channel"] = "book.update";
    rejected([&] { decode(fresh, next.dump()); }, "Crypto.com published a partial update as full depth");
    next = parse_wire(push);
    next["result"]["instrument_name"] = "BTC_USD";
    rejected([&] { decode(fresh, next.dump()); }, "Crypto.com accepted the wrong settlement product");

    auto tape = spot_feed("cryptocom", "BTC_USDT", "BTC", false);
    check(tape.subscribe.at("params").at("channels") == Json::array({"trade.BTC_USDT"}),
          "Crypto.com tape requested incorrect product");
    ack = decode(tape, crypto_trade(1, "BTC_USDT").dump());
    check(ack.confirmed && ack.trades.empty(), "Crypto.com replayed subscribe-time trade history");
    const auto trade = decode(tape, crypto_trade(-1, "BTC_USDT").dump()).trades.at(0);
    check(trade.at("id") == "1000000000000000001" && trade.at("amount") == "0.10001" &&
              trade.at("side") == "buy" && trade.at("side_basis") == "taker" && trade.at("time_ms") == 1700001466002,
          "Crypto.com lost its native trade data");
    auto batch = crypto_trade(-1, "BTC_USDT");
    auto &rows = batch.at("result").at("data");
    auto sell = rows.front();
    sell["d"] = "1000000000000000002";
    sell["s"] = "SELL";
    rows.push_back(sell);
    const auto published = decode(tape, batch.dump()).trades;
    check(published.size() == 2 && published.back().at("side") == "sell" &&
              published.back().at("id") == "1000000000000000002",
          "Crypto.com dropped or aggregated individual executions in a message");
    rejected([&] { decode(tape, crypto_trade(-1, "BTC_USD").dump()); },
             "Crypto.com accepted a trade for the wrong product");
    auto wrong_side = crypto_trade(-1, "BTC_USDT");
    wrong_side["result"]["data"][0]["s"] = "sideways";
    rejected([&] { decode(tape, wrong_side.dump()); }, "Crypto.com accepted an invalid taker side");
    rejected<WireSubscriptionRejected>(
        [&] { decode(tape, R"({"id":1,"method":"subscribe","code":209,"message":"INVALID_INSTRUMENT"})"); },
        "Crypto.com did not report a permanent product rejection");
    try {
        decode(tape, R"({"id":1,"method":"subscribe","code":42901,"message":"TOO_MANY_REQUESTS"})");
        throw std::logic_error("Crypto.com ignored its application rate-limit status");
    } catch (const WireSubscriptionRejected &) {
        throw std::runtime_error("Crypto.com made a rate limit terminal");
    } catch (const std::runtime_error &) {
    }
}

const string bitfinex_book_ack = R"({"event":"subscribed","channel":"book","symbol":"tAVAX:UST",
    "pair":"AVAX:UST","chanId":123,"prec":"P0","freq":"F0","len":"25"})";
const string bitfinex_book_config = R"({"event":"conf","status":"OK","flags":537100288})";
const string bitfinex_book_snapshot =
    "[123,[[99,1,1.00],[98,2,3],[100,1,-2.00],[102,1,-4]],2,1700001466248]";

WireFeed bitfinex_book() {
    auto feed = spot_feed("bitfinex", "tAVAX:UST", "AVAX", true);
    check(feed.endpoint == "wss://api-pub.bitfinex.com/ws/2" && feed.subscribe.at("event") == "conf" &&
              feed.subscribe.at("flags") == 537100288, "bad Bitfinex v2 book setup");
    const auto conf = decode(feed, bitfinex_book_config);
    const auto request = parse_wire(*conf.reply);
    check(request.at("event") == "subscribe" && request.at("symbol") == "tAVAX:UST" &&
              request.at("channel") == "book" && request.at("len") == "25" && request.at("prec") == "P0" &&
              request.at("freq") == "F0",
          "Bitfinex did not wait for config before sending the native book subscription");
    const auto early_heartbeat = decode(feed, "[123,\"hb\",1,1700001466230]");
    check(!early_heartbeat.confirmed && !early_heartbeat.book, "Bitfinex heartbeat confirmed a product");
    check(decode(feed, bitfinex_book_ack).confirmed, "Bitfinex did not bind the verified book channel");
    return feed;
}

void test_bitfinex() {
    auto feed = bitfinex_book();
    const auto first = decode(feed, bitfinex_book_snapshot);
    check(first.book && first.sequence == 2 && first.book->exchange_ms == 1700001466248 &&
              first.book->bids.front() == Json::array({"99", "1.00"}) &&
              first.book->asks.back() == Json::array({"102", "4"}),
          "Bitfinex book snapshot changed the exact depth or time");
    check(!decode(feed, "[123,\"cs\",1403891965,3,1700001466300]").book, "checksum republished Bitfinex book");
    const auto changed = decode(feed, "[123,[[99,0,1],[98,0,1],[99.5,1,4],[97,1,7],[100,2,-1.25]],"
                                      "4,1700001466400]");
    check(changed.book && changed.sequence == 4 && changed.book->bids.size() == 2 &&
              changed.book->bids.front() == Json::array({"99.5", "4"}) &&
              changed.book->bids.back() == Json::array({"97", "7"}) &&
              changed.book->asks.front() == Json::array({"100", "1.25"}),
          "Bitfinex batch lost a deletion, insertion, or same-side replacement");
    check(!decode(feed, "[123,\"cs\",990210632,5,1700001466490]").book, "Bitfinex valid CRC produced a book");
    check(decode(feed, "[123,[[96,1,5]],6,1700001466491]").book.has_value(), "Bitfinex lost single-level batch");
    check(!decode(feed, "[123,\"cs\",-183678379,7,1700001466492]").book, "Bitfinex rejected signed CRC");
    rejected([&] { decode(feed, "[123,\"cs\",1,8,1700001466500]"); }, "Bitfinex accepted wrong CRC");

    feed = bitfinex_book();
    rejected([&] { decode(feed, "[123,[99,1,4],2,1700001466300]"); },
             "Bitfinex applied a delta before its first snapshot");
    feed = bitfinex_book();
    check(decode(feed, bitfinex_book_snapshot).book.has_value(), "Bitfinex retained state on reconnect");
    rejected([&] { decode(feed, "[123,[98,1,4],4,1700001466300]"); }, "Bitfinex accepted sequence gap");
    feed = bitfinex_book();
    rejected([&] { decode(feed, "[321,[[99,1,1],[100,1,-1]],2,1700001466300]"); },
             "Bitfinex accepted another channel's book");
    feed = spot_feed("bitfinex", "tBTCUST", "BTC", true);
    decode(feed, bitfinex_book_config);
    rejected([&] { decode(feed, bitfinex_book_ack); }, "Bitfinex accepted a different native symbol");
    rejected([&] { decode(feed, R"({"event":"info","code":20051})"); },
             "Bitfinex server restart did not invalidate the channel");

    auto tape = spot_feed("bitfinex", "tBTCUST", "BTC", false);
    check(tape.subscribe.at("flags") == 98304, "Bitfinex tape has incorrect flag options");
    auto config = decode(tape, R"({"event":"conf","status":"OK","flags":98304})");
    check(config.reply && parse_wire(*config.reply).at("symbol") == "tBTCUST",
          "Bitfinex tape requested the wrong native symbol");
    check(decode(tape, R"({"event":"subscribed","channel":"trades","symbol":"tBTCUST","pair":"BTCUST","chanId":12})")
              .confirmed,
          "Bitfinex tape did not acknowledge the subscription");
    check(decode(tape, "[12,[[1001,1700001465927,0.00100002,100]],1,1700001466248]")
              .trades.empty(),
          "Bitfinex replayed recent history from before subscribe");
    const auto fill = decode(tape, "[12,\"te\",[1002,1700001466536,-2.001e-05,101],2,1700001466538]")
                          .trades.front();
    check(fill.at("id") == "1002" && fill.at("amount") == "2.001e-05" && fill.at("side") == "sell" &&
              fill.at("side_basis") == "taker" && fill.at("time_ms") == 1700001466536,
          "Bitfinex dropped the native trade id, precision, time, or side");
    check(decode(tape, "[12,\"tu\",[1002,1700001466536,-2.001e-05,101],3,1700001466540]")
              .trades.empty(),
          "Bitfinex published a duplicate trade confirmation");
    rejected([&] { decode(tape, "[12,\"te\",[1003,1700001466537,0.005,101],5,1700001466539]"); },
             "Bitfinex tape missed a sequence gap");
}

void test_bitfinex_catalog() {
    const Json products = parse_wire(R"([["BTCUST","BTCUSD","AVAX:UST","TESTBTC:TESTUSDT"],["BTCF0:USTF0"],
        [["UST","USDt"],["USE","USDt"],["TESTBTC","BTC"],["TESTUSDT","USDt"]],[["BTCF0","BTC"],["USTF0","UST"]],[]])");
    const auto fixture = [](Json catalog) -> Get {
        return [catalog = std::move(catalog)](const string &url) -> Response {
            if (url == "https://api-pub.bitfinex.com/v2/platform/status")
                return {Json::array({1}), 0, 0, std::nullopt};
            check(url.starts_with("https://api-pub.bitfinex.com/v2/conf/pub:list:pair:exchange"), "bad catalog URL");
            return {catalog, 0, 0, std::nullopt};
        };
    };
    const auto get = fixture(products);
    const auto adapters = extra_a();
    const auto venue = std::ranges::find(adapters, string("bitfinex"), &Adapter::id);
    check(venue != adapters.end(), "missing Bitfinex adapter");
    const auto resolve = [&](const string &asset, const string &quote, const Get &client) {
        ScanOptions options;
        options.asset = asset;
        options.quote = quote;
        return detail::resolve_live_market(*venue, options, client).product;
    };
    check(resolve("BTC", "USDT", get) == "tBTCUST" &&
              resolve("AVAX", "USDT", get) == "tAVAX:UST" &&
              resolve("BTC", "USD", get) == "tBTCUSD",
          "Bitfinex resolver missed aliases, guessed quote, or omitted its native separator");
    check(make_wire_feed("bitfinex", "tBTCUST", false, get).endpoint == "wss://api-pub.bitfinex.com/ws/2",
          "Bitfinex native tape rejected a listed spot pair");
    rejected<WireSubscriptionRejected>([&] { make_wire_feed("bitfinex", "tBTCF0:USTF0", false, get); },
                                       "Bitfinex subscribed a derivative as a spot tape");
    rejected<WireSubscriptionRejected>([&] { make_wire_feed("bitfinex", "tETHUST", false, get); },
                                       "Bitfinex accepted a nonexistent native symbol");
    rejected<detail::MissingLiveMarket>([&] { resolve("BTC", "UST", get); },
                                       "Bitfinex mistook native UST for a user-requested UST asset");
    auto overlapping = products;
    overlapping.at(0).push_back("BTCUSE");
    const auto ambiguous = fixture(overlapping);
    rejected<detail::MissingLiveMarket>([&] { resolve("BTC", "USDT", ambiguous); },
                                       "Bitfinex picked a native symbol from ambiguous aliases");
    auto broken = products;
    broken.at(0).push_back("BADUSDT");
    const auto incomplete = fixture(broken);
    rejected([&] { resolve("BTC", "USDT", incomplete); },
             "Bitfinex ignored an incomplete catalog when resolving aliases");
}

void test_crypto_catalog() {
    const Get get = [](const string &url) -> Response {
        check(url == "https://api.crypto.com/exchange/v1/public/get-instruments", "bad Crypto.com catalog URL");
        return {parse_wire(R"({"code":0,"result":{"data":[
            {"symbol":"BTC_USDT","inst_type":"CCY_PAIR","base_ccy":"BTC","quote_ccy":"USDT","tradable":true},
            {"symbol":"BTC_USD","inst_type":"CCY_PAIR","base_ccy":"BTC","quote_ccy":"USD","tradable":true},
            {"symbol":"ETH_USDT","inst_type":"PERPETUAL_SWAP","base_ccy":"ETH","quote_ccy":"USDT","tradable":true},
            {"symbol":"SOL_USDT","inst_type":"CCY_PAIR","base_ccy":"SOL","quote_ccy":"USD","tradable":true}]}})"),
                0, 0, std::nullopt};
    };
    const auto verified = make_wire_feed("cryptocom", "BTC_USDT", false, get);
    check(verified.subscribe.at("params").at("channels") == Json::array({"trade.BTC_USDT"}),
          "Crypto.com failed exact spot catalog match");
    rejected<WireSubscriptionRejected>([&] { make_wire_feed("cryptocom", "ETH_USDT", false, get); },
                                       "Crypto.com subscribed a derivative as a spot tape");
    rejected<WireSubscriptionRejected>([&] { make_wire_feed("cryptocom", "SOL_USDT", false, get); },
                                       "Crypto.com accepted metadata for a different settlement currency");
    rejected<WireSubscriptionRejected>([&] { make_wire_feed("cryptocom", "BTC_EUR", false, get); },
                                       "Crypto.com subscribed a nonexistent native spot product");
}
} // namespace

void test_wire_cryptocom_bitfinex() {
    test_crypto();
    test_bitfinex();
    test_bitfinex_catalog();
    test_crypto_catalog();
}
