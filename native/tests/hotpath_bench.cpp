// Per-frame cost of the live hot path through the production codecs: thread
// CPU time (best of several batches, so it survives a loaded machine) and
// heap allocations per frame, which are deterministic: --check fails when a
// case allocates more than it is allowed, and runs as a test.
#include "arb/pricing.hpp"
#include "arb/wire.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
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
} // namespace

int main(int argc, char **argv) {
    const bool check = argc == 2 && string(argv[1]) == "--check";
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
    results.push_back(measure("okx_delta_3x3_on_400_levels", 125, 7, 400, [&](int i) {
        if (!okx.decode(deltas[static_cast<std::size_t>(i)], received).book)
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
