#include "arb/wire.hpp"

#include <stdexcept>

namespace arb {
WireFeed make_coinone_wire(const string &, bool, const Get &);
WireFeed make_digitalx_wire(const string &, bool, const Get &);
} // namespace arb

namespace {
using namespace arb;
constexpr Millis market_ms = 1700001330000LL;
constexpr Millis received_ms = market_ms + 100;

void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

void rejects(const WireFeed &feed, const Json &message, const char *description,
             bool subscription_error = false) {
    try {
        feed.decode(message.dump(), received_ms);
    } catch (const WireSubscriptionRejected &) {
        check(subscription_error, description);
        return;
    } catch (const std::exception &) {
        check(!subscription_error, description);
        return;
    }
    throw std::runtime_error(description);
}

WireFrame decode(const WireFeed &feed, const Json &message) {
    return feed.decode(message.dump(), received_ms);
}

Json level(const char *price, const char *qty) {
    return {{"price", price}, {"qty", qty}};
}

void coinone_book() {
    const auto feed = make_coinone_wire("KRW/BTC", true, {});
    check(feed.endpoint == "wss://stream.coinone.co.kr" && feed.subscribe.at("request_type") == "SUBSCRIBE" &&
              feed.subscribe.at("channel") == "ORDERBOOK" &&
              feed.subscribe.at("topic").at("quote_currency") == "KRW" &&
              feed.subscribe.at("topic").at("target_currency") == "BTC",
          "wrong Coinone subscription");
    check(feed.heartbeat_seconds > 0 && feed.heartbeat() == R"({"request_type":"PING"})" &&
              !decode(feed, {{"response_type", "PONG"}}).confirmed &&
              !decode(feed, {{"response_type", "CONNECTED"}}).confirmed,
          "Coinone heartbeat or connection acknowledgment");

    Json ack = {{"response_type", "SUBSCRIBED"},
                {"channel", "ORDERBOOK"},
                {"data", {{"quote_currency", "KRW"}, {"target_currency", "BTC"}}}};
    const auto acknowledged = decode(feed, ack);
    check(acknowledged.acknowledged && !acknowledged.confirmed, "Coinone subscription acknowledgment");
    ack["data"]["target_currency"] = "ETH";
    rejects(feed, ack, "accepted mismatched Coinone acknowledgment");
    rejects(feed, {{"response_type", "ERROR"}, {"error_code", 160012}}, "Coinone subscription error", true);
    auto message = parse_wire(R"({
      "response_type":"DATA","channel":"ORDERBOOK","data":{
        "quote_currency":"KRW","target_currency":"BTC","timestamp":1700001330000,
        "id":"1700001330000001",
        "bids":[{"price":"102","qty":"0.00000001"},{"price":"101","qty":"1"}],
        "asks":[{"price":"104","qty":"1"},{"price":"103","qty":"0.002"}]
      }
    })");
    const auto first = decode(feed, message);
    check(first.book && first.confirmed && first.sequence == 1700001330000001ULL &&
              first.book->exchange_ms == market_ms && first.book->transport.received_ms == received_ms &&
              first.book->bids.at(0) == Json::array({"102", "0.00000001"}) &&
              first.book->asks.at(0) == Json::array({"103", "0.002"}),
          "lost Coinone book orientation, decimals or provenance");
    check(!decode(feed, message).book, "duplicate Coinone book published");

