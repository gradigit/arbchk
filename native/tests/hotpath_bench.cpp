// Per-frame cost of the live hot path through the production codecs: thread
// CPU time (best of several batches, so it survives a loaded machine) and
// heap allocations per frame, which are deterministic: --check fails when a
// case allocates more than it is allowed, and runs as a test. --reference
// measures the reference decoders instead of the fast ones.
#include "arb/pricing.hpp"
#include "arb/wire.hpp"

#include <zlib.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <format>
#include <new>
#include <string>
#include <vector>

namespace {
std::atomic<std::uint64_t> heap_allocations{0};
}
void *operator new(std::size_t size) {
    heap_allocations.fetch_add(1, std::memory_order_relaxed);
    if (void *memory = std::malloc(size ? size : 1))
        return memory;
    throw std::bad_alloc();
}
void operator delete(void *memory) noexcept {
    std::free(memory);
}
void operator delete(void *memory, std::size_t) noexcept {
    std::free(memory);
}

namespace {
using namespace arb;

double thread_cpu_ns() {
    timespec now;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return static_cast<double>(now.tv_sec) * 1e9 + static_cast<double>(now.tv_nsec);
}

// `allowed` is the most heap allocations one frame may make. The count does not
// depend on machine load, so --check holds it as a test.
template <class Call>
Json measure(const char *name, std::uint64_t allowed, int batches, int calls, Call &&call) {
    double best = 1e300;
    std::uint64_t heap = 0;
    for (int batch = 0; batch < batches; ++batch) {
        const auto heap_before = heap_allocations.load();
        const double start = thread_cpu_ns();
        for (int i = 0; i < calls; ++i)
            call(batch * calls + i);
        const double each = (thread_cpu_ns() - start) / calls;
        if (each < best) {
            best = each;
            heap = (heap_allocations.load() - heap_before) / calls;
        }
    }
    return {{"case", name},
            {"ns_per_frame", static_cast<std::int64_t>(best)},
            {"heap_allocations", heap},
            {"allowed_allocations", allowed}};
}

// units / 10^scale with trailing zeros, the way venues write fixed precision.
string fixed(long long units, int scale) {
    long long power = 1;
    for (int i = 0; i < scale; ++i)
        power *= 10;
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%lld.%0*lld", units / power, scale, units % power);
    return buffer;
}

string binance_depth(std::uint64_t id, int levels, long long mid_cents) {
    string frame =
        R"({"stream":"btcusdt@depth20@100ms","data":{"lastUpdateId":)" + std::to_string(id) + R"(,"bids":[)";
    for (int i = 0; i < levels; ++i)
        frame += string(i ? "," : "") + "[\"" + fixed((mid_cents - 1 - i) * 1000000LL, 8) + "\",\"" +
                 fixed(12345000 + i * 1000 + static_cast<long long>(id % 97), 8) + "\"]";
    frame += R"(],"asks":[)";
    for (int i = 0; i < levels; ++i)
        frame += string(i ? "," : "") + "[\"" + fixed((mid_cents + 1 + i) * 1000000LL, 8) + "\",\"" +
                 fixed(22345000 + i * 1000 + static_cast<long long>(id % 89), 8) + "\"]";
    return frame + "]}}";
}

string okx_side(const char *name, int levels, long long first_tenths, int step, long long amount) {
    string side = string("\"") + name + "\":[";
    for (int i = 0; i < levels; ++i)
        side += string(i ? "," : "") + "[\"" + fixed(first_tenths + static_cast<long long>(i) * step, 1) +
                "\",\"" + fixed(amount + i, 8) + "\",\"0\",\"3\"]";
    return side + "]";
}

string okx_frame(const char *action, int levels, int step, long long mid_tenths, std::int64_t previous,
                 std::int64_t sequence, Millis time) {
    return string(R"({"arg":{"channel":"books","instId":"BTC-USDT"},"action":")") + action +
           R"(","data":[{)" + okx_side("asks", levels, mid_tenths + 1, step, 1000000 + sequence % 1000) +
           "," + okx_side("bids", levels, mid_tenths - 1, -step, 2000000 + sequence % 1000) + R"(,"ts":")" +
           std::to_string(time) + R"(","checksum":1,"prevSeqId":)" + std::to_string(previous) +
           R"(,"seqId":)" + std::to_string(sequence) + "}]}";
}

