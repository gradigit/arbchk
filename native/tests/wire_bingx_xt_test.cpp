#include "arb/wire.hpp"
#include "../src/wire_gzip.hpp"

#include <array>
#include <stdexcept>

namespace arb {
WireFeed make_bingx_wire(const string &, bool, const Get &);
WireFeed make_xt_wire(const string &, bool, const Get &);
}

namespace {
using namespace arb;

constexpr Millis received = 1'700'001'509'000;

// Synthetic BTC/USDT frames with two levels per side.
const char *bingx_depth =
    R"({"code":0,"data":{"asks":[["102.00","1.200001"],["101.00","0.010001"]],"bids":[["100.00","0.020001"],["99.00","0.030001"]],"lastUpdateId":16000000001},"dataType":"BTC-USDT@depth100","success":true,"timestamp":1700001506430})";
const char *bingx_trade =
    R"({"code":0,"data":{"E":1700001508822,"T":1700001508809,"e":"trade","m":false,"p":"101.20","q":"0.050001","s":"BTC-USDT","t":"250000002"},"dataType":"BTC-USDT@trade","success":true,"timestamp":1700001508822})";
const char *xt_trade =
    R"({"topic":"trade","event":"trade@btc_usdt","data":{"s":"btc_usdt","i":"600000000000000001","t":1700001506347,"p":"100.10","q":"0.10001","b":true}})";

void check(bool success, const char *message) {
    if (!success)
        throw std::runtime_error(message);
}

template <class Exception = std::exception, class Action> void rejected(Action action, const char *message) {
    try {
        action();
    } catch (const Exception &) {
        return;
    }
    throw std::runtime_error(message);
}

string gzip_frame(const string &text) {
    z_stream stream{};
    if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        throw std::runtime_error("gzip fixture initialization failed");
    stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(text.data()));
    stream.avail_in = static_cast<uInt>(text.size());
    std::array<char, 8192> buffer{};
    stream.next_out = reinterpret_cast<Bytef *>(buffer.data());
    stream.avail_out = static_cast<uInt>(buffer.size());
    const auto status = deflate(&stream, Z_FINISH);
    const auto size = stream.total_out;
    deflateEnd(&stream);
    check(status == Z_STREAM_END, "fixture exceeded gzip output buffer");
    return {buffer.data(), size};
}

