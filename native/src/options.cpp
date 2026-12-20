#include "arb/options.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <map>
#include <sstream>

namespace arb {
namespace {
constexpr double year_ms = 365.0 * 24 * 60 * 60 * 1000;

double normal_cdf(double x) {
    return 0.5 * std::erfc(-x / std::sqrt(2.0));
}
double normal_pdf(double x) {
    return std::exp(-0.5 * x * x) / std::sqrt(2 * std::acos(-1.0));
}
string number_text(double value) {
    std::ostringstream out;
    out.precision(10);
    out << value;
    return out.str();
}

double price(bool call, double spot, double strike, double rate, double vol, double years) {
    const double sqrt_t = std::sqrt(years);
    const double d1 = (std::log(spot / strike) + (rate + 0.5 * vol * vol) * years) / (vol * sqrt_t);
    const double d2 = d1 - vol * sqrt_t;
    const double discount = std::exp(-rate * years);
    return call ? spot * normal_cdf(d1) - strike * discount * normal_cdf(d2)
                : strike * discount * normal_cdf(-d2) - spot * normal_cdf(-d1);
}

std::optional<double> implied_vol(double target, bool call, double spot, double strike, double rate,
                                  double years) {
    const double discount = std::exp(-rate * years);
    const double lower = std::max(0.0, call ? spot - strike * discount : strike * discount - spot);
    if (!(target > lower) || years <= 0)
        return std::nullopt;
    double low = 1e-6, high = 5.0;
    // Short-dated or deep out-of-the-money marks can imply more than 500% vol;
    // widen the bracket until it covers the target instead of capping silently.
    while (high < 100.0 && price(call, spot, strike, rate, high, years) < target)
        high *= 2;
    if (price(call, spot, strike, rate, high, years) < target)
        return std::nullopt;
    for (int i = 0; i < 200; ++i) {
        const double middle = (low + high) / 2;
        if (price(call, spot, strike, rate, middle, years) < target)
            low = middle;
        else
            high = middle;
    }
    return (low + high) / 2;
}
} // namespace

Millis option_time(const string &text) {
    if (text.empty())
        throw std::invalid_argument("empty timestamp");
    const bool digits =
        std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    if (digits) {
        std::uint64_t stamp = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), stamp);
        if (error != std::errc{} || end != text.data() + text.size() || stamp == 0)
            throw std::invalid_argument("invalid millisecond timestamp: " + text);
        return static_cast<Millis>(stamp);
    }
    std::tm tm{};
    std::istringstream in(text);
    in >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
    if (in.fail())
        throw std::invalid_argument("invalid timestamp: " + text);
    string suffix;
    in >> suffix;
    int millis = 0;
    if (!suffix.empty() && suffix.front() == '.') {
        string digits;
        std::size_t index = 1;
        while (index < suffix.size() && std::isdigit(static_cast<unsigned char>(suffix[index])))
            digits += suffix[index++];
        if (digits.empty())
            throw std::invalid_argument("invalid timestamp: " + text);
        digits.resize(3, '0');
        millis = std::stoi(digits.substr(0, 3));
        suffix = suffix.substr(index);
    }
    if (!suffix.empty() && suffix != "Z")
        throw std::invalid_argument("timestamps must be UTC (end with Z): " + text);
    const std::time_t seconds = timegm(&tm);
    if (seconds <= 0)
        throw std::invalid_argument("invalid timestamp: " + text);
    return static_cast<Millis>(seconds) * 1000 + millis;
}