string bybit_side(const char *name, int levels, long long first_tenths, int step, long long amount) {
    string side = string("\"") + name + "\":[";
    for (int i = 0; i < levels; ++i)
        side += string(i ? "," : "") + "[\"" + fixed(first_tenths + static_cast<long long>(i) * step, 1) +
                "\",\"" + fixed(amount + i, 6) + "\"]";
    return side + "]";
}

string bybit_frame(const char *type, int levels, int step, long long mid_tenths, std::int64_t update,
                   Millis time) {
    return string(R"({"topic":"orderbook.50.BTCUSDT","type":")") + type + R"(","ts":)" +
           std::to_string(time + 2) + R"(,"data":{"s":"BTCUSDT",)" +
           bybit_side("b", levels, mid_tenths - 1, -step, 2000000 + update % 1000) + "," +
           bybit_side("a", levels, mid_tenths + 1, step, 1000000 + update % 1000) + R"(,"u":)" +
           std::to_string(update) + R"(,"seq":)" + std::to_string(7000000 + update) + R"(},"cts":)" +
           std::to_string(time) + "}";
}

// The whole book in every frame, prices and sizes as JSON numbers: the form Upbit and Bithumb
// share. Bithumb counts time in microseconds and sends fifteen levels.
string korean_book(const char *code, int levels, long long mid, long long step, Millis time, bool micros,
                   int level) {
    string frame = string(R"({"type":"orderbook","code":")") + code + R"(","timestamp":)" +
                   std::to_string(micros ? time * 1000 : time) +
                   R"(,"total_ask_size":7.3262086,"total_bid_size":29.27948667,"orderbook_units":[)";
    for (int i = 0; i < levels; ++i)
        frame += string(i ? "," : "") + R"({"ask_price":)" + std::to_string(mid + step * (i + 1)) +
                 R"(,"bid_price":)" + std::to_string(mid - step * (i + 1)) + R"(,"ask_size":)" +
                 fixed(1441251 + i + time % 1000, 8) + R"(,"bid_size":)" +
                 fixed(10265073 + i + time % 1000, 8) + "}";
    return frame + R"(],"stream_type":"REALTIME","level":)" + std::to_string(level) + "}";
}

string iso(Millis ms) {
    using namespace std::chrono;
    return std::format("{:%FT%T}", sys_time<microseconds>{milliseconds{ms}}) + "Z";
}

// Kraken's ten-level book as the frames below leave it, to sign each frame
// with the checksum the venue would send.
struct KrakenBook {
    static constexpr int depth = 10;
    long long bid_tenths[depth], ask_tenths[depth], bid_units[depth], ask_units[depth];

    explicit KrakenBook(long long mid_tenths) {
        for (int i = 0; i < depth; ++i) {
            bid_tenths[i] = mid_tenths - 1 - i;
            ask_tenths[i] = mid_tenths + 1 + i;
            bid_units[i] = 12345000 + i * 1000;
            ask_units[i] = 22345000 + i * 1000;
        }
    }

    static string row(long long tenths, long long units) {
        return R"({"price":)" + fixed(tenths, 1) + R"(,"qty":)" + fixed(units, 8) + "}";
    }

    string side(const long long *tenths, const long long *units) const {
        string out = "[";
        for (int i = 0; i < depth; ++i)
            out += (i ? "," : "") + row(tenths[i], units[i]);
        return out + "]";
    }

    // Price and quantity digits without the point or leading zeros, asks then bids, best first.
    std::uint32_t checksum() const {
        string digits;
        for (int i = 0; i < depth; ++i)
            digits += std::to_string(ask_tenths[i]) + std::to_string(ask_units[i]);
        for (int i = 0; i < depth; ++i)
            digits += std::to_string(bid_tenths[i]) + std::to_string(bid_units[i]);
        return static_cast<std::uint32_t>(crc32(crc32(0, nullptr, 0),
                                                reinterpret_cast<const Bytef *>(digits.data()),
                                                static_cast<uInt>(digits.size())));
    }

    string frame(const char *type, const string &bids, const string &asks, Millis time) const {
        return string(R"({"channel":"book","type":")") + type + R"(","data":[{"symbol":"BTC/USD","bids":)" +
               bids + R"(,"asks":)" + asks + R"(,"checksum":)" + std::to_string(checksum()) +
               R"(,"timestamp":")" + iso(time) + R"("}]})";
    }

    string snapshot(Millis time) const {
        return frame("snapshot", side(bid_tenths, bid_units), side(ask_tenths, ask_units), time);
    }

    // A new quantity at one resting bid and one resting ask.
    string update(int i, Millis time) {
        const int bid = i % depth, ask = (i * 7 + 3) % depth;
        bid_units[bid] = 30000000 + i % 9973;
        ask_units[ask] = 40000000 + i % 9967;
        return frame("update", "[" + row(bid_tenths[bid], bid_units[bid]) + "]",
                     "[" + row(ask_tenths[ask], ask_units[ask]) + "]", time);
    }
};

string coinbase_change(const char *side, long long cents, long long units, const string &time) {
    return string(R"({"side":")") + side + R"(","event_time":")" + time + R"(","price_level":")" +
           fixed(cents, 2) + R"(","new_quantity":")" + fixed(units, 8) + R"("})";
}

string coinbase_frame(const char *type, std::uint64_t sequence, const string &changes, const string &time) {
    return R"({"channel":"l2_data","client_id":"","timestamp":")" + time + R"(","sequence_num":)" +
           std::to_string(sequence) + R"(,"events":[{"type":")" + type +
           R"(","product_id":"BTC-USD","updates":[)" + changes + "]}]}";
}