void bingx_cases() {
    auto feed = make_bingx_wire("BTC-USDT", true, {});
    const auto decode = [&](const string &text) { return feed.decode(gzip_frame(text), received); };
    check(feed.endpoint == "wss://open-api-ws.bingx.com/market" &&
              feed.subscribe == Json({{"id", "arb-spot-depth"}, {"reqType", "sub"}, {"dataType", "BTC-USDT@depth100"}}),
          "BingX limited depth subscription changed");
    const auto ack = decode(R"({"code":0,"id":"arb-spot-depth","msg":"SUCCESS","timestamp":1700001506416})");
    check(ack.confirmed && !ack.book && ack.trades.empty(), "BingX acknowledgement was confused with market data");
    check(decode("Ping").reply == "Pong" &&
              decode(R"({"ping":"00000000000040008000000000000001","time":"2023-11-15T06:38:26.693+0800"})").reply ==
                  "Pong" &&
              !feed.heartbeat,
          "BingX must answer decompressed application heartbeats");
    rejected<WireSubscriptionRejected>(
        [&] { decode(R"({"code":100400,"id":"arb-spot-depth","msg":"dataType is error","timestamp":1700001506416})"); },
        "BingX negative acknowledgement was not a subscription rejection");
    rejected([&] { decode(R"({"code":0,"id":"different","msg":"SUCCESS"})"); }, "BingX accepted unrelated ACK");
    rejected([&] { decode(R"({"ping":"test","dataType":"BTC-USDT@depth100","data":{}})"); },
             "BingX took a market envelope as a heartbeat");

    const auto first = decode(bingx_depth);
    check(first.book && first.sequence == 16'000'000'001 && first.book->exchange_ms == 1'700'001'506'430 &&
              first.book->asks.front() == Json::array({"101.00", "0.010001"}),
          "BingX snapshot did not normalize descending asks and retain exchange timestamp");
    auto book = parse_wire(bingx_depth);
    std::swap(book["data"]["asks"][0], book["data"]["asks"][1]);
    check(!decode(book.dump()).book, "reordered duplicate BingX snapshot refreshed freshness");
    book["data"]["bids"][0][1] = "0.020";
    rejected([&] { decode(book.dump()); }, "conflicting BingX sequence was accepted");
    book["data"]["lastUpdateId"] = 16'000'000'101;
    book["data"]["T"] = 1'700'001'506'724;
    book["data"]["bids"] = Json::array({Json::array({"100.00", "0.040001"})});
    const auto second = decode(book.dump());
    check(second.book && second.sequence == 16'000'000'101 && second.book->bids.size() == 1 &&
              second.book->exchange_ms == 1'700'001'506'724,
          "BingX full replacement failed to skip sequence numbers or retain source clock");
    rejected([&] { decode(bingx_depth); }, "BingX allowed a regressing sequence");
    book["data"]["lastUpdateId"] = 16'000'000'201;
    book["dataType"] = "ETH-USDT@depth100";
    rejected([&] { decode(book.dump()); }, "published another BingX product");
    book["dataType"] = "BTC-USDT@depth100";
    book["data"]["asks"] = {{"102.12", "0.02"}, {"101.93", "0.004"}, {"103.00", "0.02"}};
    rejected([&] { decode(book.dump()); }, "accepted a mixed-order BingX ask ladder");
    book["data"]["asks"] = Json::array();
    for (int i = 0; i < 101; ++i)
        book["data"]["asks"].push_back({std::to_string(101 + i), "0.01"});
    rejected([&] { decode(book.dump()); }, "accepted an out-of-contract BingX depth width");

    auto tape = make_bingx_wire("BTC-USDT", false, {});
    const auto trade = tape.decode(gzip_frame(bingx_trade), received);
    check(trade.confirmed && trade.trades.size() == 1 && trade.trades.front().at("id") == "250000002" &&
              trade.trades.front().at("side").is_null() && trade.trades.front().at("side_basis") == "unknown" &&
              trade.trades.front().at("bingx_m") == false &&
              trade.trades.front().at("time_ms") == 1'700'001'508'809,
          "BingX lost an individual print's ID or timestamp, or invented a taker side");
    auto batch = parse_wire(bingx_trade);
    auto earlier = batch.at("data");
    earlier["t"] = "250000001";
    earlier["T"] = 1'700'001'508'805;
    earlier["m"] = true;
    batch["data"] = Json::array({batch.at("data"), earlier});
    const auto trades = tape.decode(gzip_frame(batch.dump()), received).trades;
    check(trades.size() == 2 && trades.back().at("id") == "250000001" && trades.back().at("side").is_null() &&
              trades.back().at("bingx_m") == true,
          "BingX trade counter reordering lost an individual print");
    batch["data"][1]["s"] = "ETH-USDT";
    rejected([&] { tape.decode(gzip_frame(batch.dump()), received); }, "accepted a mixed BingX trade batch");
    batch["data"][1]["s"] = "BTC-USDT";
    batch["data"][1].erase("t");
    rejected([&] { tape.decode(gzip_frame(batch.dump()), received); }, "BingX accepted a missing print ID");
}

