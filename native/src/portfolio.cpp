#include "arb/portfolio.hpp"

#include <set>

namespace arb {
namespace {
mpq_class positive(const Json &entry, const char *key) {
    if (!entry.contains(key))
        throw std::invalid_argument(string("position needs ") + key);
    const mpq_class value = parse_decimal(scalar(entry.at(key)));
    if (value <= 0)
        throw std::invalid_argument(string("position ") + key + " must be positive");
    return value;
}

struct Position {
    bool long_side{};
    Json venue, symbol;
    string venue_id;
    string side;
    mpq_class size, entry, mark, leverage, maintenance_fraction;
    // Optional funding: a rate per interval charged to longs (paid to shorts
    // when positive).
    std::optional<mpq_class> funding_fraction;
    mpq_class interval_minutes = 480;
};

std::vector<Position> parse_positions(const Json &input) {
    const Json document =
        input.is_object() && input.contains("positions") ? input.at("positions") : input;
    if (!document.is_array() || document.empty())
        throw std::invalid_argument("positions must be a nonempty JSON array");
    const mpq_class one = 1, bps = 10000;
    std::vector<Position> positions;
    for (const auto &entry : document) {
        if (!entry.is_object() || !entry.contains("side") ||
            (entry.at("side") != "long" && entry.at("side") != "short"))
            throw std::invalid_argument("position side must be long or short");
        Position position;
        position.long_side = entry.at("side") == "long";
        position.side = entry.at("side").get<string>();
        position.venue = entry.value("venue", Json(nullptr));
        if (position.venue.is_string())
            position.venue_id = position.venue.get<string>();
        position.symbol = entry.value("symbol", Json(nullptr));
        position.size = positive(entry, "size");
        position.mark = positive(entry, "mark");
        position.entry = entry.contains("entry") ? positive(entry, "entry") : position.mark;
        position.leverage = positive(entry, "leverage");
        if (entry.contains("maintenance_margin_bps")) {
            position.maintenance_fraction =
                parse_decimal(scalar(entry.at("maintenance_margin_bps"))) / bps;
            if (position.maintenance_fraction < 0 || position.maintenance_fraction >= one / position.leverage)
                throw std::invalid_argument("invalid maintenance margin");
        }
        if (entry.contains("funding_bps") && !entry.at("funding_bps").is_null())
            position.funding_fraction = parse_decimal(scalar(entry.at("funding_bps"))) / bps;
        if (entry.contains("interval_minutes")) {
            const mpq_class minutes = parse_decimal(scalar(entry.at("interval_minutes")));
            if (minutes <= 0)
                throw std::invalid_argument("funding interval must be positive");
            position.interval_minutes = minutes;
        }
        positions.push_back(std::move(position));
    }
    return positions;
}

struct Aggregate {
    mpq_class gross_notional = 0, net_exposure = 0, unrealized = 0, initial_margin = 0,
               maintenance_margin = 0, funding_interval = 0, funding_day = 0;
    bool has_funding = false;
    std::map<string, mpq_class> net_base;
    Json rows = Json::array();
};

Aggregate aggregate(const std::vector<Position> &positions, int shock_bps) {
    const mpq_class one = 1, bps = 10000;
    const mpq_class factor = one + mpq_class(shock_bps) / bps;
    Aggregate total;
    for (const auto &position : positions) {
        const mpq_class mark = position.mark * factor;
        const mpq_class notional = position.size * mark;
        mpq_class pnl;
        if (position.long_side)
            pnl = position.size * (mark - position.entry);
        else
            pnl = position.size * (position.entry - mark);
        const mpq_class initial = position.size * position.entry / position.leverage;
        const mpq_class maintenance = notional * position.maintenance_fraction;
        total.gross_notional += notional;
        const string unit = position.symbol.is_string() ? position.symbol.get<string>() : string{};
        if (position.long_side) {
            total.net_exposure += notional;
            total.net_base[unit] += position.size;
        } else {
            total.net_exposure -= notional;
            total.net_base[unit] -= position.size;
        }
        total.unrealized += pnl;
        total.initial_margin += initial;
        total.maintenance_margin += maintenance;
        mpq_class funding_quote = 0;
        if (position.funding_fraction) {
            funding_quote = notional * *position.funding_fraction;
            if (!position.long_side)
                funding_quote = -funding_quote; // shorts receive what longs pay
            total.has_funding = true;
            total.funding_interval += funding_quote;
            total.funding_day += funding_quote * 1440 / position.interval_minutes;
        }
        if (shock_bps != 0)
            continue;
        mpq_class liquidation;
        if (position.long_side)
            liquidation = position.entry * (one - one / position.leverage + position.maintenance_fraction);
        else
            liquidation = position.entry * (one + one / position.leverage - position.maintenance_fraction);
        mpq_class gap;
        if (position.long_side)
            gap = mark - liquidation;
        else
            gap = liquidation - mark;
        const mpq_class distance = gap / mark * bps;
        total.rows.push_back(Json{{"venue", position.venue},
                                  {"symbol", position.symbol},
                                  {"side", position.side},
                                  {"size", decimal_text(position.size)},
                                  {"entry", decimal_text(position.entry)},
                                  {"mark", decimal_text(mark)},
                                  {"leverage", decimal_text(position.leverage)},
                                  {"notional", decimal_text(notional)},
                                  {"unrealized_pnl", decimal_text(pnl)},
                                  {"initial_margin", decimal_text(initial)},
                                  {"maintenance_margin", decimal_text(maintenance)},
                                  {"liquidation_price", decimal_text(liquidation)},
                                  {"liquidation_distance_bps", decimal_text(distance)},
                                  {"funding_quote_per_interval",
                                   position.funding_fraction ? Json(decimal_text(funding_quote)) : Json(nullptr)},
                                  {"funding_quote_per_day",
                                   position.funding_fraction
                                       ? Json(decimal_text(funding_quote * 1440 / position.interval_minutes))
                                       : Json(nullptr)}});
    }
    return total;
}

void add_margin(Json &report, const Aggregate &aggregate, const std::optional<mpq_class> &equity) {
    report["gross_notional"] = decimal_text(aggregate.gross_notional);
    report["net_exposure"] = decimal_text(aggregate.net_exposure);
    Json base = Json::object();
    for (const auto &[unit, amount] : aggregate.net_base)
        base[unit] = decimal_text(amount);
    report["net_base"] = std::move(base);
    report["unrealized_pnl"] = decimal_text(aggregate.unrealized);
    report["initial_margin"] = decimal_text(aggregate.initial_margin);
    report["maintenance_margin"] = decimal_text(aggregate.maintenance_margin);
    if (aggregate.has_funding) {
        report["funding_quote_per_interval"] = decimal_text(aggregate.funding_interval);
        report["funding_quote_per_day"] = decimal_text(aggregate.funding_day);
    }
    if (!equity)
        return;
    const mpq_class margin_balance = *equity + aggregate.unrealized;
    report["equity"] = decimal_text(*equity);
    report["margin_balance"] = decimal_text(margin_balance);
    report["available_margin"] = decimal_text(margin_balance - aggregate.initial_margin);
    report["maintenance_buffer"] = decimal_text(margin_balance - aggregate.maintenance_margin);
    report["liquidatable"] =
        margin_balance < 0 || (aggregate.maintenance_margin > 0 && margin_balance <= aggregate.maintenance_margin);
    if (margin_balance > 0)
        report["margin_ratio"] = decimal_text(aggregate.maintenance_margin / margin_balance);
    else
        report["margin_ratio"] = nullptr;
    // Solve for the uniform mark shock f where margin balance meets maintenance:
    // equity + U0 + f*D = M0*(1+f), so f = (M0 - equity - U0) / (D - M0).
    const mpq_class denominator = aggregate.net_exposure - aggregate.maintenance_margin;
    if (denominator != 0)
        report["liquidation_shock_bps"] = decimal_text(
            (aggregate.maintenance_margin - *equity - aggregate.unrealized) / denominator * 10000);
    else
        report["liquidation_shock_bps"] = nullptr;
}
} // namespace

Json assess_portfolio(const Json &positions, const std::optional<mpq_class> &equity,
                      const std::vector<int> &stress,
                      const std::map<string, mpq_class> &venue_equity) {
    if (equity && *equity < 0)
        throw std::invalid_argument("equity must be nonnegative");
    const auto parsed = parse_positions(positions);
    const Aggregate base = aggregate(parsed, 0);
    Json report = {{"schema_version", 1}, {"positions", base.rows}, {"portfolio", Json::object()}};
    add_margin(report["portfolio"], base, equity);
    if (!stress.empty()) {
        Json scenarios = Json::array();
        for (const int shock : stress) {
            Json scenario = {{"shock_bps", shock}};
            add_margin(scenario, aggregate(parsed, shock), equity);
            scenarios.push_back(std::move(scenario));
        }
        report["stress"] = std::move(scenarios);
    }
    if (!venue_equity.empty()) {
        std::map<string, std::vector<Position>> by_venue;
        for (const auto &position : parsed)
            by_venue[position.venue_id].push_back(position);
        std::set<string> names;
        for (const auto &[venue, group] : by_venue)
            names.insert(venue);
        for (const auto &[venue, value] : venue_equity)
            names.insert(venue);
        Json accounts = Json::array();
        for (const auto &venue : names) {
            const auto held = by_venue.find(venue);
            const auto funded = venue_equity.find(venue);
            if (held != by_venue.end() && funded == venue_equity.end())
                throw std::invalid_argument("missing venue equity for " +
                                            (venue.empty() ? string("(no venue)") : venue));
            Json row = {{"venue", venue.empty() ? Json(nullptr) : Json(venue)},
                        {"positions", held == by_venue.end() ? 0 : held->second.size()}};
            const std::optional<mpq_class> account_equity(funded->second);
            add_margin(row, held == by_venue.end() ? Aggregate{} : aggregate(held->second, 0),
                       account_equity);
            if (!stress.empty()) {
                Json scenarios = Json::array();
                for (const int shock : stress) {
                    Json scenario = {{"shock_bps", shock}};
                    add_margin(scenario,
                               held == by_venue.end() ? Aggregate{} : aggregate(held->second, shock),
                               account_equity);
                    scenarios.push_back(std::move(scenario));
                }
                row["stress"] = std::move(scenarios);
            }
            accounts.push_back(std::move(row));
        }
        report["margin_accounts"] = std::move(accounts);
    }
    return report;
}

} // namespace arb