    auto &data = message["data"];
    data["id"] = "1700001330050001";
    data["timestamp"] = market_ms + 50;
    data["bids"] = Json::array({level("101", "3")});
    data["asks"] = Json::array({level("105", "4")});
    const auto replacement = decode(feed, message);
    check(replacement.book && replacement.sequence == 1700001330050001ULL &&
              replacement.book->bids.size() == 1 && replacement.book->bids.at(0).at(0) == "101" &&
              replacement.book->asks.size() == 1 && replacement.book->asks.at(0).at(0) == "105",
          "Coinone full replacement treated as delta");
    data["id"] = "1700001330010001";
    check(!decode(feed, message).book, "older Coinone book published");
    check(decode(make_coinone_wire("KRW/BTC", true, {}), message).book.has_value(),
          "Coinone reconnect retained previous sequence");
    data["id"] = "1700001330060001";
    data["asks"] = Json::array({level("102", "4"), level("103", "2")});
    rejects(feed, message, "accepted unsorted Coinone ladder");
    data["asks"] = Json::array({level("101", "4")});
    rejects(feed, message, "accepted crossed Coinone book");
    data["asks"] = Json::array({level("105", "0")});
    rejects(feed, message, "accepted Coinone zero quantity");
    data["asks"] = Json::array({level("105", "4")});
    data["timestamp"] = "1700001330060bad";
    rejects(feed, message, "accepted partial Coinone timestamp");
    data["timestamp"] = market_ms + 60;
    check(decode(feed, message).book.has_value(), "invalid Coinone message advanced the book sequence");
    data["id"] = "1700001330070001";
    data["timestamp"] = market_ms + 70;
    data["asks"] = Json::array();
    data["bids"] = Json::array();
    for (int i = 0; i < 17; ++i) {
        data["asks"].push_back({{"price", std::to_string(218 - i)}, {"qty", "1"}});
        data["bids"].push_back({{"price", std::to_string(201 - i)}, {"qty", "1"}});
    }
    const auto capped = decode(feed, message);
    check(capped.book && capped.book->asks.size() == 16 && capped.book->bids.size() == 16 &&
              capped.book->asks.front().at(0) == "202" && capped.book->bids.front().at(0) == "201",
          "Coinone depth cap removed best levels");
}

void coinone_trades() {
    const auto feed = make_coinone_wire("KRW/BTC", false, {});
    check(feed.subscribe.at("channel") == "TRADE", "wrong Coinone trade channel");
    const auto invalid = make_coinone_wire("KRW/ARBCHECKREVIEWINVALID", false, {});
    const Json provisional = {{"response_type", "SUBSCRIBED"},
                              {"channel", "TRADE"},
                              {"data", {{"quote_currency", "KRW"},
                                        {"target_currency", "ARBCHECKREVIEWINVALID"}}}};
    const auto acknowledged = decode(invalid, provisional);
    check(acknowledged.acknowledged && !acknowledged.confirmed,
          "invalid Coinone topic acknowledgment marked tape ready");
    rejects(invalid, {{"response_type", "ERROR"}, {"error_code", 160012}}, "invalid Coinone trade topic", true);
    auto message = parse_wire(R"({
      "response_type":"DATA","channel":"TRADE","data":{
        "quote_currency":"KRW","target_currency":"BTC","timestamp":1700001330000,
        "id":"1700001330000002","price":"1101000","qty":"0.00123001","is_seller_maker":false
      }
    })");
    const auto first = decode(feed, message);
    check(first.confirmed && !first.book && first.trades.size() == 1 &&
              first.trades.front().at("id") == "1700001330000002" &&
              first.trades.front().at("amount") == "0.00123001" &&
              first.trades.front().at("time_ms") == market_ms &&
              first.trades.front().at("side") == "sell" && first.trades.front().at("side_basis") == "taker",
          "lost Coinone sell trade data");

    auto &data = message["data"];
    data["id"] = "1700001330000001";
    data["is_seller_maker"] = true;
    const auto second = decode(feed, message);
    check(second.trades.size() == 1 && second.trades.front().at("id") == "1700001330000001" &&
              second.trades.front().at("side") == "buy",
          "Coinone trade ID order or buy side");
    data["is_seller_maker"] = "false";
    rejects(feed, message, "accepted string Coinone trade direction");
    data["is_seller_maker"] = false;
    data.erase("id");
    rejects(feed, message, "accepted Coinone trade missing native ID");
}

