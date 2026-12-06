#include "arb/api.hpp"
#include "arb/binance_filters.hpp"
#include "arb/pricing.hpp"

#include <algorithm>
#include <charconv>
#include <set>
#include <stdexcept>
#include <utility>

namespace arb {
namespace {

string required_text(const Json &row, const char *key) {
    const auto &value = row.at(key);
    if (!value.is_string() || value.get_ref<const string &>().empty())
        throw std::runtime_error(string("missing text field ") + key);
    return value.get<string>();
}

Millis positive_ms(const Json &value) {
    const auto raw = scalar(value);
    Millis result{};
    const auto [end, err] = std::from_chars(raw.data(), raw.data() + raw.size(), result);
    if (err != std::errc{} || end != raw.data() + raw.size() || result <= 0)
        throw std::runtime_error("invalid millisecond timestamp");
    return result;
}

void parse_catalog_rows(Catalog &out, const Json &rows, const std::function<Market(const Json &)> &parse) {
    if (!rows.is_array() || rows.empty()) {
        out.complete = false;
        out.issues.emplace_back("empty or invalid market catalog page");
        return;
    }
    std::size_t malformed = 0;
    out.markets.reserve(out.markets.size() + rows.size());
    for (const auto &row : rows) {
        try {
            out.markets.push_back(parse(row));
        } catch (const std::bad_alloc &) {
            throw;
        } catch (const std::exception &) {
            ++malformed;
        }
    }
    if (malformed) {
        out.complete = false;
        out.issues.emplace_back(std::to_string(malformed) + " malformed or unsupported instrument rows");
    }
}

Json sorted_trades(Json trades, int limit) {
    std::stable_sort(trades.begin(), trades.end(), [](const Json &left, const Json &right) {
        return left.at("time_ms").get<Millis>() > right.at("time_ms").get<Millis>();
    });
    if (limit < 0)
        throw std::invalid_argument("negative tape limit");
    if (trades.size() > static_cast<std::size_t>(limit))
        trades.erase(trades.begin() + limit, trades.end());
    return trades;
}

enum class BinanceSurface { spot, linear, inverse };
} // namespace

void binance_constraints(Json &details, const Json &filters) {
    if (!filters.is_array())
        throw std::runtime_error("invalid Binance filters");
    mpq_class minimum = 0, maximum = 0, step = 0;
    for (const auto &filter : filters) {
        const auto type = required_text(filter, "filterType");
        if (type == "LOT_SIZE" || type == "MARKET_LOT_SIZE") {
            const auto low = parse_decimal(scalar(filter.at("minQty")));
            const auto high = parse_decimal(scalar(filter.at("maxQty")));
            const auto increment = parse_decimal(scalar(filter.at("stepSize")));
            if (low < 0 || high < 0 || increment < 0)
                throw std::runtime_error("negative lot filter");
            minimum = std::max(minimum, low);
            if (high != 0 && (maximum == 0 || high < maximum))
                maximum = high;
            if (increment == 0)
                continue;
            if (step == 0)
                step = increment;
            else {
                // A base size must lie on both the LOT_SIZE and MARKET_LOT_SIZE grids.
                mpz_class numerator, denominator;
                mpz_lcm(numerator.get_mpz_t(), step.get_num_mpz_t(), increment.get_num_mpz_t());
                mpz_gcd(denominator.get_mpz_t(), step.get_den_mpz_t(), increment.get_den_mpz_t());
                step = mpq_class(numerator, denominator);
            }
        } else if (type == "NOTIONAL" || type == "MIN_NOTIONAL") {
            const auto apply_minimum = type == "NOTIONAL" ? "applyMinToMarket" : "applyToMarket";
            if (filter.at(apply_minimum).get<bool>())
                details["min_notional"] = scalar(filter.at("minNotional"));
            if (type == "NOTIONAL" && filter.at("applyMaxToMarket").get<bool>())
                details["max_notional"] = scalar(filter.at("maxNotional"));
            // The exchange may use its reference price or a historical VWAP, so
            // a check against the snapshot fill is only an estimate of this gate.
            details["notional_validation"] = "exchange_reference_price";
        }
    }
    if (minimum != 0)
        details["min_size"] = decimal_text(minimum);
    if (maximum != 0)
        details["max_size"] = decimal_text(maximum);
    if (step != 0)
        details["size_step"] = decimal_text(step);
}

namespace {
Market binance_market(const Json &row, BinanceSurface surface, Millis observed) {
    const bool spot = surface == BinanceSurface::spot;
    const bool inverse = surface == BinanceSurface::inverse;
    Market market{required_text(row, "symbol"), required_text(row, "baseAsset"),
                  required_text(row, "quoteAsset"), "spot"};
    const string status = required_text(row, inverse ? "contractStatus" : "status");
    const auto &order_types = row.at("orderTypes");
    if (!order_types.is_array())
        throw std::runtime_error("invalid order types");
    market.tradable = status == "TRADING" &&
                      std::find(order_types.begin(), order_types.end(), "MARKET") != order_types.end();
    market.details = {{"status", status}, {"amount_unit", inverse ? "contracts" : "base"}};
    if (row.contains("filters"))
        market.details["filters"] = row.at("filters");
    if (spot) {
        market.tradable = market.tradable && row.at("isSpotTradingAllowed") == true;
        if (row.contains("filters"))
            binance_constraints(market.details, row.at("filters"));
        return market;
    }
    const string type = required_text(row, "contractType");
    market.details["contract_type"] = type;
    market.details["linear"] = !inverse;
    market.details["inverse"] = inverse;
    market.details["settle"] = required_text(row, "marginAsset");
    if (row.contains("underlyingType"))
        market.details["underlying_type"] = row.at("underlyingType");
    if (inverse) {
        auto contract_size = scalar(row.at("contractSize"));
        if (parse_decimal(contract_size) <= 0)
            throw std::runtime_error("invalid Binance contract size");
        market.details["contract_size"] = std::move(contract_size);
        market.details["contract_value_currency"] = market.quote;
    }
    if (type == "PERPETUAL" || type == "TRADIFI_PERPETUAL") {
        market.type = "swap";
    } else if (type == "CURRENT_QUARTER" || type == "NEXT_QUARTER" || type == "CURRENT_MONTH" ||
               type == "NEXT_MONTH" || type == "CURRENT_QUARTER_DELIVERING" ||
               type == "NEXT_QUARTER_DELIVERING") {
        market.type = "future";
        const auto expiry = positive_ms(row.at("deliveryDate"));
        market.details["expiry_ms"] = expiry;
        if (expiry <= observed)
            market.tradable = false;
    } else {
        throw std::runtime_error("unrecognized Binance contract type");
    }
    return market;
}

Adapter binance_adapter(string id, BinanceSurface surface, string base, string docs) {
    const bool spot = surface == BinanceSurface::spot;
    return {std::move(id),
            "binance",
            std::move(docs),
            [=](const Get &get) {
                const auto response =
                    get(base + (spot ? "/exchangeInfo?showPermissionSets=false" : "/exchangeInfo"));
                Catalog catalog;
                parse_catalog_rows(catalog, response.body.at("symbols"), [&](const Json &row) {
                    return binance_market(row, surface, response.received_ms);
                });
                return catalog;
            },
            [=](const Get &get, const Market &market) {
                auto response = get(base + "/depth?symbol=" + escape(market.id) + "&limit=50");
                const auto &data = response.body;
                if (data.contains("symbol") && data.at("symbol") != market.id)
                    throw std::runtime_error("depth symbol mismatch");
                auto bids = pair_levels(data.at("bids"));
                auto asks = pair_levels(data.at("asks"));
                const std::optional<Millis> timestamp =
                    spot ? std::nullopt : std::optional{positive_ms(data.at("T"))};
                return make_book(std::move(response), std::move(bids), std::move(asks), timestamp);
            },
            [=](const Get &get, const Market &market, int limit) {
                if (limit <= 0)
                    return Json::array();
                const int count = std::min(limit, 1000);
                const auto response =
                    get(base + "/trades?symbol=" + escape(market.id) + "&limit=" + std::to_string(count));
                if (!response.body.is_array())
                    throw std::runtime_error("invalid Binance trade list");
                Json trades = Json::array();
                // Binance returns chronological order. Reverse first to retain the latest
                // trade IDs first when multiple fills fall in one millisecond.
                for (auto it = response.body.rbegin(); it != response.body.rend(); ++it) {
                    const auto &row = *it;
                    const auto maker = row.at("isBuyerMaker").get<bool>();
                    trades.push_back({{"id", scalar(row.at("id"))},
                                      {"time_ms", positive_ms(row.at("time"))},
                                      {"price", scalar(row.at("price"))},
                                      {"amount", scalar(row.at("qty"))},
                                      {"side", maker ? "sell" : "buy"}});
                }
                return sorted_trades(std::move(trades), count);
            }};
}

#include "bybit.inc"
#include "okx.inc"

} // namespace

std::vector<Adapter> global_a() {
    std::vector<Adapter> result;
    result.push_back(binance_adapter("binance", BinanceSurface::spot,
                                     "https://data-api.binance.vision/api/v3",
                                     "https://developers.binance.com/docs/binance-spot-api-docs/rest-api"));
    result.push_back(binance_adapter("binanceusdm", BinanceSurface::linear,
                                     "https://fapi.binance.com/fapi/v1",
                                     "https://developers.binance.com/docs/derivatives/usds-margined-futures/"
                                     "market-data/rest-api/Exchange-Information"));
    result.push_back(binance_adapter("binancecoinm", BinanceSurface::inverse,
                                     "https://dapi.binance.com/dapi/v1",
                                     "https://developers.binance.com/docs/derivatives/coin-margined-futures/"
                                     "market-data/rest-api/Exchange-Information"));
    for (auto &adapter : bybit_adapters())
        result.push_back(std::move(adapter));
    for (auto &adapter : okx_adapters())
        result.push_back(std::move(adapter));
    return result;
}

} // namespace arb
