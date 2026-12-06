#include "arb/live_pricing.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace arb;
using detail::LivePricing;
using Clock = std::chrono::steady_clock;
using Nanoseconds = std::chrono::nanoseconds;
constexpr Millis wall_start = 1'800'000'000'000;
constexpr Clock::time_point steady_start{std::chrono::seconds(1)};
constexpr std::size_t warmups = 30;

struct Venue {
    const char *id;
    int levels;
    const char *quote;
};

// Fixed synthetic markets. The labels identify each ladder and comparison group.
constexpr Venue venues[] = {
    {"upbit", 30, "KRW"},    {"bithumb", 15, "KRW"},     {"coinone", 16, "KRW"},
    {"binance", 20, "USDT"}, {"okx", 400, "USDT"},       {"bybit", 50, "USDT"},
    {"gate", 100, "USDT"},   {"kucoin", 50, "USDT"},     {"lbank", 200, "USDT"},
    {"htx", 150, "USDT"},    {"bitfinex", 25, "USD"},    {"coinbase", 50, "USD"},
    {"kraken", 10, "USD"},   {"bitstamp", 100, "USD"},   {"cryptocom", 50, "USDT"},
    {"bitget", 15, "USDT"},  {"mexc", 20, "USDT"},       {"bingx", 100, "USDT"},
    {"xt", 50, "USDT"},      {"tokocrypto", 20, "USDT"}, {"binancetr", 20, "USDT"},
    {"digitalx", 30, "AUD"},
};

enum class Scenario { aligned, two_premiums, dispersed };

std::vector<BookUpdate> make_updates(std::size_t count, std::size_t samples, Scenario scenario) {
    std::vector<BookUpdate> inputs;
    inputs.reserve(count + warmups + samples);
    for (std::size_t i = 0; i < count + warmups + samples; ++i) {
        const auto index = i % count;
        const auto &venue = venues[index];
        int premium = 0;
        if (scenario == Scenario::two_premiums && (index == 4 || index == 1))
            premium = 15;
        if (scenario == Scenario::dispersed)
            premium = static_cast<int>(index) * 7;
        const int center = 10000 + premium + static_cast<int>(i / count % 3);
        const auto timestamp = wall_start + static_cast<Millis>(i);
        const string quote = venue.quote;
        BookUpdate update;
        update.id = update.operator_id = venue.id;
        update.product = "BTC-" + quote;
        update.market = std::make_shared<Market>(Market{update.product, "BTC", quote, "spot", true});
        Book book{Json::array(), Json::array(), timestamp - 2,
                  Response{nullptr, timestamp - 1, timestamp, {}}};
        for (int level = 1; level <= venue.levels; ++level) {
            book.bids.push_back({std::to_string(center - 1 - level) + ".12345678", "0.037"});
            book.asks.push_back({std::to_string(center + 1 + level) + ".12345678", "0.041"});
        }
        update.book = std::make_shared<Book>(std::move(book));
        update.status = "synchronized";
        update.updates = i / count + 1;
        update.epoch = 1;
        update.metadata_expires = steady_start + std::chrono::minutes(1);
        inputs.push_back(std::move(update));
    }
    return inputs;
}

double percentile_us(const std::vector<Nanoseconds> &sorted, std::size_t percentile) {
    return sorted[(sorted.size() * percentile + 99) / 100 - 1].count() / 1000.0;
}