void digitalx_book() {
    const auto feed = make_digitalx_wire("btc_krw", true, {});
    check(feed.endpoint == "wss://ws-api.digitalx.miraeasset.com/v2/public" &&
              feed.subscribe.is_array() && feed.subscribe.size() == 1 &&
              feed.subscribe.at(0).at("requestId") == 1 && feed.subscribe.at(0).at("method") == "subscribe" &&
              feed.subscribe.at(0).at("type") == "orderbook" &&
              feed.subscribe.at(0).at("symbols") == Json::array({"btc_krw"}),
          "wrong Digital X subscription");
    check(decode(feed, {{"status", "success"}, {"requestId", 1}}).confirmed,
          "Digital X subscription acknowledgment");
    rejects(feed, {{"status", "success"}, {"requestId", 2}}, "accepted unmatched Digital X acknowledgment");
    rejects(feed, {{"status", "fail"}, {"requestId", 1}, {"code", "INVALID_SYMBOL"}},
            "Digital X subscription failure", true);
    rejects(feed, {{"status", "error"}, {"message", "Invalid request"}}, "Digital X server error", true);
    rejects(feed, {{"status", "fail"}, {"requestId", 2}, {"code", "INVALID_SYMBOL"}},
            "unmatched Digital X failure treated as this subscription's rejection");
    auto message = parse_wire(R"({
      "symbol":"btc_krw","timestamp":1700001330050,"type":"orderbook","snapshot":true,"data":{
        "timestamp":1700001330000,
        "asks":[{"price":"103","qty":"0.001"},{"price":"104","qty":"1"}],
        "bids":[{"price":"102","qty":"0.002"},{"price":"101","qty":"1"}]
      }
    })");
    const auto first = decode(feed, message);
    check(first.book && first.confirmed && !first.sequence && first.book->exchange_ms == market_ms &&
              first.book->transport.received_ms == received_ms &&
              first.book->asks.at(0) == Json::array({"103", "0.001"}),
          "lost Digital X book clock, ladder or sequence provenance");
    message.erase("snapshot");
    auto &data = message["data"];
    data["timestamp"] = market_ms + 5;
    data["asks"] = Json::array({level("108", "3")});
    data["bids"] = Json::array({level("107", "4")});
    const auto replacement = decode(feed, message);
    check(replacement.book && replacement.book->asks == Json::array({Json::array({"108", "3"})}) &&
              replacement.book->bids == Json::array({Json::array({"107", "4"})}),
          "Digital X full replacement treated as delta");
    message["snapshot"] = true;
    data["asks"] = Json::array({level("109", "3")});
    check(!decode(feed, message).book, "equal-time Digital X snapshot displaced a real-time book");
    message.erase("snapshot");
    const auto equal_time = decode(feed, message);
    check(equal_time.book && equal_time.book->asks.front().at(0) == "109",
          "valid equal-time Digital X book was suppressed");
    data["timestamp"] = market_ms;
    check(!decode(feed, message).book, "older Digital X book published");
    check(decode(make_digitalx_wire("btc_krw", true, {}), message).book.has_value(),
          "Digital X reconnect retained previous timestamp");
    message["symbol"] = "eth_krw";
    rejects(feed, message, "accepted wrong Digital X symbol");
    message["symbol"] = "btc_krw";
    data["timestamp"] = market_ms + 6;
    data.erase("asks");
    rejects(feed, message, "accepted incomplete Digital X ladder");
    data["asks"] = Json::array({level("106", "3")});
    rejects(feed, message, "accepted crossed Digital X ladder");
    data["asks"] = Json::array();
    data["bids"] = Json::array();
    for (int i = 0; i < 31; ++i) {
        data["asks"].push_back({{"price", std::to_string(202 + i)}, {"qty", "1"}});
        data["bids"].push_back({{"price", std::to_string(201 - i)}, {"qty", "1"}});
    }
    data["asks"].back()["qty"] = "0";
    rejects(feed, message, "accepted invalid Digital X level beyond depth cap");
    data["asks"].back()["qty"] = "1";
    const auto capped = decode(feed, message);
    check(capped.book && capped.book->asks.size() == 30 && capped.book->bids.size() == 30 &&
              capped.book->asks.front().at(0) == "202" && capped.book->bids.front().at(0) == "201",
          "Digital X depth cap removed best levels");
}