// Every cent for `levels` cents on each side of the middle, best first: the
// opening snapshot of a deep book.
string coinbase_snapshot(std::uint64_t sequence, int levels, long long mid_cents, const string &time) {
    string changes;
    for (int i = 0; i < levels; ++i)
        changes += (i ? "," : "") + coinbase_change("bid", mid_cents - 1 - i, 1000000 + i, time);
    for (int i = 0; i < levels; ++i)
        changes += "," + coinbase_change("offer", mid_cents + 1 + i, 2000000 + i, time);
    return coinbase_frame("snapshot", sequence, changes, time);
}

// Six changes near the best prices: new quantities, a level removed, a level put back.
string coinbase_update(std::uint64_t sequence, int i, long long mid_cents, const string &time) {
    return coinbase_frame("update", sequence,
                          coinbase_change("bid", mid_cents - 1 - i % 7, 3000000 + i % 997, time) + "," +
                              coinbase_change("bid", mid_cents - 4 - i % 13, 3100000 + i % 991, time) + "," +
                              coinbase_change("offer", mid_cents + 1 + i % 5, 3200000 + i % 983, time) + "," +
                              coinbase_change("offer", mid_cents + 3 + i % 11, 3300000 + i % 977, time) +
                              "," + coinbase_change("bid", mid_cents - 20 - i % 40, 0, time) + "," +
                              coinbase_change("bid", mid_cents - 20 - (i + 20) % 40, 3400000 + i % 971, time),
                          time);
}
} // namespace

