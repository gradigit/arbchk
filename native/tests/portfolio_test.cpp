#include "arb/portfolio.hpp"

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

void test_portfolio() {
    const Json positions = Json::array(
        {Json{{"venue", "bybit"}, {"symbol", "BTCUSDT"}, {"side", "long"}, {"size", "2"}, {"entry", "100"},
              {"mark", "110"}, {"leverage", "10"}, {"maintenance_margin_bps", "50"}},
         Json{{"venue", "okx"}, {"symbol", "ETHUSDT"}, {"side", "short"}, {"size", "1"}, {"entry", "50"},
              {"mark", "45"}, {"leverage", "5"}, {"maintenance_margin_bps", "100"}}});
    const auto without_equity = assess_portfolio(positions, std::nullopt);
    const auto &portfolio = without_equity.at("portfolio");
    require(portfolio.at("gross_notional") == "265" && portfolio.at("net_exposure") == "175",
            "notional aggregation changed");
    require(portfolio.at("net_base").at("BTCUSDT") == "2" && portfolio.at("net_base").at("ETHUSDT") == "-1",
            "base delta aggregation changed");
    require(portfolio.at("unrealized_pnl") == "25" && portfolio.at("initial_margin") == "30" &&
                portfolio.at("maintenance_margin") == "1.55",
            "margin aggregation changed");
    require(!portfolio.contains("margin_ratio"), "a ratio was reported without equity");
    const auto &long_row = without_equity.at("positions").at(0);
    require(long_row.at("notional") == "220" && long_row.at("unrealized_pnl") == "20" &&
                long_row.at("initial_margin") == "20" && long_row.at("maintenance_margin") == "1.1" &&
                long_row.at("liquidation_price") == "90.5",
            "long position math changed");
    require(close(long_row.at("liquidation_distance_bps"), 1772.7272727272727, 1e-6),
            "long liquidation distance changed");
    const auto &short_row = without_equity.at("positions").at(1);
    require(short_row.at("liquidation_price") == "59.5", "short liquidation price changed");
    require(close(short_row.at("liquidation_distance_bps"), 3222.222222222222, 1e-6),
            "short liquidation distance changed");

    const auto with_equity = assess_portfolio(positions, mpq_class(100));
    const auto &funded = with_equity.at("portfolio");
    require(funded.at("margin_balance") == "125" && funded.at("available_margin") == "95" &&
                funded.at("maintenance_buffer") == "123.45",
            "cross-margin balances changed");
    require(funded.at("margin_ratio") == "0.0124" && funded.at("liquidatable") == false,
            "cross-margin ratio changed");
    require(close(funded.at("liquidation_shock_bps"), -24690000.0 / 3469, 1e-6),
            "liquidation shock changed");
    require(!without_equity.contains("stress"), "a stress section was reported unasked");

    const auto stressed = assess_portfolio(positions, mpq_class(100), {-1000, 1000});
    const auto &down = stressed.at("stress").at(0);
    require(down.at("shock_bps") == -1000 && down.at("unrealized_pnl") == "7.5" &&
                down.at("maintenance_margin") == "1.395" && down.at("margin_balance") == "107.5",
            "downside stress changed");
    require(close(down.at("margin_ratio"), 1.395 / 107.5, 1e-9), "stress ratio changed");
    const auto &up = stressed.at("stress").at(1);
    require(up.at("shock_bps") == 1000 && up.at("unrealized_pnl") == "42.5" &&
                up.at("margin_balance") == "142.5",
            "upside stress changed");

    // Funding accrues on the marked notional: longs pay, shorts receive.
    require(without_equity.at("positions").at(0).at("funding_quote_per_day").is_null(),
            "a position without funding reported one");
    const Json funded_positions = Json::array(
        {Json{{"venue", "bybit"}, {"symbol", "BTCUSDT"}, {"side", "long"}, {"size", "2"}, {"entry", "100"},
              {"mark", "110"}, {"leverage", "10"}, {"maintenance_margin_bps", "50"}, {"funding_bps", "1"},
              {"interval_minutes", "480"}},
         Json{{"venue", "okx"}, {"symbol", "ETHUSDT"}, {"side", "short"}, {"size", "1"}, {"entry", "50"},
              {"mark", "45"}, {"leverage", "5"}, {"maintenance_margin_bps", "100"}, {"funding_bps", "1"},
              {"interval_minutes", "480"}}});
    const auto funded_book = assess_portfolio(funded_positions, std::nullopt);
    require(funded_book.at("portfolio").at("funding_quote_per_interval") == "0.0175" &&
                funded_book.at("portfolio").at("funding_quote_per_day") == "0.0525",
            "portfolio funding changed");
    require(funded_book.at("positions").at(0).at("funding_quote_per_day") == "0.066" &&
                funded_book.at("positions").at(1).at("funding_quote_per_day") == "-0.0135",
            "position funding changed");
    bool interval_rejected = false;
    try {
        (void)assess_portfolio(Json::array({Json{{"side", "long"}, {"size", "1"}, {"mark", "10"}, {"leverage", "10"},
                                                 {"funding_bps", "1"}, {"interval_minutes", "0"}}}),
                               std::nullopt);
    } catch (const std::invalid_argument &) {
        interval_rejected = true;
    }
    require(interval_rejected, "a zero funding interval was accepted");

    // Per-venue margin accounts: each exchange account has its own equity.
    const std::map<string, mpq_class> venue_equity{{"bybit", 10}, {"okx", 5}, {"kraken", 1}};
    const auto accounts = assess_portfolio(positions, std::nullopt, {}, venue_equity).at("margin_accounts");
    require(accounts.size() == 3, "venue account count changed");
    const auto &bybit = accounts.at(0);
    require(bybit.at("venue") == "bybit" && bybit.at("positions") == 1 &&
                bybit.at("margin_balance") == "30" && bybit.at("available_margin") == "10" &&
                bybit.at("liquidatable") == false,
            "bybit account changed");
    require(accounts.at(1).at("venue") == "kraken" && accounts.at(1).at("positions") == 0 &&
                accounts.at(1).at("liquidatable") == false,
            "an empty account was liquidatable");
    require(accounts.at(2).at("venue") == "okx" && accounts.at(2).at("margin_ratio") == "0.045",
            "okx account changed");
    require(close(bybit.at("liquidation_shock_bps"), -2890000.0 / 2189, 1e-6), "bybit shock changed");
    require(close(accounts.at(2).at("liquidation_shock_bps"), 1910000.0 / 909, 1e-6), "okx shock changed");
    require(accounts.at(1).at("liquidation_shock_bps").is_null(), "an empty account had a liquidation shock");
    require(!bybit.contains("stress"), "an account carried stress unasked");
    // Each account is stressed on its own equity.
    const auto stressed_accounts =
        assess_portfolio(positions, std::nullopt, {-1000}, venue_equity).at("margin_accounts");
    require(stressed_accounts.at(0).at("stress").at(0).at("shock_bps") == -1000 &&
                stressed_accounts.at(0).at("stress").at(0).at("margin_balance") == "8" &&
                stressed_accounts.at(0).at("stress").at(0).at("margin_ratio") == "0.12375",
            "bybit stressed account changed");
    require(stressed_accounts.at(2).at("stress").at(0).at("margin_balance") == "14.5",
            "okx stressed account changed");

    // Every venue holding a position must be funded.
    bool unfunded_rejected = false;
    try {
        (void)assess_portfolio(positions, std::nullopt, {}, {{"bybit", 10}});
    } catch (const std::invalid_argument &) {
        unfunded_rejected = true;
    }
    require(unfunded_rejected, "an unfunded venue was accepted");

    const Json underwater = Json::array({Json{{"side", "long"}, {"size", "1"}, {"entry", "100"},
                                              {"mark", "10"}, {"leverage", "10"},
                                              {"maintenance_margin_bps", "100"}}});
    const auto liquidated = assess_portfolio(underwater, mpq_class(0)).at("portfolio");
    require(liquidated.at("margin_ratio").is_null() && liquidated.at("liquidatable") == true,
            "an underwater book was not liquidatable");

    for (const auto &bad : {Json{{"side", "flat"}, {"size", "1"}, {"mark", "10"}, {"leverage", "10"}},
                            Json{{"side", "long"}, {"size", "0"}, {"mark", "10"}, {"leverage", "10"}},
                            Json{{"side", "long"}, {"size", "1"}, {"mark", "10"}, {"leverage", "10"},
                                 {"maintenance_margin_bps", "1000"}}}) {
        bool rejected = false;
        try {
            (void)assess_portfolio(Json::array({bad}), std::nullopt);
        } catch (const std::invalid_argument &) {
            rejected = true;
        }
        require(rejected, "invalid position was accepted");
    }
}