Json analyze_options(const std::vector<OptionQuote> &quotes, Millis as_of_ms, double rate,
                     const std::vector<OptionScenario> &scenarios) {
    if (as_of_ms <= 0 || !(rate >= 0 && rate < 1))
        throw std::invalid_argument("invalid options valuation time or rate");
    if (quotes.empty())
        throw std::invalid_argument("options needs at least one contract");
    struct Net {
        double delta = 0, gamma = 0, vega = 0, theta = 0;
        std::size_t contracts = 0, unpriced = 0;
    };
    std::map<string, Net> nets;
    // Implied vol smile: expiry -> strike -> (call iv, put iv).
    struct SmilePoint {
        std::optional<double> call_iv, put_iv, call_delta, put_delta;
    };
    std::map<Millis, std::map<double, SmilePoint>> smiles;
    std::map<Millis, double> smile_underlying;
    // Calls and puts quoted at the same strike imply a forward; disagreements
    // between strikes at one expiry expose put-call parity violations.
    struct ParityQuote {
        std::optional<double> call, put;
    };
    std::map<std::pair<Millis, double>, std::map<double, ParityQuote>> parity_quotes;
    std::vector<std::optional<double>> ivs(quotes.size());
    std::vector<double> times(quotes.size());
    Json rows = Json::array();
    for (std::size_t index = 0; index < quotes.size(); ++index) {
        const auto &quote = quotes[index];
        if (quote.type != "call" && quote.type != "put")
            throw std::invalid_argument("option type must be call or put");
        if (!(quote.underlying > 0) || !(quote.strike > 0) || !(quote.mark > 0))
            throw std::invalid_argument("option prices must be positive");
        if (!(quote.size > 0))
            throw std::invalid_argument("option size must be positive");
        if (quote.expiry_ms <= as_of_ms)
            throw std::invalid_argument("option expiry must be after the valuation time");
        const bool call = quote.type == "call";
        {
            auto &pair = parity_quotes[{quote.expiry_ms, quote.underlying}][quote.strike];
            auto &slot = call ? pair.call : pair.put;
            if (slot)
                throw std::invalid_argument("duplicate " + quote.type + " at one strike and expiry");
            slot = quote.mark;
        }
        const double years = static_cast<double>(quote.expiry_ms - as_of_ms) / year_ms;
        const double sqrt_t = std::sqrt(years);
        const auto iv = implied_vol(quote.mark, call, quote.underlying, quote.strike, rate, years);
        ivs[index] = iv;
        times[index] = years;
        const double intrinsic = call ? std::max(quote.underlying - quote.strike, 0.0)
                                      : std::max(quote.strike - quote.underlying, 0.0);
        const double breakeven = call ? quote.strike + quote.mark : quote.strike - quote.mark;
        Json row = {{"contract", quote.contract}, {"type", quote.type}, {"strike", number_text(quote.strike)},
                    {"expiry_ms", quote.expiry_ms}, {"mark", number_text(quote.mark)},
                    {"size", number_text(quote.size)},
                    {"intrinsic", number_text(intrinsic)},
                    {"time_value", number_text(quote.mark - intrinsic)},
                    {"breakeven", number_text(breakeven)},
                    {"time_to_expiry_years", number_text(years)},
                    {"implied_vol", iv ? Json(number_text(*iv)) : Json(nullptr)}};
        auto &net = nets[number_text(quote.underlying)];
        ++net.contracts;
        if (iv) {
            const double d1 = (std::log(quote.underlying / quote.strike) + (rate + 0.5 * *iv * *iv) * years) /
                              (*iv * sqrt_t);
            const double d2 = d1 - *iv * sqrt_t;
            const double discount = std::exp(-rate * years);
            const double delta = call ? normal_cdf(d1) : normal_cdf(d1) - 1;
            const double gamma = normal_pdf(d1) / (quote.underlying * *iv * sqrt_t);
            const double vega = quote.underlying * normal_pdf(d1) * sqrt_t / 100;
            const double theta = (-(quote.underlying * normal_pdf(d1) * *iv) / (2 * sqrt_t) -
                                  (call ? 1 : -1) * rate * quote.strike * discount * normal_cdf(call ? d2 : -d2)) /
                                 365;
            auto &strike_row = smiles[quote.expiry_ms][quote.strike];
            if (call) {
                strike_row.call_iv = *iv;
                strike_row.call_delta = delta;
            } else {
                strike_row.put_iv = *iv;
                strike_row.put_delta = delta;
            }
            if (!smile_underlying.contains(quote.expiry_ms))
                smile_underlying[quote.expiry_ms] = quote.underlying;
            net.delta += quote.size * delta;
            net.gamma += quote.size * gamma;
            net.vega += quote.size * vega;
            net.theta += quote.size * theta;
            row.update(Json{{"delta", number_text(delta)}, {"gamma", number_text(gamma)},
                            {"vega", number_text(vega)}, {"theta", number_text(theta)}});
        } else {
            ++net.unpriced;
            row.update(Json{{"delta", nullptr}, {"gamma", nullptr}, {"vega", nullptr}, {"theta", nullptr}});
        }
        rows.push_back(std::move(row));
    }
    Json net = Json::object();
    for (const auto &[underlying, group] : nets) {
        const bool priced = group.contracts > group.unpriced;
        net[underlying] = {{"contracts", group.contracts}, {"unpriced", group.unpriced},
                           {"delta", priced ? Json(number_text(group.delta)) : Json(nullptr)},
                           {"gamma", priced ? Json(number_text(group.gamma)) : Json(nullptr)},
                           {"vega", priced ? Json(number_text(group.vega)) : Json(nullptr)},
                           {"theta", priced ? Json(number_text(group.theta)) : Json(nullptr)}};
    }
    // Expiry payoff on a grid from zero to twice the underlying: the P&L if
    // every contract is held to expiry, its breakevens and grid extremes.
    const double payoff_underlying = quotes.front().underlying;
    Json points = Json::array();
    std::vector<double> profits;
    for (int step = 0; step <= 20; ++step) {
        const double spot = payoff_underlying * step / 10.0;
        double pnl = 0;
        for (const auto &quote : quotes) {
            const double intrinsic = quote.type == "call" ? std::max(spot - quote.strike, 0.0)
                                                          : std::max(quote.strike - spot, 0.0);
            pnl += quote.size * (intrinsic - quote.mark);
        }
        points.push_back(Json{{"spot", number_text(spot)}, {"pnl", number_text(pnl)}});
        profits.push_back(pnl);
    }
    Json breakevens = Json::array();
    for (std::size_t index = 1; index < profits.size(); ++index) {
        if ((profits[index - 1] < 0) == (profits[index] < 0))
            continue;
        const double left = payoff_underlying * (index - 1) / 10.0;
        const double right = payoff_underlying * index / 10.0;
        const double share = profits[index - 1] / (profits[index - 1] - profits[index]);
        breakevens.push_back(number_text(left + share * (right - left)));
    }
    Json payoff = {{"underlying", number_text(payoff_underlying)},
                   {"grid_step_bps", 1000},
                   {"max_profit", number_text(*std::max_element(profits.begin(), profits.end()))},
                   {"max_loss", number_text(*std::min_element(profits.begin(), profits.end()))},
                   {"breakevens", std::move(breakevens)},
                   {"points", std::move(points)}};
    Json surface = Json::array();
    for (const auto &[expiry, strikes] : smiles) {
        const double underlying = smile_underlying.at(expiry);
        double atm_strike = 0, best_distance = -1;
        for (const auto &[strike, strike_ivs] : strikes) {
            const double distance = std::abs(strike - underlying);
            if (best_distance < 0 || distance < best_distance) {
                best_distance = distance;
                atm_strike = strike;
            }
        }
        double atm_sum = 0;
        int atm_count = 0;
        double call_wing = 0, put_wing = 0, call_distance = -1, put_distance = -1;
        Json strike_rows = Json::array();
        for (const auto &[strike, point] : strikes) {
            strike_rows.push_back(Json{{"strike", number_text(strike)},
                                       {"call_iv", point.call_iv ? Json(number_text(*point.call_iv)) : Json(nullptr)},
                                       {"put_iv", point.put_iv ? Json(number_text(*point.put_iv)) : Json(nullptr)}});
            if (strike == atm_strike) {
                if (point.call_iv) {
                    atm_sum += *point.call_iv;
                    ++atm_count;
                }
                if (point.put_iv) {
                    atm_sum += *point.put_iv;
                    ++atm_count;
                }
            }
            if (point.call_delta) {
                const double distance = std::abs(*point.call_delta - 0.25);
                if (call_distance < 0 || distance < call_distance) {
                    call_distance = distance;
                    call_wing = strike;
                }
            }
            if (point.put_delta) {
                const double distance = std::abs(*point.put_delta + 0.25);
                if (put_distance < 0 || distance < put_distance) {
                    put_distance = distance;
                    put_wing = strike;
                }
            }
        }
        std::optional<double> call_iv, put_iv;
        if (call_distance >= 0)
            call_iv = strikes.at(call_wing).call_iv;
        if (put_distance >= 0)
            put_iv = strikes.at(put_wing).put_iv;
        surface.push_back(Json{{"expiry_ms", expiry},
                               {"underlying", number_text(underlying)},
                               {"atm_strike", number_text(atm_strike)},
                               {"atm_iv", atm_count ? Json(number_text(atm_sum / atm_count)) : Json(nullptr)},
                               {"call_25d", call_iv ? Json(Json{{"strike", number_text(call_wing)},
                                                               {"implied_vol", number_text(*call_iv)}})
                                                    : Json(nullptr)},
                               {"put_25d", put_iv ? Json(Json{{"strike", number_text(put_wing)},
                                                             {"implied_vol", number_text(*put_iv)}})
                                                  : Json(nullptr)},
                               {"skew_25d", call_iv && put_iv ? Json(number_text(*put_iv - *call_iv))
                                                             : Json(nullptr)},
                               {"strikes", std::move(strike_rows)}});
    }
    Json expiries = Json::array();
    for (const auto &[expiry, strikes] : smiles)
        expiries.push_back(expiry);
    Json parity = Json::array();
    for (const auto &[key, strikes] : parity_quotes) {
        const auto &[expiry, underlying] = key;
        const double growth = std::exp(rate * static_cast<double>(expiry - as_of_ms) / year_ms);
        struct PairRow {
            double strike, call, put, forward;
        };
        std::vector<PairRow> forwards;
        for (const auto &[strike, quote] : strikes) {
            if (!quote.call || !quote.put)
                continue;
            // C - P = e^(-rT) (F - K), so F = K + (C - P) e^(rT).
            forwards.push_back({strike, *quote.call, *quote.put,
                                strike + (*quote.call - *quote.put) * growth});
        }
        std::optional<double> mean_forward, dispersion;
        if (!forwards.empty()) {
            double sum = 0, low = forwards.front().forward, high = forwards.front().forward;
            for (const auto &row : forwards) {
                sum += row.forward;
                low = std::min(low, row.forward);
                high = std::max(high, row.forward);
            }
            mean_forward = sum / static_cast<double>(forwards.size());
            if (forwards.size() > 1 && *mean_forward > 0)
                dispersion = (high - low) / *mean_forward * 10000.0;
        }
        Json pairs = Json::array();
        for (const auto &row : forwards) {
            const bool deviation = mean_forward && *mean_forward > 0;
            pairs.push_back(Json{{"strike", number_text(row.strike)},
                                 {"call_mark", number_text(row.call)},
                                 {"put_mark", number_text(row.put)},
                                 {"implied_forward", number_text(row.forward)},
                                 {"deviation_bps",
                                  deviation ? Json(number_text((row.forward - *mean_forward) /
                                                               *mean_forward * 10000.0))
                                            : Json(nullptr)}});
        }
        parity.push_back(Json{{"expiry_ms", expiry},
                              {"underlying", number_text(underlying)},
                              {"implied_forward", mean_forward ? Json(number_text(*mean_forward)) : Json(nullptr)},
                              {"dispersion_bps", dispersion ? Json(number_text(*dispersion)) : Json(nullptr)},
                              {"pairs", std::move(pairs)}});
    }
    Json report = {{"schema_version", 1},
                   {"as_of_ms", as_of_ms},
                   {"rate", number_text(rate)},
                   {"expiries", std::move(expiries)},
                   {"contracts", std::move(rows)},
                   {"net", std::move(net)},
                   {"surface", std::move(surface)},
                   {"parity", std::move(parity)},
                   {"payoff", std::move(payoff)}};
    if (!scenarios.empty()) {
        Json results = Json::array();
        for (const auto &scenario : scenarios) {
            if (scenario.spot_bps <= -10000 || scenario.vol_bps <= -10000 || scenario.days < 0)
                throw std::invalid_argument("invalid option scenario");
            const double spot_factor = 1 + scenario.spot_bps / 10000.0;
            const double vol_factor = 1 + scenario.vol_bps / 10000.0;
            const double roll = scenario.days / 365.0;
            double pnl_total = 0;
            std::size_t unpriced = 0;
            Json contracts = Json::array();
            for (std::size_t index = 0; index < quotes.size(); ++index) {
                const auto &quote = quotes[index];
                const bool call = quote.type == "call";
                const double spot = quote.underlying * spot_factor;
                const double years = times[index] - roll;
                if (!ivs[index]) {
                    ++unpriced;
                    contracts.push_back({{"contract", quote.contract}, {"price", nullptr}, {"pnl", nullptr}});
                    continue;
                }
                const double vol = *ivs[index] * vol_factor;
                double repriced = 0;
                if (years <= 0)
                    repriced = call ? std::max(spot - quote.strike, 0.0) : std::max(quote.strike - spot, 0.0);
                else
                    repriced = price(call, spot, quote.strike, rate, vol, years);
                const double pnl = quote.size * (repriced - quote.mark);
                pnl_total += pnl;
                contracts.push_back({{"contract", quote.contract}, {"price", number_text(repriced)},
                                     {"pnl", number_text(pnl)}});
            }
            results.push_back({{"spot_bps", scenario.spot_bps}, {"vol_bps", scenario.vol_bps},
                               {"days", scenario.days}, {"pnl", number_text(pnl_total)},
                               {"unpriced", unpriced}, {"contracts", std::move(contracts)}});
        }
        report["scenarios"] = std::move(results);
    }
    return report;
}