int main(int argc, char **argv) {
    const string mode = argc == 2 ? argv[1] : "";
    const bool check = mode == "--check";
    wire_fast_decoding(mode != "--reference");
    const Millis received = 1'800'000'000'000;
    Json results = Json::array();

    std::vector<string> depth_frames;
    for (int i = 0; i < 7 * 600; ++i) // update IDs must keep rising
        depth_frames.push_back(binance_depth(1000 + static_cast<std::uint64_t>(i), 20, 6712345 + i % 5));
    auto binance = make_wire_feed("binance", "BTCUSDT", true, {});
    std::optional<Book> last_book;
    results.push_back(measure("binance_depth20_decode", 2, 7, 600, [&](int i) {
        auto frame = binance.decode(depth_frames[static_cast<std::size_t>(i)], received);
        if (!frame.book)
            std::abort();
        last_book = std::move(frame.book);
    }));

    PricingOptions options;
    options.size = "0.5";
    options.fee_bps = "10";
    const detail::SpreadPricing pricing(options);
    const Market market{"BTCUSDT", "BTC", "USDT", "spot", true};
    results.push_back(measure("prepare_depth20_book", 0, 7, 600, [&](int) {
        const auto prepared = pricing.prepare("binance", "binance", market, *last_book, received);
        if (!prepared.buy || !prepared.sell)
            std::abort();
    }));

    auto okx = make_wire_feed("okx", "BTC-USDT", true, {});
    if (!okx.decode(okx_frame("snapshot", 400, 1, 671234, -1, 1000, received - 5), received).book)
        std::abort();
    std::vector<string> deltas;
    for (int i = 0; i < 7 * 400; ++i)
        deltas.push_back(okx_frame("update", 3, 7, 671234, 1000 + i, 1001 + i, received - 5));
    results.push_back(measure("okx_delta_3x3_on_400_levels", 2, 7, 400, [&](int i) {
        if (!okx.decode(deltas[static_cast<std::size_t>(i)], received).book)
            std::abort();
    }));

    auto bybit = make_wire_feed("bybit", "BTCUSDT", true, {});
    if (!bybit.decode(bybit_frame("snapshot", 50, 1, 671234, 1, received - 5), received).book)
        std::abort();
    std::vector<string> bybit_deltas;
    for (int i = 0; i < 7 * 400; ++i)
        bybit_deltas.push_back(bybit_frame("delta", 3, 7, 671234, 2 + i, received - 5));
    results.push_back(measure("bybit_delta_3x3_on_50_levels", 2, 7, 400, [&](int i) {
        if (!bybit.decode(bybit_deltas[static_cast<std::size_t>(i)], received).book)
            std::abort();
    }));

    for (const bool bithumb : {false, true}) {
        auto korean = make_wire_feed(bithumb ? "bithumb" : "upbit", "KRW-BTC", true, {});
        std::vector<string> books;
        for (int i = 0; i < 7 * 400; ++i)
            books.push_back(korean_book("KRW-BTC", bithumb ? 15 : 30, 141250000, 1000, received - 3000 + i,
                                        bithumb, bithumb ? 1 : 0));
        results.push_back(
            measure(bithumb ? "bithumb_book_15_levels" : "upbit_book_30_levels", 2, 7, 400, [&](int i) {
                if (!korean.decode(books[static_cast<std::size_t>(i)], received).book)
                    std::abort();
            }));
    }

    KrakenBook kraken_book(671234);
    auto kraken = make_kraken_book_wire("BTC/USD");
    if (!kraken.decode(kraken_book.snapshot(received - 5), received).book)
        std::abort();
    std::vector<string> kraken_updates;
    for (int i = 0; i < 7 * 600; ++i)
        kraken_updates.push_back(kraken_book.update(i, received - 5));
    results.push_back(measure("kraken_update_1x1_on_10_levels", 2, 7, 600, [&](int i) {
        if (!kraken.decode(kraken_updates[static_cast<std::size_t>(i)], received).book)
            std::abort();
    }));

    const int coinbase_levels = 20000;
    const long long coinbase_mid = 6712345;
    const auto coinbase_time = iso(received - 5);
    const auto coinbase_opening = coinbase_snapshot(1, coinbase_levels, coinbase_mid, coinbase_time);
    // A fresh decoder each time: its buffers grow to the frame and are given back.
    results.push_back(measure("coinbase_snapshot_40000_levels", 80, 3, 2, [&](int) {
        if (!make_coinbase_book_wire("BTC-USD").decode(coinbase_opening, received).book)
            std::abort();
    }));
    auto coinbase = make_coinbase_book_wire("BTC-USD");
    if (!coinbase.decode(coinbase_opening, received).book)
        std::abort();
    std::vector<string> coinbase_updates;
    for (int i = 0; i < 7 * 600; ++i)
        coinbase_updates.push_back(
            coinbase_update(2 + static_cast<std::uint64_t>(i), i, coinbase_mid, coinbase_time));
    results.push_back(measure("coinbase_update_6_changes_on_40000_levels", 2, 7, 600, [&](int i) {
        if (!coinbase.decode(coinbase_updates[static_cast<std::size_t>(i)], received).book)
            std::abort();
    }));

    int status = 0;
    for (const auto &row : results) {
        std::printf("%s\n", row.dump().c_str());
        if (check && row.at("heap_allocations").get<std::uint64_t>() >
                         row.at("allowed_allocations").get<std::uint64_t>()) {
            std::fprintf(stderr, "%s allocates more per frame than allowed\n",
                         row.at("case").get<string>().c_str());
            status = 1;
        }
    }
    return status;
}
