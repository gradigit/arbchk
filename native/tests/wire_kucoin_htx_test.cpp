#include "arb/wire.hpp"

#include <zlib.h>

namespace {
using namespace arb;

void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

template <typename F> void rejects(F test) {
    try {
        test();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("invalid KuCoin or HTX frame accepted");
}

string gzip(const string &body) {
    z_stream stream{};
    check(deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, MAX_WBITS + 16, 8, Z_DEFAULT_STRATEGY) ==
              Z_OK,
          "gzip fixture initialization failed");
    string out(deflateBound(&stream, static_cast<uLong>(body.size())), '\0');
    stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(body.data()));
    stream.avail_in = static_cast<uInt>(body.size());
    stream.next_out = reinterpret_cast<Bytef *>(out.data());
    stream.avail_out = static_cast<uInt>(out.size());
    const auto status = deflate(&stream, Z_FINISH);
    const auto size = stream.total_out;
    deflateEnd(&stream);
    check(status == Z_STREAM_END, "gzip fixture compression failed");
    out.resize(size);
    return out;
}
} // namespace

void test_wire_kucoin_htx() {
    using namespace arb;
    constexpr Millis received = 1700001416342;
    check(wire_product("kucoin", "btc", "Usdt") == "BTC-USDT" && live_depth_limit("kucoin") == 50 &&
              wire_product("htx", "BTC", "Usdt") == "btcusdt" && live_depth_limit("htx") == 150,
          "KuCoin and HTX native product routing and depth bounds");
    auto kucoin = make_wire_feed("kucoin", "BTC-USDT", true, {});
    check(kucoin.endpoint == "wss://x-push-spot.kucoin.com/" && kucoin.subscribe.at("channel") == "obu" &&
              kucoin.subscribe.at("symbol") == "BTC-USDT" && kucoin.subscribe.at("tradeType") == "SPOT" &&
              kucoin.subscribe.at("depth") == "50",
          "KuCoin direct book subscription");
    check(kucoin.heartbeat_seconds > 0 && kucoin.heartbeat_seconds < 18 &&
              parse_wire(*kucoin.heartbeat()).at("type") == "ping",
          "KuCoin application heartbeat");
    check(!kucoin.decode(R"({"message":"welcome","sessionId":"example","pingInterval":18000})", received)
                  .confirmed &&
              !kucoin.decode(R"({"id":"arbchk-ping","type":"pong","ts":1700001416230637750})", received)
                   .confirmed &&
              kucoin.decode(R"({"id":"arbchk","result":true})", received).confirmed,
          "KuCoin welcome, pong and acknowledgment");
    check(kucoin.heartbeat().has_value(), "matching KuCoin pong clears the outstanding ping");
    kucoin.decode(R"({"id":"another-ping","type":"pong","ts":1700001416230637750})", received);
    rejects([&] { kucoin.heartbeat(); });
    kucoin.decode(R"({"id":"arbchk-ping","type":"pong","ts":1700001416230637750})", received);
    rejects([&] { kucoin.decode(R"({"id":"wrong","result":true})", received); });
    rejects([&] { kucoin.decode(R"({"id":"arbchk","result":false})", received); });

    // The snapshot fixture carries match-engine nanoseconds on d.M and a separate push timestamp on P.
    const auto kucoin_book = parse_wire(R"({"T":"obu.SPOT","dp":"50","t":"snapshot","P":1700001416314438061,
        "d":{"C":42000000001,"M":1700001416294000000,"O":42000000001,"s":"BTC-USDT",
        "b":[["100.1","0.01000001"],["99.1","0.0200001"]],
        "a":[["100.2","0.03000001"],["101.1","0.04000001"]]}})");
    const auto snapshot = kucoin.decode(kucoin_book.dump(), received);
    check(snapshot.confirmed && snapshot.sequence == 42000000001ULL && snapshot.book &&
              snapshot.book->exchange_ms == 1700001416294LL &&
              snapshot.book->transport.received_ms == received &&
              snapshot.book->bids.at(0).at(0) == "100.1" && snapshot.book->asks.at(0).at(1) == "0.03000001",
          "KuCoin snapshot axes, sequence and match time");
    check(!kucoin.decode(kucoin_book.dump(), received + 1).book, "duplicate KuCoin snapshot published");
    auto later_kucoin = kucoin_book;
    later_kucoin["d"]["C"] = later_kucoin["d"]["O"] = 42000000021ULL;
    check(kucoin.decode(later_kucoin.dump(), received + 2).book.has_value(), "KuCoin snapshot sequence jump");
    check(!kucoin.decode(kucoin_book.dump(), received + 3).book, "older KuCoin snapshot published");
    auto invalid_kucoin = later_kucoin;
    invalid_kucoin["d"]["s"] = "ETH-USDT";
    rejects([&] { kucoin.decode(invalid_kucoin.dump(), received); });
    invalid_kucoin = later_kucoin;
    invalid_kucoin["t"] = "delta";
    rejects([&] { kucoin.decode(invalid_kucoin.dump(), received); });
    invalid_kucoin = later_kucoin;
    invalid_kucoin["d"]["O"] = 42;
    rejects([&] { kucoin.decode(invalid_kucoin.dump(), received); });
    invalid_kucoin = later_kucoin;
    invalid_kucoin["d"]["a"][0][0] = "100.1";
    rejects([&] { kucoin.decode(invalid_kucoin.dump(), received); });

    auto kucoin_tape = make_wire_feed("kucoin", "BTC-USDT", false, {});
    check(kucoin_tape.subscribe.at("channel") == "trade" && !kucoin_tape.subscribe.contains("depth"),
          "KuCoin individual-trade subscription");
    const auto kucoin_trade = parse_wire(R"({"T":"trade.SPOT","P":1700001416326647611,
      "d":{"E":25000000000000001,"M":1700001416325000000,"S":"buy","p":"100.2","q":"0.05000001",
      "s":"BTC-USDT","ti":"25000000000000001"}})");
    const auto fill = kucoin_tape.decode(kucoin_trade.dump(), received);
    check(fill.confirmed && fill.trades.size() == 1 && fill.trades[0].at("id") == "25000000000000001" &&
              fill.trades[0].at("time_ms") == 1700001416325LL && fill.trades[0].at("price") == "100.2" &&
              fill.trades[0].at("amount") == "0.05000001" && fill.trades[0].at("side") == "buy" &&
              fill.trades[0].at("side_basis") == "taker",
          "KuCoin trade identity, exact decimals and taker side");
    rejects([&] { kucoin_tape.decode(kucoin_book.dump(), received); });

    auto htx = make_wire_feed("htx", "btcusdt", true, {});
    check(htx.endpoint == "wss://api.huobi.pro/ws" &&
              htx.subscribe.at("sub") == "market.btcusdt.depth.step0" && !htx.heartbeat,
          "HTX unaggregated snapshot subscription and server-driven heartbeat");
    const auto ping = gzip(R"({"ping":1700001339503})");
    const auto pong = htx.decode(ping, received);
    check(!pong.confirmed && pong.reply && parse_wire(*pong.reply).at("pong") == 1700001339503LL,
          "HTX echoes the gzip heartbeat timestamp");
    const auto ack = gzip(R"({"id":"arbchk","status":"ok","subbed":"market.btcusdt.depth.step0",
                           "ts":1700001338283})");
    check(htx.decode(ack, received).confirmed, "HTX gzip acknowledgment");
    rejects([&] {
        htx.decode(gzip(R"({"id":"arbchk","status":"ok","subbed":"market.ethusdt.depth.step0"})"), received);
    });
    rejects(
        [&] { htx.decode(gzip(R"({"id":"arbchk","status":"error","err-code":"bad-request"})"), received); });
    rejects([&] { htx.decode(ping.substr(0, ping.size() - 1), received); });
    rejects([&] { htx.decode(ping + ack, received); });
    rejects([&] { htx.decode(gzip(string(600 * 1024, ' ')), received); });

    const auto htx_book = gzip(R"({"ch":"market.btcusdt.depth.step0","ts":1700001337878,
      "tick":{"bids":[[100.01,1.23E-4],[99.01,0.04001]],"asks":[[101.01,1.23E-4],[102.01,0.01]],
      "version":190000000001,"ts":1700001337000}})");
    const auto htx_snapshot = htx.decode(htx_book, received);
    check(htx_snapshot.book && htx_snapshot.sequence == 190000000001ULL &&
              htx_snapshot.book->exchange_ms == 1700001337000LL &&
              htx_snapshot.book->bids.at(0) == Json::array({"100.01", "1.23E-4"}) &&
              htx_snapshot.book->asks.at(0) == Json::array({"101.01", "1.23E-4"}),
          "HTX gzip book axes, exact numeric tokens and exchange timestamp");
    check(!htx.decode(htx_book, received + 1).book, "duplicate HTX version published");
    Json bids = Json::array(), asks = Json::array();
    for (int level = 0; level < 150; ++level) {
        bids.push_back(Json::array({200 - level, 1}));
        asks.push_back(Json::array({201 + level, 1}));
    }
    const Json full = {
        {"ch", "market.btcusdt.depth.step0"},
        {"tick", {{"bids", bids}, {"asks", asks}, {"version", 190000000021ULL}, {"ts", received}}}};
    const auto full_book = htx.decode(gzip(full.dump()), received + 2).book;
    check(full_book && full_book->bids.size() == 150 && full_book->asks.size() == 150,
          "HTX 150 distinct levels preserved on each side");
    check(!htx.decode(htx_book, received + 3).book, "older HTX version published");
    auto invalid_htx = full;
    invalid_htx["tick"]["asks"][149][0] = 200;
    rejects([&] { htx.decode(gzip(invalid_htx.dump()), received); });

    auto htx_tape = make_wire_feed("htx", "btcusdt", false, {});
    check(htx_tape.subscribe.at("sub") == "market.btcusdt.trade.detail", "HTX individual-trade subscription");
    const auto packed_tape = gzip(R"({"ch":"market.btcusdt.trade.detail","ts":1700001335667,"tick":{
      "id":190000000002,"ts":1700001335665,"data":[
      {"id":1900000000000000000000000001,"ts":1700001335665,"tradeId":100000000002,"amount":0.001001,
       "price":101.1,"direction":"buy","isRpiTrade":false},
      {"id":1900000000000000000000000002,"ts":1700001335661,"tradeId":100000000001,"amount":0.00013,
       "price":101.0,"direction":"sell","isRpiTrade":false}]}})");
    const auto batch = htx_tape.decode(packed_tape, received);
    check(batch.confirmed && batch.trades.size() == 2 && batch.trades[0].at("id") == "100000000002" &&
              batch.trades[0].at("price") == "101.1" && batch.trades[0].at("amount") == "0.001001" &&
              batch.trades[0].at("time_ms") == 1700001335665LL && batch.trades[0].at("side") == "buy" &&
              batch.trades[1].at("id") == "100000000001" &&
              batch.trades[1].at("time_ms") == 1700001335661LL && batch.trades[1].at("side") == "sell" &&
              batch.trades[1].at("side_basis") == "taker",
          "HTX batch expands to individual fills with exact amounts, unique IDs and taker sides");
    rejects([&] { htx.decode(packed_tape, received); });
}
