#include "../src/tui_route_refresh.hpp"
#include "arb/capacity.hpp"
#include "arb/mixed_capacity.hpp"
#include "arb/tui.hpp"
#include "arb/research_store.hpp"
#include "arb/route_research.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <poll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <unistd.h>

using namespace arb;

namespace {
void verify_route_refresh() {
    using namespace std::chrono_literals;
    detail::TuiRouteRefresh refresh;
    detail::TuiRouteRefresh::Clock::time_point now{};
    const auto require = [](bool condition) {
        if (!condition)
            throw std::runtime_error("route refresh cadence or visibility mismatch");
    };
    require(refresh.due(now, true) && !refresh.due(now, false));
    refresh.started();
    require(!refresh.due(now + 300s, true));
    for (const auto delay : {15s, 30s, 60s, 120s, 120s}) {
        refresh.completed(now, false);
        require(!refresh.due(now + delay - 1ms, true));
        now += delay;
        require(refresh.due(now, true) && !refresh.due(now + 300s, false));
        refresh.started();
    }
    refresh.completed(now, true);
    require(!refresh.due(now + 14999ms, true) && refresh.due(now + 15s, true));
    refresh.started();
    refresh.completed(now + 15s, false);
    require(refresh.due(now + 30s, true) && !refresh.due(now + 30s, false));
}

std::vector<Adapter> fixture_catalogs() {
    std::vector<Adapter> venues;
    for (auto id : {"kraken", "coinbase", "upbit", "binance"}) {
        Adapter a;
        a.id = a.operator_id = id;
        a.catalog = [id = a.id](const Get &) -> Catalog {
            if (id == "kraken")
                return {{{"XXBTZUSD", "BTC", "USD", "spot", true}, {"XETHZUSD", "ETH", "USD", "spot", true}}};
            if (id == "coinbase")
                return {{{"BTC-USD", "BTC", "USD", "spot", true},
                         {"SOL-USD", "SOL", "USD", "spot", true},
                         {"EURONLY-EUR", "EURONLY", "EUR", "spot", true}}};
            if (id == "upbit")
                return {{{"KRW-ETH", "ETH", "KRW", "spot", true}}};
            throw std::runtime_error("Synthetic catalog failure");
        };
        venues.push_back(std::move(a));
    }
    return venues;
}

bool start(const std::vector<Adapter> &venues, const ScanOptions &scan, const LiveOptions &live,
           const LiveSink &sink) {
    Json feeds = Json::array();
    for (const auto &a : venues) {
        const auto override = live.venue_quotes.find(a.id);
        const auto &quote = override == live.venue_quotes.end() ? scan.quote : override->second;
        const auto product = a.id == "upbit" ? quote + "-" + scan.asset : scan.asset + "/" + quote;
        for (const auto *channel : {"book", "trade"})
            feeds.push_back({{"venue", a.id}, {"product", product}, {"quote", quote}, {"channel", channel}});
    }
    return sink({{"event", "start"},
                 {"feeds", std::move(feeds)},
                 {"asset", scan.asset},
                 {"quote", scan.quote},
                 {"size", scan.pricing.size},
                 {"max_age_ms", scan.pricing.max_age_ms},
                 {"max_skew_ms", scan.pricing.max_skew_ms}});
}

Json route_record(const ScanOptions &options) {
    auto pricing = options.pricing;
    pricing.as_of = now_ms();
    pricing.fee_bps = "10";
    const auto book = [&](const string &venue, const string &product, const string &base, const string &quote,
                          const string &bid, const string &ask, const string &amount) -> PriceInput {
        return {venue,
                venue,
                {product, base, quote, "spot", true},
                {Json::array({{bid, amount}}),
                 Json::array({{ask, amount}}),
                 pricing.as_of,
                 {nullptr, pricing.as_of, pricing.as_of, {}}}};
    };
    std::vector<PriceInput> inputs = {
        book("upbit", "KRW-" + options.asset, options.asset, "KRW", "3520000", "3521000", "1"),
        book("kraken", options.asset + "/USD", options.asset, "USD", "2500.70", "2501.40", "100"),
        book("upbit", "KRW-USD", "USD", "KRW", "1390", "1391", "100000")};
    Json venues = Json::array();
    for (auto id : {"upbit", "kraken"})
        venues.push_back({{"venue", id},
                          {"markets", Json::array()},
                          {"listed", true},
                          {"catalog_complete", true},
                          {"markets_omitted", 0},
                          {"errors", Json::array()}});
    for (const auto &input : inputs)
        venues[input.venue == "upbit" ? 0 : 1]["markets"].push_back(
            {{"id", input.market.id}, {"book", {{"bids", input.book.bids}, {"asks", input.book.asks}}}});
    Json snapshot{{"asset", options.asset},
                  {"size", pricing.size},
                  {"report_quote", options.report_quote},
                  {"as_of_ms", pricing.as_of},
                  {"route_research", price_routes(inputs, pricing, options.asset, options.report_quote, {},
                                                   options.budget)},
                  {"venues", std::move(venues)}};
    if (options.budget) {
        inputs.push_back(book("coinbase", options.asset + "-USD", options.asset, "USD", "2525", "2526", "100"));
        snapshot["route_research"]["capacity"] =
            price_capacity(inputs, pricing, options.asset, options.report_quote, *options.budget);
        snapshot["route_research"]["mixed_capacity"] = price_mixed_capacity(
            inputs, pricing, options.asset, options.report_quote, *options.budget, {}, options.korea_overseas);
    }
    if (!std::getenv("XDG_STATE_HOME"))
        throw std::runtime_error("fixture snapshot requires an isolated state directory");
    return {{"event", "route_report"},
            {"archive", archive_route_report(snapshot)},
            {"snapshot", std::move(snapshot)}};
}

int replay(int input, const LiveSink &sink, const std::atomic_bool &stop, const ScanOptions *workspace) {
    string pending;
    char bytes[8192];
    while (!stop.load()) {
        pollfd fd{input, POLLIN, 0};
        const int ready = poll(&fd, 1, 20);
        if (ready < 0 && errno != EINTR)
            throw std::runtime_error("fixture poll failed");
        if (ready <= 0)
            continue;
        const auto count = read(input, bytes, sizeof(bytes));
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            throw std::runtime_error("fixture read failed");
        if (!count)
            return pending.empty() ? 0 : 2;
        pending.append(bytes, static_cast<size_t>(count));
        size_t start = 0, next;
        while ((next = pending.find('\n', start)) != string::npos) {
            const auto record = Json::parse(pending.begin() + start, pending.begin() + next);
            if (record.at("event") == "fixture_crash") {
                // The program fails here, on the feed's thread and not the one that paints, the
                // way a real defect would: a write to memory it may not touch, or an exception
                // that nothing catches. The page is a real one with no access, since a null
                // pointer is caught by a sanitizer's own check before the processor sees it.
                if (record.at("how") == "fault") {
                    void *page = mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                    *static_cast<volatile int *>(page) = 1;
                }
                std::terminate();
            }
            if (workspace && record.at("event") == "fixture_feed_ended") {
                sink({{"event", "summary"}, {"status", "unavailable"}, {"reason", "sources_ended"}});
                return 1;
            }
            if (workspace && record.at("event") == "fixture_snapshot") {
                auto snapshot_options = *workspace;
                snapshot_options.pricing.max_age_ms =
                    record.value("max_age_ms", snapshot_options.pricing.max_age_ms);
                if (!sink(route_record(snapshot_options)))
                    return 0;
            } else if (!sink(record)) {
                return 0;
            }
            start = next + 1;
        }
        pending.erase(0, start);
        if (pending.size() > 1024 * 1024)
            throw std::runtime_error("oversize fixture record");
    }
    return 0;
}
} // namespace

