#include "arb/options.hpp"

#include <cmath>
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

Json analyze_options(const std::vector<OptionQuote> &quotes, Millis as_of_ms, double rate) {
    if (as_of_ms <= 0 || !(rate >= 0 && rate < 1))
        throw std::invalid_argument("invalid options valuation time or rate");
    struct Net {
        double delta = 0, gamma = 0, vega = 0, theta = 0;
        std::size_t contracts = 0, unpriced = 0;
    };
    std::map<string, Net> nets;
    Json rows = Json::array();
    for (const auto &quote : quotes) {
        if (quote.type != "call" && quote.type != "put")
            throw std::invalid_argument("option type must be call or put");
        if (!(quote.underlying > 0) || !(quote.strike > 0) || !(quote.mark > 0))
            throw std::invalid_argument("option prices must be positive");
        if (!(quote.size > 0))
            throw std::invalid_argument("option size must be positive");
        if (quote.expiry_ms <= as_of_ms)
            throw std::invalid_argument("option expiry must be after the valuation time");
        const bool call = quote.type == "call";
        const double years = static_cast<double>(quote.expiry_ms - as_of_ms) / year_ms;
        const double sqrt_t = std::sqrt(years);
        const auto iv = implied_vol(quote.mark, call, quote.underlying, quote.strike, rate, years);
        Json row = {{"contract", quote.contract}, {"type", quote.type}, {"strike", number_text(quote.strike)},
                    {"expiry_ms", quote.expiry_ms}, {"mark", number_text(quote.mark)},
                    {"size", number_text(quote.size)},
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
    return {{"schema_version", 1}, {"as_of_ms", as_of_ms}, {"rate", number_text(rate)},
            {"contracts", std::move(rows)}, {"net", std::move(net)}};
}

} // namespace arb
