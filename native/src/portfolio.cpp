#include "arb/portfolio.hpp"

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
} // namespace

Json assess_portfolio(const Json &positions, const std::optional<mpq_class> &equity) {
    const Json document = positions.is_object() && positions.contains("positions") ? positions.at("positions")
                                                                                   : positions;
    if (!document.is_array() || document.empty())
        throw std::invalid_argument("positions must be a nonempty JSON array");
    if (equity && *equity < 0)
        throw std::invalid_argument("equity must be nonnegative");
    const mpq_class one = 1;
    const mpq_class bps = 10000;
    mpq_class gross_notional = 0, net_exposure = 0, unrealized = 0, initial_margin = 0, maintenance_margin = 0;
    Json rows = Json::array();
    for (const auto &entry : document) {
        if (!entry.is_object() || !entry.contains("side") ||
            (entry.at("side") != "long" && entry.at("side") != "short"))
            throw std::invalid_argument("position side must be long or short");
        const bool long_side = entry.at("side") == "long";
        const mpq_class size = positive(entry, "size");
        const mpq_class mark = positive(entry, "mark");
        const mpq_class entry_price = entry.contains("entry") ? positive(entry, "entry") : mark;
        const mpq_class leverage = positive(entry, "leverage");
        mpq_class maintenance_fraction = 0;
        if (entry.contains("maintenance_margin_bps")) {
            maintenance_fraction = parse_decimal(scalar(entry.at("maintenance_margin_bps"))) / bps;
            if (maintenance_fraction < 0 || maintenance_fraction >= one / leverage)
                throw std::invalid_argument("invalid maintenance margin");
        }
        const mpq_class notional = size * mark;
        mpq_class pnl;
        if (long_side)
            pnl = size * (mark - entry_price);
        else
            pnl = size * (entry_price - mark);
        const mpq_class initial = size * entry_price / leverage;
        const mpq_class maintenance = notional * maintenance_fraction;
        mpq_class liquidation;
        if (long_side)
            liquidation = entry_price * (one - one / leverage + maintenance_fraction);
        else
            liquidation = entry_price * (one + one / leverage - maintenance_fraction);
        mpq_class gap;
        if (long_side)
            gap = mark - liquidation;
        else
            gap = liquidation - mark;
        const mpq_class distance = gap / mark * bps;
        Json row = {{"venue", entry.value("venue", Json(nullptr))},
                    {"symbol", entry.value("symbol", Json(nullptr))},
                    {"side", entry.at("side")},
                    {"size", decimal_text(size)},
                    {"entry", decimal_text(entry_price)},
                    {"mark", decimal_text(mark)},
                    {"leverage", decimal_text(leverage)},
                    {"notional", decimal_text(notional)},
                    {"unrealized_pnl", decimal_text(pnl)},
                    {"initial_margin", decimal_text(initial)},
                    {"maintenance_margin", decimal_text(maintenance)},
                    {"liquidation_price", decimal_text(liquidation)},
                    {"liquidation_distance_bps", decimal_text(distance)}};
        rows.push_back(std::move(row));
        gross_notional += notional;
        if (long_side)
            net_exposure += notional;
        else
            net_exposure -= notional;
        unrealized += pnl;
        initial_margin += initial;
        maintenance_margin += maintenance;
    }
    Json portfolio = {{"gross_notional", decimal_text(gross_notional)},
                      {"net_exposure", decimal_text(net_exposure)},
                      {"unrealized_pnl", decimal_text(unrealized)},
                      {"initial_margin", decimal_text(initial_margin)},
                      {"maintenance_margin", decimal_text(maintenance_margin)}};
    if (equity) {
        const mpq_class margin_balance = *equity + unrealized;
        portfolio["equity"] = decimal_text(*equity);
        portfolio["margin_balance"] = decimal_text(margin_balance);
        portfolio["available_margin"] = decimal_text(margin_balance - initial_margin);
        portfolio["maintenance_buffer"] = decimal_text(margin_balance - maintenance_margin);
        portfolio["liquidatable"] = margin_balance <= maintenance_margin;
        if (margin_balance > 0)
            portfolio["margin_ratio"] = decimal_text(maintenance_margin / margin_balance);
        else
            portfolio["margin_ratio"] = nullptr;
    }
    return {{"schema_version", 1}, {"positions", std::move(rows)}, {"portfolio", std::move(portfolio)}};
}

} // namespace arb