void xt_cases() {
    constexpr Millis xt_received = 1'700'002'098'945;
    constexpr std::uint64_t xt_seed = 1'700'000'000'010;
    int requests = 0;
    const Get get = [&](const string &url) {
        check(url == "https://sapi.xt.com/v4/public/depth?symbol=btc_usdt&limit=1000", "wrong XT seed endpoint");
        ++requests;
        return Response{Json{{"rc", 0},
                             {"result",
                              {{"symbol", "btc_usdt"},
                               {"lastUpdateId", xt_seed},
                               {"timestamp", xt_received - 100},
                               {"bids", Json::array({Json::array({"100.03", "1.00001"}),
                                                     Json::array({"100.01", "2.00001"})})},
                               {"asks", Json::array({Json::array({"101.06", "3.00001"}),
                                                     Json::array({"102.00", "4.00001"})})}}}},
                        xt_received - 110, xt_received - 100, {}};
    };
    auto feed = make_xt_wire("btc_usdt", true, get);
    const auto decode = [&](const string &text) { return feed.decode(text, xt_received); };
    check(feed.endpoint == "wss://stream.xt.com/public" && feed.subscribe.at("id") == "arb-spot-depth" &&
              feed.subscribe.at("method") == "subscribe" &&
              feed.subscribe.at("params") == Json::array({"depth_update@btc_usdt"}) && feed.heartbeat() == "ping" &&
              feed.heartbeat_seconds > 0 && feed.heartbeat_seconds < 60,
          "XT incremental depth subscription or periodic heartbeat changed");
    const auto ack = decode(R"({"id":"arb-spot-depth","code":0,"msg":"SUCCESS","method":"subscribe"})");
    check(ack.acknowledged && !ack.confirmed && !decode("pong").confirmed,
          "XT provisional acknowledgement or text pong was misidentified");
    rejected<WireSubscriptionRejected>(
        [&] { decode(R"({"id":"arb-spot-depth","code":400,"msg":"No enum constant","method":"subscribe"})"); },
        "XT negative acknowledgement was not a subscription rejection");
    auto delta = parse_wire(R"({"topic":"depth_update","event":"depth_update@btc_usdt","data":{"s":"btc_usdt","fi":1700000000010,"i":1700000000010,"t":1700002098592,"a":[["101.04","5.00001"]]}})");
    check(!decode(delta.dump()).book && requests == 1, "XT published a REST seed or a pre-seed update");
    delta["data"]["fi"] = xt_seed - 2;
    delta["data"]["i"] = xt_seed + 3;
    delta["data"]["t"] = xt_received - 50;
    delta["data"]["a"] = Json::array({Json::array({"100.06", "0.00900"})});
    delta["data"]["b"] = Json::array({Json::array({"100.0300", "0.00000"})});
    const auto overlap = delta;
    const auto first = decode(delta.dump());
    check(requests == 1 && first.book && first.sequence == xt_seed + 3 &&
              first.book->asks.front() == Json::array({"100.06", "0.00900"}) &&
              first.book->bids.front() == Json::array({"100.01", "2.00001"}) &&
              first.book->exchange_ms == xt_received - 50,
          "XT did not bridge the seed, delete the zeroed price or preserve the event timestamp");

    delta["data"]["fi"] = xt_seed + 4;
    delta["data"]["i"] = xt_seed + 5;
    delta["data"]["b"] = Json::array({Json::array({"100.02", "0.001"})});
    delta["data"].erase("a");
    const auto continued = decode(delta.dump());
    check(continued.book && continued.sequence == xt_seed + 5 &&
              continued.book->asks.front() == Json::array({"100.06", "0.00900"}) &&
              continued.book->bids.front() == Json::array({"100.02", "0.001"}),
          "XT did not apply an update with an unchanged ask side");
    auto invalid = delta;
    invalid["data"]["s"] = "eth_usdt";
    rejected([&] { decode(invalid.dump()); }, "accepted wrong XT depth symbol");
    rejected([&] { decode(delta.dump()); }, "accepted an XT sequence replay after bridging");

    auto new_feed = make_xt_wire("btc_usdt", true, get);
    rejected([&] { new_feed.decode(delta.dump(), xt_received); }, "XT published before bridging the seed interval");
    rejected([&] { new_feed.decode(overlap.dump(), xt_received); }, "corrupt XT epoch was reused after a sequence gap");

    new_feed = make_xt_wire("btc_usdt", true, get);
    invalid = overlap;
    invalid["data"]["a"] = Json::array({Json::array({"100.01", "1.0"})});
    rejected([&] { new_feed.decode(invalid.dump(), xt_received); }, "accepted a locked XT snapshot");
    new_feed = make_xt_wire("btc_usdt", true, get);
    invalid = overlap;
    invalid["data"]["t"] = xt_received + 2001;
    rejected([&] { new_feed.decode(invalid.dump(), xt_received); }, "accepted a future XT event timestamp");
    new_feed = make_xt_wire("btc_usdt", true, get);
    invalid = overlap;
    invalid["data"]["b"].push_back(Json::array({"100.03", "1.01"}));
    rejected([&] { new_feed.decode(invalid.dump(), xt_received); }, "accepted duplicate XT prices in one delta");

    auto tape = make_xt_wire("btc_usdt", false, {});
    const auto trade = tape.decode(xt_trade, received);
    check(tape.subscribe.at("params") == Json::array({"trade@btc_usdt"}) && trade.trades.size() == 1 &&
              trade.trades.front().at("id") == "600000000000000001" &&
              trade.trades.front().at("amount") == "0.10001" && trade.trades.front().at("side") == "sell" &&
              trade.trades.front().at("time_ms") == 1'700'001'506'347,
          "XT misreported an individual trade");
    auto row = parse_wire(xt_trade);
    row["data"]["i"] = 6'000'000'000'000'000'002ULL;
    row["data"]["b"] = false;
    const auto numeric = tape.decode(row.dump(), received).trades.front();
    check(numeric.at("id") == "6000000000000000002" && numeric.at("side") == "buy",
          "XT lost precision or inverted the wrong trade direction");
    row["data"]["b"] = 1;
    rejected([&] { tape.decode(row.dump(), received); }, "XT fabricated a taker side from a malformed maker flag");
    row["data"]["b"] = false;
    row["data"]["i"] = "1e10";
    rejected([&] { tape.decode(row.dump(), received); }, "XT accepted a malformed native trade ID");
    rejected([&] { tape.decode(string(detail::wire_gzip_limit + 1, ' '), received); },
             "XT accepted an oversized application message");
}