Json hedge_delta(const std::vector<OptionQuote> &quotes, Millis as_of_ms, double rate,
                 double position_delta) {
    if (quotes.empty())
        throw std::invalid_argument("hedging needs at least one option");
    if (as_of_ms <= 0 || !(rate >= 0 && rate < 1))
        throw std::invalid_argument("invalid options valuation time or rate");
    const double underlying = quotes.front().underlying;
    double option_delta = 0;
    std::size_t unpriced = 0;
    for (const auto &quote : quotes) {
        if (quote.type != "call" && quote.type != "put")
            throw std::invalid_argument("option type must be call or put");
        if (!(quote.underlying > 0) || !(quote.strike > 0) || !(quote.mark > 0) || !(quote.size > 0))
            throw std::invalid_argument("option prices and size must be positive");
        if (quote.expiry_ms <= as_of_ms)
            throw std::invalid_argument("option expiry must be after the valuation time");
        if (quote.underlying != underlying)
            throw std::invalid_argument("hedging needs one underlying per chain");
        const bool call = quote.type == "call";
        const double years = static_cast<double>(quote.expiry_ms - as_of_ms) / year_ms;
        const auto iv = implied_vol(quote.mark, call, quote.underlying, quote.strike, rate, years);
        if (!iv) {
            ++unpriced;
            continue;
        }
        const double d1 = (std::log(quote.underlying / quote.strike) + (rate + 0.5 * *iv * *iv) * years) /
                          (*iv * std::sqrt(years));
        const double delta = call ? normal_cdf(d1) : normal_cdf(d1) - 1;
        option_delta += quote.size * delta;
    }
    const double net = option_delta + position_delta;
    Json hedge = nullptr;
    if (net > 0)
        hedge = {{"side", "sell"}, {"size", number_text(net)}};
    else if (net < 0)
        hedge = {{"side", "buy"}, {"size", number_text(-net)}};
    return {{"schema_version", 1},
            {"underlying", number_text(underlying)},
            {"option_delta", number_text(option_delta)},
            {"position_delta", number_text(position_delta)},
            {"net_delta", number_text(net)},
            {"unpriced", unpriced},
            {"hedge", std::move(hedge)}};
}

} // namespace arb
