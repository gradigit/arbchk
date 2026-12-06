#include "arb/kraken_l2.hpp"
#include <stdexcept>

namespace {
using namespace arb;

void check(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

void rejected(KrakenL2 &feed, const Json &frame) {
    try {
        (void)feed.apply(frame, 1'800'000'000'000);
    } catch (const std::exception &) {
        check(!feed.synchronized(), "failed Kraken packet left valid book");
        return;
    }
    throw std::runtime_error("accepted invalid Kraken frame");
}

// Synthetic 10-level test vector with fixed CRC32 values and significant trailing zeroes.
const char *book_snapshot = R"({
 "channel":"book","type":"snapshot","data":[{"symbol":"BTC/USD",
 "bids":[{"price":100.0,"qty":0.00000001},{"price":99.0,"qty":0.00000002},
 {"price":98.0,"qty":0.00000003},{"price":97.0,"qty":0.00000004},
 {"price":96.0,"qty":0.00000005},{"price":95.0,"qty":0.00000006},
 {"price":94.0,"qty":0.00000007},{"price":93.0,"qty":0.00000008},
 {"price":92.0,"qty":0.00000009},{"price":91.0,"qty":0.00000010}],
 "asks":[{"price":102.0,"qty":0.00001000},{"price":103.0,"qty":0.00002000},
 {"price":104.0,"qty":0.00003000},{"price":105.0,"qty":0.00004000},
 {"price":106.0,"qty":0.00005000},{"price":107.0,"qty":0.00006000},
 {"price":108.0,"qty":0.00007000},{"price":109.0,"qty":0.00008000},
 {"price":110.0,"qty":0.00009000},{"price":111.0,"qty":0.00010000}],
 "checksum":1647466125}]})";

Json update() {
    return parse_wire(R"({"channel":"book","type":"update","data":[{"symbol":"BTC/USD",
      "timestamp":"2023-11-14T08:00:00.123456Z",
      "bids":[{"price":101.0,"qty":1},{"price":101.0,"qty":0}],
      "asks":[{"price":102.0,"qty":0},{"price":102.0,"qty":0.00001000}],
      "checksum":1647466125}]})");
}
} // namespace

void test_kraken_l2() {
    KrakenL2 feed("BTC/USD");
    auto snap = parse_wire(book_snapshot);
    rejected(feed, update());
    auto book = feed.apply(snap, 100);
    check(book && !book->exchange_ms && feed.synchronized(), "synthetic Kraken checksum rejected");
    check(book->bids[0][1] == "0.00000001" && book->bids.size() == 10, "Kraken precision/depth lost");
    auto rebuilt = feed.apply(update(), 102);
    check(rebuilt && rebuilt->asks == book->asks && rebuilt->bids == book->bids,
          "incorrect batch update order");
    check(rebuilt->exchange_ms == iso_ms("2023-11-14T08:00:00.123Z"), "lost Kraken source timestamp");

    auto shifted = parse_wire(R"({"channel":"book","type":"update","data":[{"symbol":"BTC/USD",
        "bids":[{"price":101.0,"qty":1.00}],"timestamp":"2023-11-14T08:00:01Z","checksum":2779594300}]})");
    auto best = feed.apply(shifted, 103);
    check(best && best->bids.size() == 10 && best->bids.front()[0] == "101.0" &&
              best->bids.back()[0] == "92.0",
          "out-of-depth Kraken bid survived insertion");
    auto deleted = parse_wire(R"({"channel":"book","type":"update","data":[{"symbol":"BTC/USD",
        "asks":[{"price":102.0,"qty":0}],"timestamp":"2023-11-14T08:00:02Z","checksum":194031873}]})");
    auto less = feed.apply(deleted, 104);
    check(less && less->asks.size() == 9 && less->asks.front()[0] == "103.0", "zero update retained ask");

    auto wrong = update();
    wrong["data"][0]["checksum"] = 1;
    rejected(feed, wrong);
    rejected(feed, update());
    check(feed.apply(snap, 104).has_value(), "could not resnapshot after mismatch");
    feed.reset();
    rejected(feed, update());

    // Independently computed CRC32("2001000100100") = 2460393938.
    auto exponential = parse_wire(R"({"channel":"book","type":"snapshot","data":[{"symbol":"BTC/USD",
        "asks":[{"price":2.00e2,"qty":1e3}],"bids":[{"price":1.00e2,"qty":1.00e-7}],
        "checksum":2460393938}]})");
    check(feed.apply(exponential, 106).has_value(), "incorrect exponent or trailing-zero scale");
    auto precision = exponential;
    precision["data"][0]["bids"][0]["qty"] = "1e-7";
    rejected(feed, precision);
    for (auto bad : {Json(-1), Json("1647466125"), Json(4294967296ULL)}) {
        auto f = snap;
        f["data"][0]["checksum"] = bad;
        rejected(feed, f);
    }
    for (const auto *timestamp : {"", "1969-01-01T00:00:00Z", "2026-02-31T03:00:00Z"}) {
        auto f = snap;
        f["data"][0]["timestamp"] = timestamp;
        rejected(feed, f);
    }
    auto crossed = snap;
    crossed["data"][0]["asks"][0]["price"] = "100.0";
    rejected(feed, crossed);
    auto dup = snap;
    dup["data"][0]["asks"][1]["price"] = "102.00";
    rejected(feed, dup);
    auto symbol = snap;
    symbol["data"][0]["symbol"] = "ETH/USD";
    rejected(feed, symbol);
    auto invalid_subscription = parse_wire(R"({"method":"subscribe","success":true,
        "result":{"channel":"book","depth":25,"symbol":"BTC/USD","snapshot":true}})");
    rejected(feed, invalid_subscription);
    feed.apply(snap, 109);
    check(!feed.apply(Json{{"channel", "heartbeat"}}, 110) && feed.synchronized(),
          "heartbeat reset valid book");
    rejected(feed, parse_wire(R"({"channel":"status","data":[{"system":"post_only"}]})"));
}
