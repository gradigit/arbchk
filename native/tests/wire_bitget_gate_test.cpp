#include "arb/wire.hpp"

namespace arb {
WireFeed make_bitget_wire(const string &, bool, const Get &);
WireFeed make_gate_wire(const string &, bool, const Get &);
} // namespace arb

namespace {
using namespace arb;
constexpr Millis received = 1700001333000;

void require(bool check, const char *label) {
    if (!check)
        throw std::runtime_error(label);
}

template <class Exception = std::exception, class Decode> void require_throws(Decode operation, const char *label) {
    try {
        operation();
    } catch (const Exception &) {
        return;
    }
    throw std::runtime_error(label);
}

void bitget_wire() {
    auto books = make_bitget_wire("BTCUSDT", true, {});
    const auto &book_arg = books.subscribe.at("args").front();
    require(books.endpoint == "wss://ws.bitget.com/v2/ws/public" && book_arg.at("channel") == "books15" &&
                books.heartbeat_seconds == 30 && books.heartbeat() == "ping" &&
                !books.decode("pong", received).confirmed,
            "Bitget classic replacement channel and text heartbeat");

    auto snapshot = Json::parse(R"({"action":"snapshot","data":[{"seq":21,"pseq":0,"ts":"1700001332990",
        "bids":[["99","2"],["98","1"]],"asks":[["101","1"],["102","2"]]}]})");
    snapshot["arg"] = book_arg;
    const auto first = books.decode(snapshot.dump(), received);
    require(first.confirmed && first.book && first.sequence == 21 && first.book->bids.size() == 2 &&
                first.book->exchange_ms == received - 10,
            "Bitget book publishes only the matching validated snapshot");
    snapshot["data"][0]["seq"] = 100;
    snapshot["data"][0]["bids"].erase(1);
    const auto replacement = books.decode(snapshot.dump(), received);
    require(replacement.sequence == 100 && replacement.book && replacement.book->bids.size() == 1,
            "Bitget book replacement can skip sequence values and removes obsolete levels");
    snapshot["data"][0]["seq"] = 99;
    require_throws([&] { books.decode(snapshot.dump(), received); }, "Bitget rejects regressing book revisions");
    snapshot["data"][0]["seq"] = 101;
    snapshot["data"][0]["pseq"] = 100;
    require_throws([&] { books.decode(snapshot.dump(), received); }, "Bitget refuses an incremental ladder");

    auto tape = make_bitget_wire("BTCUSDT", false, {});
    require(tape.endpoint == "wss://ws.bitget.com/v3/ws/public", "Bitget UTA fills use the public v3 endpoint");
    auto prints = Json::parse(R"({"action":"update","data":[
        {"i":"1500000000000000001","p":"101.07","v":"0.001001","S":"buy","T":"1700001332973","isRPI":"no"},
        {"i":"1500000000000000011","p":"101.00","v":"0.002000","S":"sell","T":"1700001332974","isRPI":"yes"}]})");
    prints["arg"] = tape.subscribe.at("args").front();
    const auto update = tape.decode(prints.dump(), received);
    require(update.confirmed && update.trades.size() == 2 &&
                update.trades.front().at("id") == "1500000000000000001" &&
                update.trades.front().at("amount") == "0.001001" && update.trades.front().at("side") == "buy" &&
                update.trades.front().at("side_basis") == "exchange_trade_direction" &&
                update.trades.front().at("time_ms") == received - 27 &&
                update.trades.front().at("is_rpi") == false && update.trades.back().at("is_rpi") == true,
            "Bitget retains individual large fill IDs, exchange directions and RPI flags");
    prints["action"] = "snapshot";
    require(tape.decode(prints.dump(), received).trades.empty(), "Bitget drops history during tape startup");
    prints["action"] = "update";
    prints["arg"]["symbol"] = "ETHUSDT";
    require(!tape.decode(prints.dump(), received).confirmed, "Bitget ignores a different product");
    prints["arg"]["symbol"] = "BTCUSDT";
    prints["data"][1]["T"] = "1700001332974.1";
    require_throws([&] { tape.decode(prints.dump(), received); }, "Bitget rejects a malformed fill in a batch");
    require_throws<WireSubscriptionRejected>(
        [&] { tape.decode(R"({"event":"error","code":30001})", received); },
        "Bitget recognizes the v3 unknown product response without an arg");
}

