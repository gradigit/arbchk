#include "arb/watch.hpp"
#include <memory>
#include <sstream>
#include <stdexcept>

namespace {
using namespace arb;
using namespace std::chrono;
using Clock = detail::WatchClock;

void require(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

std::vector<Json> reports(const std::ostringstream &stream) {
    std::istringstream input(stream.str());
    std::vector<Json> result;
    for (string line; std::getline(input, line);)
        result.push_back(Json::parse(line));
    return result;
}

void refresh_and_pace() {
    Clock::time_point clock{};
    int factories = 0;
    auto factory = [&](int) -> Get {
        const int session = ++factories;
        // The shared counter simulates the connection state held by http_client.
        return [session, uses = std::make_shared<int>(0)](const string &) {
            return Response{Json::array({session, ++*uses})};
        };
    };
    auto adapter = [&](int index) {
        const auto name = std::to_string(index);
        Adapter a;
        a.id = a.operator_id = name;
        a.catalog = [&, index, name](const Get &get) -> Catalog {
            const auto body = get("catalog").body;
            require(body[0] == index, "session changed between surfaces");
            int cycle = body[1].get<int>();
            if (index == 1 && cycle == 1)
                clock += milliseconds(2300);
            if (cycle == 3) {
                if (index == 1)
                    return {{}, false, {"partial refresh"}};
                throw std::runtime_error("upstream HTTP 503");
            }
            Market market{name, "BTC", "USD", "spot", index != 1 || cycle != 2};
            market.details["catalog_cycle"] = cycle;
            return {{market}, true, {}};
        };
        a.book = [index](const Get &, const Market &market) {
            const auto t = now_ms();
            const Millis source = market.details.at("catalog_cycle") == 4 ? t - 120000 : t;
            return make_book({{}, t, t, {}}, Json::array({{index == 1 ? "98" : "105", "5"}}),
                             Json::array({{index == 1 ? "99" : "106", "5"}}), source);
        };
        return a;
    };
    std::vector<Clock::time_point> deadlines;
    auto wait = [&](Clock::time_point scheduled) {
        deadlines.push_back(scheduled);
        // Model an overslept timer after the overrun.
        clock = scheduled + (deadlines.size() == 1 ? milliseconds(900) : milliseconds(0));
    };
    ScanOptions opts;
    opts.asset = "BTC";
    opts.quote = "USD";
    opts.jobs = 1;
    opts.tape = 0;
    opts.transfers = false;
    std::ostringstream out;
    const int status =
        detail::watch_with({adapter(1), adapter(2)}, opts, 1, 4, out, factory, [&] { return clock; }, wait);
    const auto frames = reports(out);
    require(status == 0 && frames.size() == 4 && factories == 2,
            "watch did not reuse sessions or count cycles");
    require(deadlines.size() == 3 && deadlines[0].time_since_epoch() == seconds(3) &&
                deadlines[1].time_since_epoch() == milliseconds(4900) &&
                deadlines[2].time_since_epoch() == milliseconds(5900),
            "burst catch-up or extra final sleep");
    require(frames[1].at("watch").at("skipped_intervals_before_cycle") == 2, "missed slots unreported");
    for (size_t i = 0; i < frames.size(); ++i) {
        require(frames[i].at("watch").at("cycle") == i + 1, "out of order frames");
        require(frames[i].at("schema_version") == 2, "lost scan schema");
    }
    require(frames[0].at("spot_spreads").size() == 1, "missing valid initial edge");
    require(frames[1].at("spot_spreads").empty() &&
                frames[1].at("spot_comparison_coverage").at("restricted_spot_books") == 1,
            "new market restriction ignored");
    require(frames[2].at("acquisition").at("unknown_listing_results") == 2 &&
                frames[2].at("acquisition").at("books_received") == 0 && frames[2].at("spot_spreads").empty(),
            "failed refresh replayed old listings or observations");
    require(frames[3].at("acquisition").at("books_received") == 2 &&
                frames[3].at("spot_comparison_coverage").at("evaluated") == 0,
            "stale books renewed after recovery");
}
} // namespace

void test_watch() {
    refresh_and_pace();
    ScanOptions opts;
    opts.asset = "BTC";
    opts.tape = 0;
    opts.transfers = false;
    Adapter down{"down", "down", "", [](const Get &) -> Catalog { throw std::runtime_error("offline"); }};
    const auto factory = [](int) -> Get { return {}; };
    Clock::time_point clock{};
    auto now = [&] { return clock; };
    auto wait = [&](Clock::time_point next) { clock = next; };
    std::ostringstream out;
    int rc = detail::watch_with({down}, opts, 2, 3, out, factory, now, wait);
    require(rc == 1 && reports(out).size() == 3 && clock.time_since_epoch() == seconds(4),
            "all-failure watch must count every cycle and finish on schedule");
    std::ostringstream broken;
    broken.setstate(std::ios_base::badbit);
    bool stopped = false;
    try {
        detail::watch_with({down}, opts, 2, 3, broken, factory, now, wait);
    } catch (const std::runtime_error &) {
        stopped = true;
    }
    require(stopped && clock.time_since_epoch() == seconds(4), "watch continued after output closed");
}