void xt_window_case() {
    auto bids = Json::array(), asks = Json::array();
    for (int index = 0; index < 1000; ++index) {
        bids.push_back(Json::array({std::to_string(2000 - index), "1"}));
        asks.push_back(Json::array({std::to_string(2001 + index), "1"}));
    }
    const Get get = [&](const string &) {
        return Response{Json{{"rc", 0},
                             {"result", {{"symbol", "btc_usdt"}, {"lastUpdateId", 100}, {"timestamp", received},
                                         {"bids", bids}, {"asks", asks}}}},
                        received - 1, received, {}};
    };
    auto snapshot = make_xt_wire("btc_usdt", true, get);
    auto delta = parse_wire(R"({"topic":"depth_update","event":"depth_update@btc_usdt","data":{"s":"btc_usdt","fi":101,"i":101,"t":1700001509000,"a":[["2001","2"]]}})");
    const auto book = snapshot.decode(delta.dump(), received).book;
    check(book && book->bids.size() == 50 && book->asks.size() == 50 &&
              book->asks.front() == Json::array({"2001", "2"}),
          "XT failed to publish the known top 50 levels");
    delta["data"]["fi"] = 102;
    delta["data"]["i"] = 1052;
    delta["data"]["b"] = Json::array({Json::array({"1000", "2"})});
    for (int price = 1050; price <= 2000; ++price)
        delta["data"]["b"].push_back(Json::array({std::to_string(price), "0"}));
    rejected([&] { snapshot.decode(delta.dump(), received); },
             "XT accepted a replacement level outside the fully synchronized price window");
}

void gzip_cases() {
    check(detail::inflate_wire_gzip(gzip_frame(string(detail::wire_gzip_limit, ' '))).size() ==
              detail::wire_gzip_limit,
          "gzip decoder rejects the exact output limit");
    const auto compressed = gzip_frame("Ping");
    rejected([&] { detail::inflate_wire_gzip(compressed + compressed); }, "gzip accepted a trailing gzip member");
    rejected([&] { detail::inflate_wire_gzip(compressed + "garbage"); }, "gzip accepted trailing bytes");
    rejected([&] { detail::inflate_wire_gzip(compressed.substr(0, compressed.size() - 1)); }, "gzip ignored trailer");
    rejected([&] { detail::inflate_wire_gzip("Ping"); }, "gzip accepted uncompressed text");
    rejected([&] { detail::inflate_wire_gzip(gzip_frame(string(detail::wire_gzip_limit + 1, ' '))); },
             "gzip accepted an oversized inflated payload");
}
} // namespace

void test_wire_bingx_xt() {
    gzip_cases();
    bingx_cases();
    xt_cases();
    xt_window_case();
}
