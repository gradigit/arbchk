#include "arb/universe.hpp"
#include <algorithm>
#include <stdexcept>

namespace {
using namespace arb;

void check(bool result, const char *label) {
    if (!result)
        throw std::runtime_error(label);
}

void expect_invalid(const std::vector<Adapter> &adapters) {
    try {
        venue_coverage(adapters);
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("expected invalid adapter registration to be rejected");
}
} // namespace

void test_universe() {
    using namespace arb;
    std::vector<Adapter> adapters{
        {"example", "example", "https://venue.example/docs", {}, {}, {}},
        {"binanceusdm", "binance", "https://venue.example/derivatives", {}, {}, {}},
        {"binance",
         "binance",
         "https://venue.example/spot",
         [](const Get &) -> Catalog { throw std::runtime_error("coverage invoked catalog"); },
         [](const Get &, const Market &) -> Book { throw std::runtime_error("coverage invoked book"); },
         [](const Get &, const Market &, int) -> Json { throw std::runtime_error("coverage invoked trades"); },
         [](const Get &, const string &, const string &) -> Catalog {
             throw std::runtime_error("coverage invoked spot lookup");
         }},
    };

    const auto report = venue_coverage(adapters);
    check(report.at("source") == "native_adapters", "coverage source must be the adapter registry");
    check(report.at("summary") == Json{{"native_operators", 2},
                                       {"native_surfaces", 3},
                                       {"catalog_surfaces", 1},
                                       {"spot_catalog_surfaces", 1},
                                       {"book_surfaces", 1},
                                       {"tape_surfaces", 1},
                                       {"live_book_surfaces", 1},
                                       {"live_tape_surfaces", 1}},
          "incorrect counts for implemented capabilities");

    const auto &venues = report.at("venues");
    check(venues.at(0).at("operator_id") == "binance" && venues.at(1).at("operator_id") == "example",
          "expected operators ordered by native ID");
    const auto &surfaces = venues.at(0).at("native_surfaces");
    check(surfaces.size() == 2 && surfaces.at(0).at("id") == "binance" && surfaces.at(1).at("id") == "binanceusdm",
          "expected grouped surfaces ordered by native ID");

    const auto &spot = surfaces.at(0);
    check(spot.at("docs") == "https://venue.example/spot" && spot.at("operator_id") == "binance" &&
              spot.at("catalog") == true && spot.at("spot_catalog") == true && spot.at("book") == true &&
              spot.at("tape") == true && spot.at("live_book") == true && spot.at("live_tape") == true &&
              spot.at("live_depth_limit").get<int>() > 0 && spot.at("live_unavailable_reason").is_null(),
          "coverage lost implemented capabilities or source metadata");

    const auto &unsupported = venues.at(1).at("native_surfaces").at(0);
    check(unsupported.at("catalog") == false && unsupported.at("spot_catalog") == false &&
              unsupported.at("book") == false && unsupported.at("tape") == false &&
              unsupported.at("live_book") == false && unsupported.at("live_tape") == false &&
              unsupported.at("live_depth_limit").is_null() && unsupported.at("live_unavailable_reason").is_string(),
          "coverage incorrectly reported capabilities for an unimplemented surface");

    std::reverse(adapters.begin(), adapters.end());
    check(venue_coverage(adapters) == report, "coverage order depends on adapter registration order");

    auto duplicate = adapters.front();
    duplicate.operator_id = "other";
    adapters.push_back(duplicate);
    expect_invalid(adapters);
    expect_invalid({{"", "example", "", {}, {}, {}}});
    expect_invalid({{"example", "", "", {}, {}, {}}});

    const auto empty = venue_coverage({});
    check(empty.at("venues").empty() && empty.at("summary").at("native_surfaces") == 0,
          "empty registry must have an empty venue list and zero totals");
}
