#include "arb/conversion.hpp"

#include <algorithm>
#include <cstdint>
#include <random>
#include <stdexcept>

namespace {
using namespace arb;

void check(bool condition, const string &message) {
    if (!condition)
        throw std::runtime_error("premium: " + message);
}

PriceInput feed(const string &venue, const string &base, const string &quote, const string &bid,
                const string &ask) {
    PriceInput p{venue, venue, {base + "-" + quote, base, quote, "spot", true}, {}};
    p.book.bids = Json::array({{bid, "20"}});
    p.book.asks = Json::array({{ask, "20"}});
    p.book.transport.requested_ms = 99960;
    p.book.transport.received_ms = 99990;
    p.book.exchange_ms = 99980;
    return p;
}

struct Fixture {
    std::vector<PriceInput> books{feed("local", "ABC", "KRW", "130", "140"),
                                  feed("foreign", "ABC", "USDT", "8", "10"),
                                  feed("local", "USDT", "KRW", "9", "10")};
    PricingOptions options;

    Fixture() {
        books[2].book.bids = Json::array({{"9", "4"}, {"8", "20"}});
        books[2].book.asks = Json::array({{"10", "5"}, {"12", "20"}});
        options.as_of = 100000;
        options.max_age_ms = 1000;
        options.max_skew_ms = 100;
        options.fee_bps = "250";
        options.venue_fee_bps["local"] = "100";
    }

