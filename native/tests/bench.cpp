#include "arb/conversion.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace arb;
using Clock = std::chrono::steady_clock;
constexpr Millis observed = 1'800'000'000'000;
constexpr int warmups = 5;
#if defined(__VERSION__)
const std::string compiler = __VERSION__;
#elif defined(_MSC_VER)
const std::string compiler = "MSVC " + std::to_string(_MSC_VER);
#else
const std::string compiler = "unknown";
#endif

// All inputs are constructed outside timing. Filling the target consumes every level.
string hundredths(int units) {
    return std::to_string(units / 100) + "." + (units % 100 < 10 ? "0" : "") + std::to_string(units % 100);
}

std::vector<PriceInput> make_inputs(int venues, int depth, bool premium) {
    std::vector<PriceInput> inputs;
    for (int i = 0; i < venues; ++i) {
        const string venue = "venue-" + std::to_string(i);
        const int mid = (premium && i + 1 == venues) ? 10200 : 10000;
        Book book{Json::array(), Json::array(), observed, Response{nullptr, observed, observed, observed}};
        for (int level = 1; level <= depth; ++level) {
            book.bids.push_back({hundredths(mid - level), "0.01"});
            book.asks.push_back({hundredths(mid + level), "0.01"});
        }
        inputs.push_back({venue, venue, Market{"BTC-USD", "BTC", "USD", "spot", true}, std::move(book)});
    }
    return inputs;
}

template <class Evaluate, class Validate>
Json measure(int samples, int directions, Evaluate &&evaluate, Validate &&validate) {
    std::vector<std::int64_t> durations;
    durations.reserve(samples);
    for (int i = -warmups; i < samples; ++i) {
        const auto start = Clock::now();
        const Json report = evaluate();
        const auto finish = Clock::now();
        validate(report);
        if (i >= 0) {
            durations.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(finish - start).count());
        }
    }
    std::sort(durations.begin(), durations.end());
    const auto percentile_ns = [&](int percentile) {
        const std::size_t rank = (durations.size() * percentile + 99) / 100;
        return durations.at(rank - 1);
    };
    const auto median = percentile_ns(50);
    return {{"evaluated_directions", directions},
            {"p50_us", median / 1000.0},
            {"p95_us", percentile_ns(95) / 1000.0},
            {"p99_us", percentile_ns(99) / 1000.0},
            {"directions_per_second_at_p50", directions * 1e9 / median}};
}

Json run(int venues, int depth, bool premium, int samples) {
    const auto inputs = make_inputs(venues, depth, premium);
    PricingOptions options;
    options.size = hundredths(depth);
    options.fee_bps = "10";
    options.as_of = observed + 1;
    const int directions = venues * (venues - 1);
    const int expected_positive = premium ? venues - 1 : 0;
    auto timings = measure(
        samples, directions, [&] { return price_spreads(inputs, options); },
        [&](const Json &report) {
            if (report.at("spot_comparison_coverage").at("evaluated") != directions ||
                report.at("spot_spreads").size() != static_cast<std::size_t>(expected_positive))
                throw std::runtime_error("benchmark fixture coverage or spread count changed");
        });
    timings.update(Json{{"venues", venues},
                        {"levels_per_side", depth},
                        {"size", options.size},
                        {"scenario", premium ? "one_premium_venue" : "aligned"},
                        {"positive_gross", expected_positive}});
    return timings;
}

Json run_premium(int foreign_venues, int samples) {
    std::vector<PriceInput> inputs;
    const int depth = 50;
    auto add = [&](const string &venue, const string &base, const string &quote, int midpoint) {
        Book book{Json::array(), Json::array(), observed - 30,
                  Response{nullptr, observed - 50, observed - 20, {}}};
        for (int d = 1; d <= depth; ++d) {
            book.bids.push_back({std::to_string(midpoint - d), "25"});
            book.asks.push_back({std::to_string(midpoint + d), "25"});
        }
        inputs.push_back({venue, venue, {base + quote, base, quote, "spot", true}, std::move(book)});
    };
    add("local", "ABC", "KRW", 125000);
    add("local", "USDT", "KRW", 1250);
    for (int i = 0; i < foreign_venues; ++i)
        add("foreign-" + std::to_string(i), "ABC", "USDT", 100 + i);
    PricingOptions options;
    options.size = "0.1";
    options.fee_bps = "10";
    options.as_of = observed;
    const int directions = 2 * foreign_venues;
    auto timings = measure(
        samples, directions, [&] { return price_premium(inputs, options, "ABC", "KRW", "USDT"); },
        [&](const Json &report) {
            if (report.at("routes").size() != static_cast<size_t>(directions) ||
                report.at("coverage").at("fee_adjusted_evaluated") != directions)
                throw std::runtime_error("premium benchmark fixture route coverage changed");
        });
    timings.update(Json{{"foreign_venues", foreign_venues},
                        {"local_markets", 2},
                        {"levels_per_side", depth},
                        {"size", options.size},
                        {"fee_bps", *options.fee_bps}});
    return timings;
}
} // namespace

int main(int argc, char **argv) {
    try {
        int samples = 101;
        bool premium_only = false, have_samples = false;
        for (int i = 1; i < argc; ++i) {
            const std::string_view option = argv[i];
            if (option == "--premium" && !premium_only) {
                premium_only = true;
                continue;
            }
            if (option != "--samples" || have_samples || i + 1 == argc)
                throw std::invalid_argument("usage: arb-bench [--premium] [--samples 1..10000]");
            have_samples = true;
            const std::string_view arg = argv[++i];
            const auto end = arg.data() + arg.size();
            const auto parsed = std::from_chars(arg.data(), end, samples);
            if (parsed.ec != std::errc{} || parsed.ptr != end || samples < 1 || samples > 10000)
                throw std::invalid_argument("--samples must be an integer from 1 to 10000");
        }
        arb::Json cases = arb::Json::array();
        if (premium_only) {
            for (int foreign_venues : {1, 2, 32})
                cases.push_back(run_premium(foreign_venues, samples));
        } else {
            for (int venues : {2, 10, 100})
                for (int depth : {1, 50})
                    for (bool premium : {false, true})
                        cases.push_back(run(venues, depth, premium, samples));
        }
        const arb::Json result = {
            {"operation", premium_only ? "price_premium including in-memory report construction"
                                       : "price_spreads including in-memory report construction"},
            {"clock", "steady_clock"},
            {"percentile_method", "nearest_rank"},
            {"samples_per_case", samples},
            {"warmups_per_case", warmups},
            {"compiler", compiler},
            {"cases", std::move(cases)}};
        std::cout << result.dump(2) << '\n';
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
