#include "tui_routes.hpp"
#include "arb/research_store.hpp"
#include "scan_fx.hpp"
#include <condition_variable>
#include <mutex>
#include <thread>

namespace arb::detail {
namespace {
using Clock = std::chrono::steady_clock;

ScanOptions capture_options(const std::vector<Adapter> &venues, ScanOptions options, const LiveOptions &live) {
    options.routes = true;
    options.premium = false;
    options.tape = 0;
    options.route_venue_quotes.clear();
    for (const auto &venue : venues) {
        const auto override = live.venue_quotes.find(venue.id);
        const auto &quote = override != live.venue_quotes.end()                 ? override->second
                            : venue.id == "upbit" && !live.upbit_quote.empty() ? live.upbit_quote
                                                                             : options.quote;
        if (!quote.empty())
            options.route_venue_quotes.emplace(venue.id, quote);
    }
    options.quote.clear();
    return options;
}
} // namespace

struct RouteCapture::Worker {
    std::vector<Adapter> venues;
    ScanOptions options;
    Scan scan_now;
    Archive save;
    std::mutex mutex;
    std::condition_variable wake;
    std::atomic_bool cancelled{false}, done{false};
    bool busy = false, requested = false;
    std::optional<Json> result;
    std::thread thread;

    Worker(const std::vector<Adapter> &a, ScanOptions s, Scan scanner, Archive archiver)
        : venues(a), options(std::move(s)), scan_now(std::move(scanner)), save(std::move(archiver)),
          thread([this] {
              run();
              done.store(true);
          }) {}

    Json capture() const {
        using namespace std::chrono_literals;
        try {
            const auto deadline = Clock::now() + 30s;
            const auto client = [&](int timeout) {
                return interruptible_http_client(timeout, cancelled, deadline);
            };
            auto report = scan_now ? scan_now(venues, options, client)
                                   : scan_with_regional_fx(venues, options, client, regional_fx_feed, &cancelled,
                                                           deadline);
            if (cancelled.load())
                return nullptr;
            Json result{{"event", "route_report"}};
            try {
                result["archive"] = save(report);
            } catch (const std::exception &err) {
                result["archive_error"] = err.what();
            }
            result["snapshot"] = std::move(report);
            return result;
        } catch (const std::exception &err) {
            return {{"event", "route_status"}, {"status", "failed"}, {"reason", err.what()}};
        }
    }

    void run() {
        std::unique_lock lock(mutex);
        while (true) {
            wake.wait(lock, [&] { return requested || cancelled.load(); });
            if (cancelled.load())
                return;
            requested = false;
            lock.unlock();
            auto completed = capture();
            lock.lock();
            if (cancelled.load())
                return;
            result = std::move(completed);
        }
    }
};

RouteCapture::RouteCapture(const std::vector<Adapter> &a, const ScanOptions &s, const LiveOptions &l)
    : RouteCapture(a, s, l, {}, [](const Json &report) { return archive_route_report(report); }) {}

RouteCapture::RouteCapture(const std::vector<Adapter> &a, const ScanOptions &s, const LiveOptions &l,
                           Scan scanner, Archive archiver)
    : worker_(std::make_unique<Worker>(a, capture_options(a, s, l), std::move(scanner), std::move(archiver))) {}

RouteCapture::~RouteCapture() {
    stop();
    worker_->thread.join();
}

bool RouteCapture::request(string asset) {
    auto &w = *worker_;
    std::lock_guard lock(w.mutex);
    if (w.busy || w.cancelled.load())
        return false;
    if (!asset.empty())
        w.options.asset = std::move(asset);
    w.busy = w.requested = true;
    w.wake.notify_one();
    return true;
}

std::optional<Json> RouteCapture::take() {
    auto &w = *worker_;
    std::lock_guard lock(w.mutex);
    if (!w.result || w.cancelled.load())
        return {};
    w.busy = false;
    return std::exchange(w.result, std::nullopt);
}

void RouteCapture::stop() {
    auto &w = *worker_;
    std::lock_guard lock(w.mutex);
    w.cancelled.store(true);
    w.wake.notify_one();
}

bool RouteCapture::stopped() const {
    return worker_->done.load();
}
} // namespace arb::detail