// The test controller supplies live-schema records on a separate pipe. Stdin
// remains the actual terminal keyboard throughout the exercise.
int main(int argc, char **argv) {
    // The terminal test kills this program on purpose; those deaths leave no core file. Where
    // cores are piped to a collector the limit is not asked, and a sanitized process takes
    // seconds to hand over, so the process is also marked as one that is not dumped.
    const rlimit no_core{0, 0};
    setrlimit(RLIMIT_CORE, &no_core);
#ifdef __linux__
    prctl(PR_SET_DUMPABLE, 0);
#endif
    try {
        if (argc == 2 && string(argv[1]) == "--chat-available") {
#ifdef ARB_LOCAL_ONLY
            std::cout << "no\n";
#else
            std::cout << "yes\n";
#endif
            return 0;
        }
        if (argc == 2 && string(argv[1]) == "--verify-route-refresh") {
            verify_route_refresh();
            return 0;
        }
        if (argc < 3 || argc > 5)
            return 2;
        const int input = std::stoi(argv[1]);
        const int fps = std::stoi(argv[2]);
        const int venue_count = argc >= 4 ? std::stoi(argv[3]) : 2;
        const string mode = argc == 5 ? argv[4] : "";
        if (!mode.empty() && mode != "workspace" && mode != "workspace-claude")
            return 2;
        if (venue_count < 2 || venue_count > 80)
            return 2;
        ScanOptions scan;
        scan.asset = "BTC";
        scan.quote = "USD";
        scan.pricing.size = "0.01";
        scan.pricing.max_age_ms = 15000;
        if (!mode.empty()) {
            TuiWorkspaceOptions workspace;
            workspace.available_venues = fixture_catalogs();
            Adapter japanese;
            japanese.id = japanese.operator_id = "bitflyer";
            japanese.catalog = [](const Get &) -> Catalog {
                return {{{"ETH_JPY", "ETH", "JPY", "spot", true}}};
            };
            workspace.available_route_venues.push_back(std::move(japanese));
            workspace.agent = mode == "workspace-claude" ? "claude" : "";
            LiveOptions live;
            auto saved = load_tui_workspace();
            workspace.warning = saved.warning;
            std::vector<string> ids{"kraken", "coinbase"};
            if (saved.state) {
                scan.asset = saved.state->asset;
                scan.quote = saved.state->quote;
                scan.report_quote = saved.state->report_quote;
                scan.pricing.size = saved.state->size;
                scan.budget = saved.state->budget;
                scan.korea_overseas = saved.state->korea_overseas;
                live.venue_quotes = saved.state->venue_quotes;
                ids = saved.state->venues;
                workspace.watchlist = saved.state->watchlist;
                workspace.native_quotes = saved.state->native_quotes;
                workspace.route_venues = saved.state->route_venues;
            }
            std::vector<Adapter> selected;
            for (const auto &id : ids) {
                const auto a =
                    std::find_if(workspace.available_venues.begin(), workspace.available_venues.end(),
                                 [&](const Adapter &a) { return a.id == id; });
                if (a == workspace.available_venues.end())
                    return 2;
                selected.push_back(*a);
            }
            return detail::tui_workspace_session(
                selected, scan, live, fps, workspace,
                [input](const auto &venues, const auto &scan, const auto &live, const auto &sink,
                        const auto &stop) {
                    return start(venues, scan, live, sink) ? replay(input, sink, stop, &scan) : 1;
                });
        }
        auto venues = select_adapters(all_adapters(), "all", {"kraken", "coinbase"}, {});
        for (int i = 2; i < venue_count; ++i) {
            Adapter venue;
            venue.id = i + 1 == venue_count ? "bithumb" : "slot" + std::to_string(i);
            venues.push_back(std::move(venue));
        }
        return detail::tui_session(venues, scan, fps,
                                   [input](const LiveSink &sink, const std::atomic_bool &stop) {
                                       return replay(input, sink, stop, nullptr);
                                   });
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 2;
    }
}