void run(std::size_t count, Scenario scenario, std::size_t samples, std::ostream *transcript) {
    PricingOptions options;
    options.size = "0.09";
    if (scenario != Scenario::aligned)
        options.fee_bps = "10";
    options.venue_fee_bps = {{"okx", "5"}, {"upbit", "15"}};
    options.max_age_ms = 100;
    options.max_skew_ms = 100;
    LivePricing live(options);
    const auto inputs = make_updates(count, samples, scenario);
    std::vector<Nanoseconds> pricing, dumps;
    pricing.reserve(samples);
    dumps.reserve(samples);
    std::size_t edges = 0, books = 0, positives = 0, directions = 0, bytes = 0;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const auto start = Clock::now();
        const auto rows = live.observe(inputs[i], wall_start + static_cast<Millis>(i),
                                       steady_start + std::chrono::milliseconds(i));
        const auto priced = Clock::now();
        std::size_t encoded_bytes = 0;
        for (const auto &row : rows) {
            const auto encoded = row.dump();
            encoded_bytes += encoded.size() + 1;
            if (transcript)
                *transcript << encoded << '\n';
        }
        const auto dumped = Clock::now();
        if (i < count + warmups)
            continue;
        pricing.push_back(std::chrono::duration_cast<Nanoseconds>(priced - start));
        dumps.push_back(std::chrono::duration_cast<Nanoseconds>(dumped - priced));
        bytes += encoded_bytes;
        for (const auto &row : rows) {
            if (row.at("event") == "book") {
                ++books;
                directions += row.at("spot_comparison_coverage").at("evaluated").get<std::size_t>();
                positives += row.at("spot_spreads").size();
            } else if (row.at("event") == "opportunity")
                ++edges;
        }
    }
    const auto scenario_id = static_cast<std::size_t>(scenario);
    const std::array<std::size_t, 3> expected_spreads =
        count == 10 ? std::array<std::size_t, 3>{0, 8, 24} : std::array<std::size_t, 3>{0, 15, 100};
    const std::size_t expected_directions = count == 10 ? 48 : 200;
    if (books != samples || directions != samples * expected_directions ||
        positives != samples * expected_spreads[scenario_id])
        throw std::runtime_error("live pricing benchmark fixture coverage changed");
    std::sort(pricing.begin(), pricing.end());
    std::sort(dumps.begin(), dumps.end());
    const Json result = {{"venues", count},
                         {"scenario", scenario_id},
                         {"samples", samples},
                         {"books", books},
                         {"evaluated_directions", directions},
                         {"positive_book_spreads", positives},
                         {"opportunity_records", edges},
                         {"serialized_bytes", bytes},
                         {"pricing_p50_us", percentile_us(pricing, 50)},
                         {"pricing_p95_us", percentile_us(pricing, 95)},
                         {"pricing_p99_us", percentile_us(pricing, 99)},
                         {"json_dump_p50_us", percentile_us(dumps, 50)},
                         {"json_dump_p95_us", percentile_us(dumps, 95)}};
    std::cout << result.dump() << '\n';
}
} // namespace

int main(int argc, char **argv) {
    try {
        constexpr auto usage = "usage: arb-live-pricing-bench [--samples 1..10000] [--transcript PATH]";
        std::size_t samples = 550;
        bool samples_set = false;
        std::string_view transcript_path;
        for (int i = 1; i < argc; ++i) {
            const std::string_view flag = argv[i];
            if (i + 1 == argc)
                throw std::invalid_argument(usage);
            if (flag == "--samples" && !samples_set) {
                const std::string_view value = argv[++i];
                const auto end = value.data() + value.size();
                const auto parsed = std::from_chars(value.data(), end, samples);
                if (parsed.ec != std::errc{} || parsed.ptr != end || samples < 1 || samples > 10000)
                    throw std::invalid_argument(usage);
                samples_set = true;
            } else if (flag == "--transcript" && transcript_path.empty()) {
                transcript_path = argv[++i];
                if (transcript_path.empty() || transcript_path.starts_with("--"))
                    throw std::invalid_argument(usage);
            } else
                throw std::invalid_argument(usage);
        }
        std::ofstream transcript;
        if (!transcript_path.empty()) {
            transcript.open(transcript_path.data(), std::ios::binary);
            if (!transcript)
                throw std::runtime_error("could not open transcript output");
            transcript.exceptions(std::ios::badbit | std::ios::failbit);
        }
        auto *output = transcript.is_open() ? &transcript : nullptr;
        for (std::size_t count : {10, 22})
            for (auto scenario : {Scenario::aligned, Scenario::two_premiums, Scenario::dispersed})
                run(count, scenario, samples, output);
        if (output)
            transcript.close();
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