void digitalx_trades() {
    const auto feed = make_digitalx_wire("btc_krw", false, {});
    check(feed.subscribe.at(0).at("type") == "trade", "wrong Digital X trade channel");
    auto message = parse_wire(R"({
      "symbol":"btc_krw","timestamp":1700001330050,"type":"trade","snapshot":true,"data":[
        {"timestamp":1700001330000,"price":"1102000","qty":"0.00123002",
         "isBuyerTaker":false,"tradeId":9007199254740993},
        {"timestamp":1700001330001,"price":"1103000","qty":"0.00123003",
         "isBuyerTaker":true,"tradeId":9007199254740995}
      ]
    })");
    auto early_trade = message;
    early_trade["snapshot"] = false;
    early_trade["data"].erase(1);
    early_trade["data"][0]["tradeId"] = 9007199254740992ULL;
    const auto early = decode(feed, early_trade);
    check(early.trades.size() == 1 && early.trades.front().at("id") == "9007199254740992",
          "Digital X real-time trade before acknowledgment was suppressed");

    const auto snapshot = decode(feed, message);
    check(snapshot.confirmed && snapshot.trades.empty() &&
              snapshot.historical_trade_ids == std::vector<string>{"9007199254740993", "9007199254740995"},
          "historical Digital X IDs did not prime cross-epoch replay tracking");
    message.erase("snapshot");
    check(decode(feed, message).trades.empty(), "Digital X snapshot trade replay published as live");

    auto unrelated = message["data"][0];
    unrelated["tradeId"] = 9007199254740994ULL;
    message["data"].insert(message["data"].begin() + 1, unrelated);
    auto next_trade = message["data"][2];
    next_trade["tradeId"] = 9007199254740997ULL;
    message["data"].push_back(std::move(next_trade));
    const auto rows = decode(feed, message).trades;
    check(rows.size() == 2 && rows.at(0).at("id") == "9007199254740994" &&
              rows.at(0).at("time_ms") == market_ms && rows.at(0).at("side") == "sell" &&
              rows.at(0).at("amount") == "0.00123002" && rows.at(1).at("id") == "9007199254740997" &&
              rows.at(1).at("price") == "1103000" && rows.at(1).at("side") == "buy" &&
              rows.at(1).at("side_basis") == "taker",
          "lost Digital X batch trades, exact native IDs or direction");
    message["snapshot"] = nullptr;
    check(decode(feed, message).trades.size() == 2, "null Digital X snapshot flag suppressed real-time data");
    auto next_snapshot = early_trade;
    next_snapshot["snapshot"] = true;
    next_snapshot["data"][0]["tradeId"] = 9007199254740997ULL;
    check(decode(feed, next_snapshot).historical_trade_ids == std::vector<string>{"9007199254740997"},
          "later Digital X snapshot did not prime cross-epoch replay tracking");
    const auto after_next_snapshot = decode(feed, message).trades;
    check(after_next_snapshot.size() == 1 && after_next_snapshot.front().at("id") == "9007199254740994",
          "later snapshot erased earlier historical IDs or failed to add its own");
    message["data"][1].erase("tradeId");
    rejects(feed, message, "accepted Digital X trade without native ID");
    message["data"][1]["tradeId"] = -1;
    rejects(feed, message, "accepted negative Digital X trade ID");
    message["data"][1]["tradeId"] = 10;
    message["data"][1]["qty"] = "0.0";
    rejects(feed, message, "accepted Digital X zero trade size");
}
} // namespace

void test_wire_korea_cd() {
    coinone_book();
    coinone_trades();
    digitalx_book();
    digitalx_trades();
}
