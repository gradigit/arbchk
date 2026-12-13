#include "arb/pnl.hpp"

#include "arb/pricing.hpp"

#include <algorithm>
#include <cmath>
#include <random>
#include <stdexcept>

namespace {
using namespace arb;
void require(bool condition, const char *reason) {
    if (!condition)
        throw std::runtime_error(reason);
}
Json fill(const char *side, const char *amount, const char *price, const char *fee = nullptr) {
    Json value = {{"asset", "BTC"}, {"quote", "USDT"}, {"side", side}, {"amount", amount}, {"price", price}};
    if (fee)
        value["fee"] = fee;
    return value;
}
} // namespace

void test_pnl() {
    const Json ledger = Json::array(
        {fill("buy", "2", "100", "0.1"), fill("buy", "1", "110", "0.05"), fill("sell", "2", "120", "0.2")});
    const auto fifo = pnl_ledger(ledger, "fifo").at("ledger").at(0);
    require(fifo.at("realized_pnl") == "40" && fifo.at("fees") == "0.35" && fifo.at("net_pnl") == "39.65",
            "fifo realized pnl changed");
    require(fifo.at("open_amount") == "1" && fifo.at("open_cost") == "110" && fifo.at("average_entry") == "110",
            "fifo open lot changed");
    require(fifo.at("closed") == "2" && fifo.at("fills") == 3, "fifo counters changed");

    // A short opened by a sell and covered by a buy.
    const auto short_cover = pnl_ledger(Json::array({fill("sell", "1", "50"), fill("buy", "1", "40")}), "fifo")
                                 .at("ledger").at(0);
    require(short_cover.at("realized_pnl") == "10" && short_cover.at("open_amount") == "0" &&
                short_cover.at("average_entry").is_null(),
            "short cover changed");

    // A sell larger than the long book flips into a short at the sell price.
    const auto flip = pnl_ledger(Json::array({fill("buy", "1", "100"), fill("sell", "2", "110")}), "fifo")
                          .at("ledger").at(0);
    require(flip.at("realized_pnl") == "10" && flip.at("open_amount") == "-1" && flip.at("open_cost") == "-110",
            "fifo flip changed");

    // Average cost blends the two buys to 150 before the sale realizes 30.
    const auto average =
        pnl_ledger(Json::array({fill("buy", "2", "100"), fill("buy", "2", "200"), fill("sell", "1", "180")}),
                   "average").at("ledger").at(0);
    require(average.at("realized_pnl") == "30" && average.at("open_amount") == "3" &&
                average.at("average_entry") == "150" && average.at("open_cost") == "450",
            "average cost changed");

    // A fee paid in the traded asset is valued at the fill price.
    const auto base_fee = pnl_ledger(Json::array({Json{{"asset", "BTC"}, {"quote", "USDT"}, {"side", "buy"},
                                                      {"amount", "1"}, {"price", "100"},
                                                      {"fee", "0.01"}, {"fee_asset", "BTC"}}}),
                                    "fifo").at("ledger").at(0);
    require(base_fee.at("fees") == "1" && base_fee.at("net_pnl") == "-1", "base-asset fee changed");
    bool fee_asset_rejected = false;
    try {
        (void)pnl_ledger(Json::array({Json{{"asset", "BTC"}, {"quote", "USDT"}, {"side", "buy"},
                                           {"amount", "1"}, {"price", "100"},
                                           {"fee", "0.01"}, {"fee_asset", "BNB"}}}), "fifo");
    } catch (const std::invalid_argument &) {
        fee_asset_rejected = true;
    }
    require(fee_asset_rejected, "a third-asset fee was accepted");

    // Funding payments adjust net P&L without touching inventory.
    const auto funded =
        pnl_ledger(Json::array({fill("buy", "1", "100"),
                                Json{{"asset", "BTC"}, {"quote", "USDT"}, {"kind", "funding"}, {"amount", "-2"}},
                                fill("sell", "1", "120")}),
                   "fifo").at("ledger").at(0);
    require(funded.at("realized_pnl") == "20" && funded.at("funding") == "-2" &&
                funded.at("net_pnl") == "18" && funded.at("open_amount") == "0",
            "funding payment changed");
    // Realized P&L peaked at 20, gave back 20 on the short cover, so the
    // max drawdown is 20 even though the final realized P&L is zero.
    const auto drawdown = pnl_ledger(Json::array({fill("buy", "1", "100"), fill("sell", "1", "120"),
                                                 fill("sell", "1", "110"), fill("buy", "1", "130")}),
                                    "fifo").at("ledger").at(0);
    require(drawdown.at("realized_pnl") == "0" && drawdown.at("max_drawdown") == "20",
            "realized drawdown changed");

    // --by-venue keeps each account's ledger separate instead of realizing the
    // cross-venue round trip.
    const Json round_trip = Json::array(
        {Json{{"asset", "BTC"}, {"quote", "USDT"}, {"venue", "a"}, {"side", "buy"}, {"amount", "1"}, {"price", "100"}},
         Json{{"asset", "BTC"}, {"quote", "USDT"}, {"venue", "b"}, {"side", "sell"}, {"amount", "1"}, {"price", "120"}}});
    const auto consolidated = pnl_ledger(round_trip, "fifo").at("ledger");
    require(consolidated.size() == 1 && consolidated.at(0).at("realized_pnl") == "20",
            "consolidated round trip changed");
    const auto per_venue = pnl_ledger(round_trip, "fifo", true).at("ledger");
    require(per_venue.size() == 2, "venue groups were merged");
    require(per_venue.at(0).at("venue") == "a" && per_venue.at(0).at("open_amount") == "1" &&
                per_venue.at(0).at("realized_pnl") == "0",
            "venue a ledger changed");
    require(per_venue.at(1).at("venue") == "b" && per_venue.at(1).at("open_amount") == "-1" &&
                per_venue.at(1).at("realized_pnl") == "0",
            "venue b ledger changed");

    // Detail records every matched lot against the fill that closed it.
    const auto detailed =
        pnl_ledger(Json::array({fill("buy", "1", "100"), fill("buy", "1", "110"), fill("sell", "1.5", "120")}),
                   "fifo", false, true).at("ledger").at(0);
    require(detailed.at("matches").size() == 2 && detailed.at("matches").at(0).at("fill") == 3 &&
                detailed.at("matches").at(0).at("lot_price") == "100" &&
                detailed.at("matches").at(0).at("amount") == "1" &&
                detailed.at("matches").at(0).at("realized") == "20" &&
                detailed.at("matches").at(1).at("amount") == "0.5" &&
                detailed.at("matches").at(1).at("realized") == "5",
            "fifo matches changed");
    require(detailed.at("open_lots").size() == 1 && detailed.at("open_lots").at(0).at("amount") == "0.5" &&
                detailed.at("open_lots").at(0).at("price") == "110",
            "fifo open lots changed");
    const auto average_matches =
        pnl_ledger(Json::array({fill("buy", "2", "100"), fill("sell", "1", "110")}), "average", false, true)
            .at("ledger").at(0);
    require(average_matches.at("matches").at(0).at("lot_price") == "100" &&
                average_matches.at("matches").at(0).at("realized") == "10",
            "average matches changed");
    require(average_matches.at("open_lots").size() == 1 &&
                average_matches.at("open_lots").at(0).at("amount") == "1" &&
                average_matches.at("open_lots").at(0).at("price") == "100",
            "average open lots changed");
    require(!pnl_ledger(Json::array({fill("buy", "1", "100")}), "fifo").at("ledger").at(0).contains("matches"),
            "matches leaked without --detail");

    // Same asset in a different quote is a separate ledger row.
    const auto split = pnl_ledger(
        Json::array({fill("buy", "1", "100"), Json{{"asset", "BTC"}, {"quote", "USD"}, {"side", "sell"},
                                                   {"amount", "1"}, {"price", "101"}}}),
        "fifo");
    require(split.at("ledger").size() == 2, "quote groups were merged");

    for (const auto &bad : {Json::array({Json{{"asset", "BTC"}, {"side", "hold"}, {"amount", "1"}, {"price", "1"}}}),
                            Json::array({Json{{"asset", "BTC"}, {"side", "buy"}, {"amount", "0"}, {"price", "1"}}}),
                            Json::array({Json{{"asset", "BTC"}, {"side", "buy"}, {"amount", "1"}}}),
                            Json::array({Json{{"asset", "BTC"}, {"kind", "funding"}}})}) {
        bool rejected = false;
        try {
            (void)pnl_ledger(bad, "fifo");
        } catch (const std::invalid_argument &) {
            rejected = true;
        }
        require(rejected, "an invalid fill was accepted");
    }
    bool method_rejected = false;
    try {
        (void)pnl_ledger(ledger, "lifo");
    } catch (const std::invalid_argument &) {
        method_rejected = true;
    }
    require(method_rejected, "an unknown matching method was accepted");

    // Inventory identity over a deterministic random ledger: matching must
    // only redistribute cost, never create or destroy P&L.
    std::vector<Json> random_fills;
    std::mt19937 generator(12345);
    for (int i = 0; i < 300; ++i) {
        const bool buying = generator() % 2 == 0;
        random_fills.push_back(Json{{"asset", "BTC"},
                                    {"quote", "USDT"},
                                    {"side", buying ? "buy" : "sell"},
                                    {"amount", std::to_string(1 + generator() % 10)},
                                    {"price", std::to_string(1 + generator() % 1000)}});
    }
    for (const char *method : {"fifo", "average"}) {
        const auto row = pnl_ledger(random_fills, method).at("ledger").at(0);
        mpq_class bought_units = 0, sold_units = 0, bought_cost = 0, sold_cost = 0;
        for (const auto &fill : random_fills) {
            const mpq_class amount = parse_decimal(fill.at("amount").get<string>());
            const mpq_class cost = amount * parse_decimal(fill.at("price").get<string>());
            if (fill.at("side") == "buy") {
                bought_units += amount;
                bought_cost += cost;
            } else {
                sold_units += amount;
                sold_cost += cost;
            }
        }
        const mpq_class open_amount = parse_decimal(row.at("open_amount").get<string>());
        const mpq_class open_cost = parse_decimal(row.at("open_cost").get<string>());
        const mpq_class realized = parse_decimal(row.at("realized_pnl").get<string>());
        const mpq_class expected_amount = bought_units - sold_units;
        const mpq_class expected_realized = sold_cost - bought_cost + open_cost;
        if (!(open_amount == expected_amount))
            throw std::runtime_error("open " + decimal_text(open_amount) + " != " + decimal_text(expected_amount));
        // Average-cost basis is a repeating rational, so the 24-digit text
        // round-trip loses the last digit; compare with a relative tolerance.
        const double realized_value = realized.get_d(), expected_value = expected_realized.get_d();
        if (std::abs(realized_value - expected_value) > 1e-15 * std::max(1.0, std::abs(expected_value)))
            throw std::runtime_error("realized " + decimal_text(realized) + " != " + decimal_text(expected_realized));
    }
}