void gate_wire() {
    auto books = make_gate_wire("BTC_USDT", true, {});
    require(books.subscribe.at("payload") == Json::array({"BTC_USDT", "100", "100ms"}),
            "Gate subscribes to 100 replacement levels at 100ms");
    const auto first_open = books.open_subscription(received + 99);
    const auto reopened = books.open_subscription(received + 300456);
    require(!books.subscribe.contains("time") && first_open.at("time") == received / 1000 &&
                reopened.at("time") == received / 1000 + 300 && reopened.at("payload") == first_open.at("payload"),
            "Gate stamps requests from each socket open time after any wait");
    auto ack = Json::parse(R"({"channel":"spot.order_book","event":"subscribe","payload":["BTC_USDC","100","100ms"],
                             "error":null,"result":{"status":"success"}})");
    require(!books.decode(ack.dump(), received).confirmed, "Gate ignores a mismatched acknowledgement");
    ack["payload"][0] = "BTC_USDT";
    require(books.decode(ack.dump(), received).confirmed, "Gate confirms the requested channel and product");
    ack["result"]["status"] = "fail";
    require_throws<WireSubscriptionRejected>([&] { books.decode(ack.dump(), received); },
                                             "Gate reports a rejected subscription");

    auto snapshot = Json::parse(R"({"channel":"spot.order_book","event":"update","result":{
      "t":1700001332995,"lastUpdateId":42000000001,"s":"BTC_USDT","l":"100","bids":[],"asks":[]}})");
    auto &levels = snapshot["result"];
    for (int i = 0; i < 100; ++i) {
        levels["bids"].push_back({std::to_string(100 - i), "1"});
        levels["asks"].push_back({std::to_string(102 + i), "2"});
    }
    const auto update = books.decode(snapshot.dump(), received);
    require(update.confirmed && update.book && update.sequence == 42000000001ULL &&
                update.book->exchange_ms == received - 5 && update.book->asks.size() == 100 &&
                update.book->bids.size() == 100,
            "Gate retains all 100 levels per side and uses the book timestamp");
    levels["bids"][99][0] = "101";
    require_throws([&] { books.decode(snapshot.dump(), received); }, "Gate rejects a malformed deep book level");
    snapshot["channel"] = "spot.order_book_update";
    require(!books.decode(snapshot.dump(), received).book, "Gate ignores the incremental order book channel");

    auto tape = make_gate_wire("BTC_USDT", false, {});
    require(tape.open_subscription(received).at("time") == received / 1000 &&
                tape.open_subscription(received).at("channel") == "spot.trades",
            "Gate trade subscription uses its socket open time as well");
    auto print = Json::parse(R"({"channel":"spot.trades","event":"update","time_ms":1700001333000,"result":{
       "id":230000001,"id_market":34000002,"create_time_ms":"1700001332998.123000","side":"sell",
       "currency_pair":"BTC_USDT","amount":"0.010002","price":"100.1","range":"34000002-34000002",
       "stock":"BTC","money":"USDT","trade_mode":0}})");
    const auto trade = tape.decode(print.dump(), received).trades.at(0);
    require(trade.at("id") == "230000001" && trade.at("market_trade_id") == "34000002" &&
                trade.at("time_ms") == received - 2 && trade.at("side") == "sell" && trade.at("side_basis") == "taker",
            "Gate uses the native global ID, keeps the per-market ID and floors fractional milliseconds");
    auto &row = print["result"];
    row["trade_mode"] = 1;
    row["money"] = "USDC";
    require(tape.decode(print.dump(), received).trades.empty(), "Gate filters fills with an incompatible quote asset");
    row["money"] = "USDT";
    row["range"] = "34000001-34000002";
    const auto aggregate = tape.decode(print.dump(), received);
    require(aggregate.trades.size() == 1 && aggregate.trades.front().at("tape_kind") == "aggregate" &&
                aggregate.trades.front().at("trade_range") == "34000001-34000002" && !trade.contains("tape_kind"),
            "Gate emits one aggregate record for a multi-fill range and labels individual fills separately");
    row["create_time_ms"] = "1700001332998.0.1";
    require_throws([&] { tape.decode(print.dump(), received); }, "Gate rejects malformed fractional milliseconds");
}
} // namespace

void test_wire_bitget_gate() {
    bitget_wire();
    gate_wire();
}