    Json routes() const {
        return price_premium(books, options, "ABC", "KRW", "USDT").at("routes");
    }
};

const Json &route(const Json &rows, const string &direction) {
    for (const auto &row : rows)
        if (row.at("direction") == direction)
            return row;
    throw std::runtime_error("missing premium direction " + direction);
}

void check_bps(const Json &row, const char *field, const mpq_class &profit, const mpq_class &cost) {
    const mpq_class reported = parse_decimal(row.at(field).get<string>());
    const mpq_class error = reported - 10000 * profit / cost;
    check(abs(error) < mpq_class("1/10000000000000000"),
          string(field) + " uses the corresponding cash outlay as denominator");
}

void test_cash_flows() {
    Fixture f;
    const auto rows = f.routes();
    check(rows.size() == 2, "both directions, including a negative premium");
    const auto &inbound = route(rows, "buy_foreign_sell_local");
    const auto &outbound = route(rows, "buy_local_sell_foreign");
    // Inbound: buy 10 USDT gross, 10.25 after foreign fee. The second FX
    // level reprices all quantity beyond the first 5 USDT at 12 KRW each.
    check(inbound.at("gross_local") == "20" && inbound.at("fee_adjusted_local") == "14.57",
          "buy-reference cash flow walks asks for the fee-adjusted amount");
    // Outbound: sell 8 USDT gross or 7.8 after foreign fee, against the
    // 4 USDT bid at 9 KRW and the next bid at 8 KRW.
    check(outbound.at("gross_local") == "-72" && outbound.at("fee_adjusted_local") == "-75.664",
          "sell-reference cash flow walks bids after deducting foreign fees");
    check_bps(inbound, "gross_bps", 20, 110);
    check_bps(inbound, "fee_adjusted_bps", mpq_class(1457, 100), mpq_class(11413, 100));
    check_bps(outbound, "gross_bps", -72, 140);
    check_bps(outbound, "fee_adjusted_bps", mpq_class(-75664, 1000), mpq_class(1414, 10));

    f.options.fee_bps.reset();
    for (const auto &row : f.routes()) {
        check(row.at("fee_adjusted_local").is_null() && row.at("fee_adjusted_bps").is_null(),
              "missing foreign fee must leave net quantities unknown");
    }
    f.options.fee_bps = "250";
    f.books[2].book.asks = Json::array({{"10", "5"}, {"12", "5"}});
    const auto shallow = f.routes();
    const auto &gross_only = route(shallow, "buy_foreign_sell_local");
    check(gross_only.at("gross_local") == "20" && gross_only.at("fee_adjusted_local").is_null() &&
              gross_only.at("fee_adjusted_bps").is_null(),
          "gross depth exactly covers 10 USDT but not the 10.25 USDT fee-inclusive leg");
    check(route(shallow, "buy_local_sell_foreign").at("fee_adjusted_local") == "-75.664",
          "a shallow FX ask must not disable selling at the bids");
    f.books[2].book.bids = Json::array({{"9", "4"}, {"8", "3.8"}});
    const auto trimmed = f.routes();
    const auto &net_only = route(trimmed, "buy_local_sell_foreign");
    check(net_only.at("gross_local").is_null() && net_only.at("gross_bps").is_null() &&
              net_only.at("fee_adjusted_local") == "-75.664",
          "the 7.8 USDT net proceeds fit even though the 8 USDT fee-free proceeds do not");
}

void test_fx_lots_and_fees() {
    Fixture f;
    f.books[2].market.details["size_step"] = "1";
    const auto rows = f.routes();
    const auto &inbound = route(rows, "buy_foreign_sell_local");
    const auto &outbound = route(rows, "buy_local_sell_foreign");
    check(inbound.at("fee_adjusted_fx_quantity") == "11" &&
              inbound.at("fee_adjusted_reference_dust") == "0.75" &&
              inbound.at("fee_adjusted_local") == "5.48",
          "buy 11 whole reference units, conservatively value 0.75 leftover at zero");
    check(outbound.at("fee_adjusted_fx_quantity") == "7" &&
              outbound.at("fee_adjusted_reference_dust") == "0.8" &&
              outbound.at("fee_adjusted_local") == "-82",
          "sell 7 whole reference units, conservatively value 0.8 unsold at zero");
    f.options.fee_bps = "10000";
    const auto catastrophic = f.routes();
    const auto &full_fee = route(catastrophic, "buy_local_sell_foreign");
    check(full_fee.at("fee_adjusted_local") == "-141.4" && full_fee.at("fee_adjusted_bps") == "-10000",
          "foreign sale fee of 100% consumes all proceeds before conversion");
}

void test_route_eligibility() {
    auto excluded = [](auto change, const string &reason) {
        Fixture f;
        change(f);
        check(f.routes().empty(), reason);
    };
    excluded([](Fixture &f) { f.books[2].market.type = "swap"; }, "derivative FX book");
    excluded([](Fixture &f) { f.books[1].market.tradable = false; }, "restricted foreign book");
    excluded([](Fixture &f) { f.books[2].book.bids.edit([](Json &levels) { levels[0][0] = "11"; }); },
             "crossed FX book");
    excluded([](Fixture &f) { f.books[2].market.details["min_notional"] = "200"; },
             "local conversion minimum applies to actual local notional");
    excluded([](Fixture &f) { f.books[1].market.details["size_step"] = "3"; },
             "foreign venue lot increment excludes the requested size of one");
    excluded([](Fixture &f) { f.books[2].book.exchange_ms = 98800; }, "stale FX timestamp");
    excluded([](Fixture &f) { f.books[1].book.exchange_ms = 99600; }, "fresh yet skewed foreign clock");
    excluded([](Fixture &f) { f.books[2].venue = "another-local"; }, "FX requires same local venue");
    excluded([](Fixture &f) { f.books[1].operator_id = "local"; }, "foreign venue shares operator");
    excluded([](Fixture &f) { f.books[1].market.details["liquidity_source"] = "local"; },
             "remote endpoint republishes the same local operator's liquidity");
    excluded([](Fixture &f) { f.books[2].market.base = "USD"; }, "fiat and stablecoins cannot substitute");
    excluded(
        [](Fixture &f) {
            f.books[2].book.asks = Json::array({{"10", "1"}});
            f.books[2].book.bids = Json::array({{"9", "1"}});
        },
        "insufficient conversion depth in both directions");
}

void test_triangle_identity() {
    Fixture f;
    f.options.require_verified_identity = true;
    auto &domestic = f.books[0].market.details;
    auto &foreign = f.books[1].market.details;
    auto &fx = f.books[2].market.details;
    domestic["base_identity"] = foreign["base_identity"] = "chain:abc";
    domestic["quote_identity"] = fx["quote_identity"] = "fiat:krw";
    foreign["quote_identity"] = "chain:usdt";
    check(f.routes().empty(), "strict comparison needs the conversion market's base pin");
    fx["base_identity"] = "chain:usdt";
    check(f.routes().size() == 2, "strict, coherent three-instrument triangle");
    f.options.require_verified_identity = false;
    fx["base_identity"] = "chain:bridged-usdt";
    check(f.routes().empty(), "explicit reference asset collision in ticker mode");
    fx["base_identity"] = "chain:usdt";
    fx["quote_identity"] = "synthetic:krw";
    check(f.routes().empty(), "explicit local-quote collision in ticker mode");
    fx["quote_identity"] = "fiat:krw";
    foreign["base_identity"] = "chain:other-abc";
    check(f.routes().empty(), "explicit asset collision in ticker mode");
}

// Price/size inputs are whole units; fee-adjusted FX amounts use 1e-4
// reference units and final cash flows use 1e-8 local units. Walk generated
// levels directly so the oracle does not share the production prefix index.
void test_depth_boundaries() {
    constexpr std::int64_t scale = 10000;
    std::mt19937 rng(20261205);
    int valued = 0, insufficient = 0;
    for (int trial = 0; trial < 120; ++trial) {
        Fixture f;
        auto &fx = f.books[2].book;
        fx.bids.clear();
        fx.asks.clear();
        const int count = 2 + static_cast<int>(rng() % 9);
        const int edge = trial % 2 ? count - 1 : static_cast<int>(rng() % count);
        int boundary = 0, bid = 95, ask = 100;
        struct Level {
            int bid, ask, size;
        };
        std::vector<Level> levels;
        for (int level = 0; level < count; ++level) {
            const int size = 10 + static_cast<int>(rng() % 20);
            bid -= 1 + static_cast<int>(rng() % 3);
            ask += 1 + static_cast<int>(rng() % 3);
            levels.push_back({bid, ask, size});
            fx.bids.push_back({std::to_string(bid), std::to_string(size)});
            fx.asks.push_back({std::to_string(ask), std::to_string(size)});
            if (level <= edge)
                boundary += size;
        }
        const int foreign_bid = boundary + trial % 3 - 1 - (trial % 4 < 2 ? 2 : 0);
        const int foreign_ask = foreign_bid + 2;
        f.books[1] = feed("foreign", "ABC", "USDT", std::to_string(foreign_bid), std::to_string(foreign_ask));
        const int local_fee = 1 + static_cast<int>(rng() % 100);
        const int foreign_fee = 101 + static_cast<int>(rng() % 500);
        f.options.venue_fee_bps = {{"local", std::to_string(local_fee)},
                                   {"foreign", std::to_string(foreign_fee)}};
        const auto rows = f.routes();
        for (const bool inbound : {false, true}) {
            const string direction = inbound ? "buy_foreign_sell_local" : "buy_local_sell_foreign";
            const auto it = std::find_if(rows.begin(), rows.end(),
                                         [&](const Json &row) { return row.at("direction") == direction; });
            bool any_fill = false;
            for (const bool fee_adjusted : {false, true}) {
                const int local_bps = fee_adjusted ? local_fee : 0;
                const int foreign_bps = fee_adjusted ? foreign_fee : 0;
                std::int64_t remaining =
                    inbound ? foreign_ask * (scale + foreign_bps) : foreign_bid * (scale - foreign_bps);
                std::int64_t fx_cash = 0;
                for (const auto &level : levels) {
                    const auto take = std::min(remaining, level.size * scale);
                    fx_cash += take * (inbound ? level.ask : level.bid);
                    remaining -= take;
                }
                const string prefix = fee_adjusted ? "fee_adjusted" : "gross";
                if (remaining > 0) {
                    ++insufficient;
                    check(it == rows.end() || it->at(prefix + "_local").is_null(),
                          "partial FX fill yielded a value");
                    continue;
                }
                ++valued;
                any_fill = true;
                check(it != rows.end(), "missing full FX fill");
                const auto cost = (inbound ? fx_cash : 140 * scale) * (scale + local_bps);
                const auto proceeds = (inbound ? 130 * scale : fx_cash) * (scale - local_bps);
                for (const auto &[suffix, ticks] :
                     {std::pair{"_cost_local", cost}, std::pair{"_proceeds_local", proceeds},
                      std::pair{"_local", proceeds - cost}}) {
                    const auto amount = parse_decimal(it->at(prefix + suffix).get<string>());
                    check(amount * 100000000 == mpz_class(std::to_string(ticks)),
                          "FX prefix disagrees with linear walk");
                }
            }
            check(any_fill == (it != rows.end()), "route existence disagrees with linear depth");
        }
    }
    check(valued > 0 && insufficient > 0 && valued + insufficient == 480, "seeded coverage");
}
} // namespace

void test_conversion() {
    test_cash_flows();
    test_fx_lots_and_fees();
    test_route_eligibility();
    test_triangle_identity();
    test_depth_boundaries();
}
