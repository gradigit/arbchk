#include "arb/coinbase_l2.hpp"
#include <stdexcept>

namespace {
using namespace arb;
constexpr Millis received = 1704067200061;
constexpr auto stamp = "2024-01-01T00:00:00.060Z";
Json change(string side, string price, string size) {
    return {{"side", side},
            {"price_level", price},
            {"new_quantity", size},
            {"event_time", "2024-01-01T00:00:00.050Z"}};
}
Json frame(int sequence, string type, Json changes) {
    return {{"channel", "l2_data"},
            {"sequence_num", sequence},
            {"timestamp", stamp},
            {"events", Json::array({{{"type", type}, {"product_id", "BTC-USD"}, {"updates", changes}}})}};
}
Json snapshot() {
    return frame(0, "snapshot",
                 Json::array({change("bid", "10.000000000000000001", "2"),
                              change("bid", "10.000000000000000002", "1"), change("offer", "11", "3")}));
}
void check(bool ok) {
    if (!ok)
        throw std::runtime_error("Coinbase L2 regression");
}
void rejected(CoinbaseL2 &book, const Json &data) {
    bool threw = false;
    try {
        book.apply(data, received);
    } catch (const std::exception &) {
        threw = true;
    }
    check(threw);
}
} // namespace
void test_coinbase_l2() {
    using namespace arb;
    CoinbaseL2 book("BTC-USD");
    auto initial = book.apply(snapshot(), received);
    check(initial && initial->bids.at(0).at(0) == "10.000000000000000002" &&
          initial->exchange_ms == received - 11);
    Json ack = {{"channel", "subscriptions"},
                {"sequence_num", 1},
                {"events", Json::array({{{"subscriptions", {{"level2", {"BTC-USD"}}}}}})}};
    check(!book.apply(ack, received));
    check(!book.apply(
        Json{{"channel", "heartbeats"},
             {"sequence_num", 2},
             {"events", Json::array({{{"current_time", "2024-01-01 UTC"}, {"heartbeat_counter", 196}}})}},
        received));
    auto update =
        frame(3, "update",
              Json::array({change("bid", "10.000000000000000002", "0"), change("offer", "11.00", "4.5")}));
    auto next = book.apply(update, received);
    check(next && next->bids.size() == 1 && next->asks.at(0).at(1) == "4.5" &&
          next->exchange_ms == received - 11);
    rejected(book, update); // replay invalidates old state
    rejected(book, frame(4, "update", Json::array({change("offer", "20", "1")})));
    for (auto mutate : std::vector<std::function<void(Json &)>>{
             [](Json &x) { x["sequence_num"] = 2; },
             [](Json &x) { x["events"][0]["product_id"] = "BTC-EUR"; },
             [](Json &x) { x["events"][0]["updates"][0]["side"] = "ask"; },
             [](Json &x) { x["events"][0]["updates"][0]["new_quantity"] = "-1"; },
             [](Json &x) { x["events"][0]["updates"][0]["price_level"] = "0"; },
             [](Json &x) { x["events"][0]["updates"][0]["price_level"] = "20"; },
             [](Json &x) { x["events"][0]["updates"][0]["event_time"] = "missing"; },
             [](Json &x) { x["timestamp"] = "2025-01-01T00:00:00Z"; }}) {
        book.apply(snapshot(), received);
        auto bad = frame(1, "update", Json::array({change("bid", "10", "2")}));
        mutate(bad);
        rejected(book, bad);
        rejected(book, frame(2, "update", Json::array({change("bid", "10", "2")})));
    }
    auto dup = snapshot();
    dup["events"][0]["updates"].push_back(dup["events"][0]["updates"][0]);
    rejected(book, dup);
    auto late = snapshot();
    for (auto &level : late["events"][0]["updates"])
        level["event_time"] = "2023-12-31T00:00:00Z";
    auto delayed = book.apply(late, received);
    check(delayed && delayed->exchange_ms == 1703980800000);
    book.reset();
    late["events"][0]["updates"][0]["event_time"] = "invalid";
    rejected(book, late);
    // A level below reported depth must survive until it enters the top 50.
    Json depth = Json::array({change("offer", "100", "1")});
    for (int p = 1; p <= 60; ++p)
        depth.push_back(change("bid", std::to_string(p), "1"));
    auto full = book.apply(frame(0, "snapshot", depth), received);
    check(full && full->bids.size() == 50 && full->bids.back().at(0) == "11");
    auto erase = book.apply(frame(1, "update", Json::array({change("bid", "60", "0")})), received);
    check(erase && erase->bids.back().at(0) == "10");
    auto disguised = frame(2, "update", Json::array({change("bid", "59", "0")}));
    disguised["channel"] = "heartbeats";
    rejected(book, disguised);
    CoinbaseL2 capped("BTC-USD", 2);
    rejected(capped, snapshot());
    ack["events"][0]["subscriptions"] = Json::object();
    rejected(book, ack);
    bool alias_rejected = false;
    try {
        CoinbaseL2 alias("BTC-USDC");
    } catch (const std::exception &) {
        alias_rejected = true;
    }
    check(alias_rejected);
    CoinbaseL2 valid("USDT-USDC");
    check(valid.subscription().at("product_ids") == Json::array({"USDT-USDC"}));
}
