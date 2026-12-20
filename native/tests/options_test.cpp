#include "arb/options.hpp"

#include <cmath>
#include <stdexcept>

namespace {
using namespace arb;
void require(bool condition, const char *reason) {
    if (!condition)
        throw std::runtime_error(reason);
}
bool close(const Json &value, double expected, double tolerance) {
    return value.is_string() && std::abs(std::stod(value.get<string>()) - expected) <= tolerance;
}
} // namespace

void test_options() {
    const Millis as_of = 1700000000000;
    const Millis year = as_of + 365LL * 24 * 3600 * 1000;
    // Known Black-Scholes values at S=K=100, r=0, T=1, sigma=0.2.
    const std::vector<OptionQuote> quotes{{"BTC-C", "call", 100, 100, 7.965567455405804, year, 2},
                                          {"BTC-P", "put", 100, 100, 7.965567455405804, year}};
    const auto report = analyze_options(quotes, as_of);
    const auto &call = report.at("contracts").at(0);
    const auto &put = report.at("contracts").at(1);
    require(call.at("time_to_expiry_years").get<string>() == "1", "year fraction changed");
    require(report.at("expiries").size() == 1 && report.at("expiries").at(0) == year,
            "expiry summary changed");
    const auto &parity = report.at("parity").at(0);
    require(parity.at("pairs").size() == 1 && parity.at("implied_forward") == "100" &&
                parity.at("dispersion_bps").is_null(),
            "single-strike parity changed");
    require(close(call.at("implied_vol"), 0.2, 1e-6), "implied vol changed");
    require(close(call.at("delta"), 0.539827837277029, 1e-8), "delta changed");
    require(close(call.at("gamma"), 0.01984762737385059, 1e-8), "gamma changed");
    require(close(call.at("vega"), 0.39695254747701175, 1e-8), "vega changed");
    require(close(call.at("theta"), -0.010875412259644158, 1e-8), "theta changed");
    // Put-call parity: with r=0 and S=K both sides price the same and share the IV.
    require(call.at("implied_vol") == put.at("implied_vol"), "put-call parity changed");
    require(close(put.at("delta"), 0.539827837277029 - 1, 1e-8), "put delta changed");
    require(call.at("intrinsic") == "0" && call.at("time_value") == "7.965567455" &&
                call.at("breakeven") == "107.9655675",
            "call payoff fields changed");
    require(put.at("breakeven") == "92.03443254", "put breakeven changed");
    // Net greeks weight each contract by its size: two calls plus one put.
    const auto &net = report.at("net").at("100");
    require(net.at("contracts") == 2 && net.at("unpriced") == 0, "net contract count changed");
    require(close(net.at("delta"), 2 * 0.539827837277029 - 0.460172162722971, 1e-9), "net delta changed");
    require(close(net.at("gamma"), 3 * 0.01984762737385059, 1e-9), "net gamma changed");
    require(close(net.at("vega"), 3 * 0.39695254747701175, 1e-9), "net vega changed");
    // The smile summary groups by expiry and picks the strike nearest the underlying.
    const auto &smile = report.at("surface").at(0);
    require(report.at("surface").size() == 1 && smile.at("atm_strike") == "100" &&
                smile.at("strikes").size() == 1,
            "surface grouping changed");
    require(smile.at("atm_iv") == "0.2" && smile.at("strikes").at(0).at("call_iv") == "0.2" &&
                smile.at("strikes").at(0).at("put_iv") == "0.2",
            "surface iv changed");
    // Re-pricing scenarios: a 10% spot rally, a 10% vol rally and one year of decay.
    const std::vector<OptionScenario> scenarios{{1000, 0, 0}, {0, 1000, 0}, {0, 0, 365}};
    const auto shocked = analyze_options(quotes, as_of, 0.0, scenarios);
    require(shocked.at("scenarios").size() == 3, "scenario count changed");
    const auto &spot_up = shocked.at("scenarios").at(0);
    require(close(spot_up.at("contracts").at(0).at("price"), 14.292010941409885, 1e-6),
            "spot scenario price changed");
    require(close(spot_up.at("pnl"), 8.97933045801225, 1e-6), "spot scenario pnl changed");
    require(close(shocked.at("scenarios").at(1).at("pnl"), 2.380485159172686, 1e-6), "vol scenario pnl changed");
    const auto &expired = shocked.at("scenarios").at(2);
    require(close(expired.at("contracts").at(0).at("price"), 0.0, 1e-12), "expired option kept time value");
    require(close(expired.at("pnl"), -23.89670236621741, 1e-6), "expiry pnl changed");
    bool scenario_rejected = false;
    try {
        (void)analyze_options(quotes, as_of, 0.0, {{0, -10000, 0}});
    } catch (const std::invalid_argument &) {
        scenario_rejected = true;
    }
    require(scenario_rejected, "an impossible vol scenario was accepted");
    // A one-hour, 30%-out-of-the-money call can imply far more than 500% vol.
    const Millis hour = as_of + 3600 * 1000;
    const std::vector<OptionQuote> short_dated{{"1H", "call", 100, 130, 0.01, hour}};
    const auto wide = analyze_options(short_dated, as_of).at("contracts").at(0);
    require(close(wide.at("implied_vol"), 8.949858, 0.01), "the implied vol bracket capped at 500%");
    // Expiry payoff of the straddle: symmetric V with two breakevens.
    const auto &payoff = report.at("payoff");
    require(payoff.at("points").size() == 21 && payoff.at("breakevens").size() == 2,
            "payoff grid changed");
    require(close(payoff.at("max_profit"), 176.10329763378257, 1e-6), "max profit changed");
    require(close(payoff.at("max_loss"), -23.89670236621741, 1e-6), "max loss changed");
    require(close(payoff.at("breakevens").at(0), 76.10329763378259, 1e-6) &&
                close(payoff.at("breakevens").at(1), 111.94835118310871, 1e-6),
            "breakevens changed");
    // Hedging nets the sized chain delta against an existing position delta.
    const auto hedge = hedge_delta(quotes, as_of, 0.0, -0.1);
    require(hedge.at("hedge").at("side") == "sell" &&
                close(hedge.at("hedge").at("size"), 0.519483511831087, 1e-9),
            "hedge size changed");
    require(close(hedge.at("net_delta"), 0.519483511831087, 1e-9), "net delta changed");
    const auto cover = hedge_delta(quotes, as_of, 0.0, -1.0);
    require(cover.at("hedge").at("side") == "buy" &&
                close(cover.at("hedge").at("size"), 0.380516488168913, 1e-9),
            "short hedge changed");
    bool mixed_rejected = false;
    try {
        (void)hedge_delta({OptionQuote{"A", "call", 100, 100, 1, year},
                           OptionQuote{"B", "call", 101, 100, 1, year}}, as_of, 0.0, 0);
    } catch (const std::invalid_argument &) {
        mixed_rejected = true;
    }
    require(mixed_rejected, "a multi-underlying chain was hedged");
    // ISO-8601 UTC instants are accepted alongside epoch milliseconds.
    require(option_time("1700000000000") == 1700000000000, "millisecond time changed");
    require(option_time("2024-11-13T22:13:20Z") == 1731536000000, "iso time changed");
    require(option_time("2024-11-13T22:13:20.500Z") == 1731536000500, "iso milliseconds changed");
    require(option_time("2024-11-13T22:13:20.5Z") == 1731536000500, "short iso fraction changed");
    bool time_rejected = false;
    try {
        (void)option_time("2024-11-13 22:13:20");
    } catch (const std::invalid_argument &) {
        time_rejected = true;
    }
    require(time_rejected, "a malformed timestamp was accepted");
    bool empty_rejected = false;
    try {
        (void)analyze_options({}, as_of);
    } catch (const std::invalid_argument &) {
        empty_rejected = true;
    }
    require(empty_rejected, "an empty chain was priced");
    // Two strikes agreeing on the forward show no dispersion; a 5-cent put
    // disagreement at the upper strike shifts it and both deviations.
    const std::vector<OptionQuote> crossed{
        {"C95", "call", 100, 95, 7.0, year, 1},   {"P95", "put", 100, 95, 2.0, year, 1},
        {"C105", "call", 100, 105, 3.2, year, 1}, {"P105", "put", 100, 105, 8.25, year, 1}};
    const auto cross = analyze_options(crossed, as_of);
    const auto &cross_parity = cross.at("parity").at(0);
    require(cross_parity.at("pairs").size() == 2 &&
                close(cross_parity.at("pairs").at(0).at("implied_forward"), 100.0, 1e-9) &&
                close(cross_parity.at("pairs").at(1).at("implied_forward"), 99.95, 1e-9),
            "per-strike implied forward changed");
    require(close(cross_parity.at("implied_forward"), 99.975, 1e-9), "mean implied forward changed");
    require(close(cross_parity.at("dispersion_bps"), 5.001250312578144, 1e-6),
            "parity dispersion changed");
    require(close(cross_parity.at("pairs").at(0).at("deviation_bps"), 2.500625156289072, 1e-6),
            "parity strike deviation changed");
    bool duplicate_rejected = false;
    try {
        (void)analyze_options({quotes.at(0), quotes.at(0)}, as_of);
    } catch (const std::invalid_argument &) {
        duplicate_rejected = true;
    }
    require(duplicate_rejected, "a duplicate call was accepted");
    // 25-delta wings pick the strike nearest each delta: call 110 (0.36 beats
    // 0.72) and put 90 (-0.28 beats -0.64).
    const std::vector<OptionQuote> wings{{"C90", "call", 100, 90, 13.589108116054796, year},
                                        {"P90", "put", 100, 90, 3.5891081160548026, year},
                                        {"C110", "call", 100, 110, 4.292010941409892, year},
                                        {"P110", "put", 100, 110, 14.292010941409899, year}};
    const auto wing_surface = analyze_options(wings, as_of).at("surface").at(0);
    require(wing_surface.at("call_25d").at("strike") == "110" &&
                wing_surface.at("put_25d").at("strike") == "90",
            "25-delta wings changed");
    require(close(wing_surface.at("skew_25d"), 0.0, 1e-6), "25-delta skew changed");
    // A price at intrinsic value has no implied vol, so no greeks.
    const std::vector<OptionQuote> intrinsic{{"ITM", "call", 100, 50, 50, year}};
    const auto flat = analyze_options(intrinsic, as_of).at("contracts").at(0);
    require(flat.at("implied_vol").is_null() && flat.at("delta").is_null(),
            "an intrinsic-only price produced greeks");
    require(flat.at("intrinsic") == "50" && flat.at("time_value") == "0" && flat.at("breakeven") == "100",
            "intrinsic-only payoff fields changed");
    for (const auto &bad : {OptionQuote{"X", "swap", 100, 100, 1, year}, OptionQuote{"X", "call", 0, 100, 1, year},
                            OptionQuote{"X", "call", 100, 100, 1, as_of},
                            OptionQuote{"X", "call", 100, 100, 1, year, 0}}) {
        bool rejected = false;
        try {
            (void)analyze_options({bad}, as_of);
        } catch (const std::invalid_argument &) {
            rejected = true;
        }
        require(rejected, "invalid option was accepted");
    }
}
