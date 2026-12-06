#include "arb/api.hpp"
#include "arb/pricing.hpp"
#include <algorithm>
#include <charconv>
#include <limits>
#include <stdexcept>
#include <unordered_map>

namespace arb {
namespace {
const string coinex_root = "https://api.coinex.com/v2/";
const string poloniex_root = "https://api.poloniex.com/markets";
const string max_root = "https://max-api.maicoin.com/api/v3/";
const string bitopro_root = "https://api.bitopro.com/v3/";

Millis integer_value(const Json &value) {
    const string token = scalar(value);
    Millis raw{};
    const char *end = token.data() + token.size();
    const auto [ptr, err] = std::from_chars(token.data(), end, raw);
    if (err != std::errc{} || ptr != end)
        throw std::invalid_argument("expected integer");
    return raw;
}

Millis clock_value(const Json &value, Millis factor = 1) {
    const auto raw = integer_value(value);
    if (raw <= 0 || raw > std::numeric_limits<Millis>::max() / factor)
        throw std::invalid_argument("invalid timestamp");
    return raw * factor;
}

Json side_name(const Json &side) {
    if (side == "buy" || side == "BUY")
        return "buy";
    if (side == "sell" || side == "SELL")
        return "sell";
    return nullptr;
}

Market product(const Json &row, const char *id_key, const char *base_key, const char *quote_key,
               const string &type, bool eligible) {
    auto id = row.at(id_key).get<string>();
    auto base = row.at(base_key).get<string>();
    auto quote = row.at(quote_key).get<string>();
    if (id.empty() || base.empty() || quote.empty())
        throw std::invalid_argument("empty product identifier");
    Market market{id, upper(base), upper(quote), type, eligible, {{"native", row}}};
    market.details["baseId"] = base;
    market.details["quoteId"] = quote;
    return market;
}

void size_precision(Market &market, const Json &row, const char *key, bool allow_negative = false) {
    if (!row.contains(key))
        return;
    const auto digits = integer_value(row.at(key));
    if (digits < (allow_negative ? -64 : 0) || digits > 64)
        throw std::invalid_argument("invalid quantity precision");
    market.details["size_step"] = digits > 0 ? "0." + string(static_cast<size_t>(digits - 1), '0') + "1"
                                             : "1" + string(static_cast<size_t>(-digits), '0');
}

void bound_field(Market &market, const Json &row, const char *native, const char *common) {
    if (!row.contains(native))
        return;
    const auto amount = scalar(row.at(native));
    // Some APIs use zero to indicate no limit for this field.
    const auto value = parse_decimal(amount);
    if (value < 0)
        throw std::invalid_argument("negative market limit");
    if (value > 0)
        market.details[common] = amount;
}

template <class Decode> Catalog catalog_rows(const Json &rows, const char *id_key, Decode decode) {
    Catalog catalog;
    if (!rows.is_array() || rows.empty())
        return {{}, false, {"missing or empty market list"}};
    catalog.markets.reserve(rows.size());
    std::unordered_map<string, size_t> counts;
    for (const auto &row : rows) {
        const auto id = row.find(id_key);
        if (id != row.end() && id->is_string())
            ++counts[id->get_ref<const string &>()];
    }
    size_t issues = 0;
    for (const auto &row : rows) {
        try {
            const auto &id = row.at(id_key).get_ref<const string &>();
            if (counts.at(id) != 1) {
                ++issues;
                continue;
            }
            catalog.markets.push_back(decode(row));
        } catch (const Json::exception &) {
            ++issues;
        } catch (const std::invalid_argument &) {
            ++issues;
        }
    }
    if (issues > 0) {
        catalog.complete = false;
        catalog.issues.push_back("duplicate or invalid market records: " + std::to_string(issues));
    }
    return catalog;
}

template <class Decode> Json recent(const Json &rows, int limit, Decode decode) {
    if (!rows.is_array())
        throw std::invalid_argument("expected trades array");
    Json trades = Json::array();
    for (const auto &row : rows)
        trades.push_back(decode(row));
    std::stable_sort(trades.begin(), trades.end(),
                     [](const Json &a, const Json &b) { return a.at("time_ms") > b.at("time_ms"); });
    if (trades.size() > static_cast<size_t>(limit))
        trades.erase(trades.begin() + limit, trades.end());
    return trades;
}

const Json &coinex_data(const Response &response) {
    if (response.body.at("code") != 0)
        throw std::runtime_error("CoinEx rejected request");
    return response.body.at("data");
}

// The exchange compares CRC32 over the exact wire strings, including trailing zeros.
void verify_coinex_crc(const Json &bids, const Json &asks, const Json &expected) {
    std::uint32_t crc = 0xffffffffU;
    bool first = true;
    auto append = [&](unsigned char byte) {
        crc ^= byte;
        for (int b = 0; b < 8; ++b)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    };
    for (const auto *levels : {&bids, &asks}) {
        for (const auto &level : *levels) {
            for (const auto &value : level) {
                if (!first)
                    append(':');
                first = false;
                for (unsigned char c : value.get_ref<const string &>())
                    append(c);
            }
        }
    }
    const auto raw = integer_value(expected);
    if (raw < std::numeric_limits<std::int32_t>::min() || raw > std::numeric_limits<std::uint32_t>::max() ||
        static_cast<std::uint32_t>(raw) != ~crc)
        throw std::invalid_argument("CoinEx depth checksum mismatch");
}

Adapter coinex(bool swap) {
    const string surface = swap ? "futures" : "spot";
    const string root = coinex_root + surface + "/";
    Adapter adapter;
    adapter.id = swap ? "coinex-futures" : "coinex";
    adapter.operator_id = "coinex";
    adapter.docs = "https://docs.coinex.com/api/v2/" + surface + "/market/http/list-market";
    adapter.catalog = [=](const Get &get) {
        const auto response = get(root + "market");
        return catalog_rows(coinex_data(response), "market", [=](const Json &row) {
            const bool eligible = row.value("status", Json(nullptr)) == "online" &&
                                  row.value("is_api_trading_available", Json(nullptr)) == true &&
                                  (!swap || row.value("is_market_available", Json(nullptr)) == true);
            auto market = product(row, "market", "base_ccy", "quote_ccy", swap ? "swap" : "spot", eligible);
            if (!swap) {
                size_precision(market, row, "base_ccy_precision");
                bound_field(market, row, "min_amount", "min_size");
            }
            if (swap) {
                const auto style = row.at("contract_type").get<string>();
                if (style != "linear" && style != "inverse")
                    throw std::invalid_argument("unknown CoinEx contract type");
                market.details["linear"] = style == "linear";
                market.details["settle"] = style == "linear" ? market.quote : market.base;
                market.details["amount_unit"] = "venue_native";
            }
            return market;
        });
    };
    adapter.book = [=](const Get &get, const Market &market) {
        auto response = get(root + "depth?market=" + escape(market.id) + "&limit=50&interval=0");
        const auto &data = coinex_data(response);
        if (data.at("market") != market.id || data.at("is_full") != true)
            throw std::invalid_argument("unexpected CoinEx depth market or update type");
        const auto &depth = data.at("depth");
        auto bids = pair_levels(depth.at("bids"));
        auto asks = pair_levels(depth.at("asks"));
        const auto event = clock_value(depth.at("updated_at"));
        verify_coinex_crc(bids, asks, depth.at("checksum"));
        return make_book(std::move(response), std::move(bids), std::move(asks), event);
    };
    adapter.trades = [=](const Get &get, const Market &market, int limit) {
        if (limit <= 0)
            return Json::array();
        const auto response = get(root + "deals?market=" + escape(market.id) +
                                  "&limit=" + std::to_string(std::min(limit, 1000)));
        return recent(coinex_data(response), limit, [](const Json &row) {
            return Json{{"id", scalar(row.at("deal_id"))},
                        {"time_ms", clock_value(row.at("created_at"))},
                        {"price", scalar(row.at("price"))},
                        {"amount", scalar(row.at("amount"))},
                        {"side", side_name(row.at("side"))}};
        });
    };
    return adapter;
}

Json flattened_levels(const Json &values) {
    if (!values.is_array() || values.size() % 2)
        throw std::invalid_argument("unpaired book levels");
    Json result = Json::array();
    for (size_t i = 0; i < values.size(); i += 2) {
        result.push_back({scalar(values.at(i)), scalar(values.at(i + 1))});
    }
    return result;
}

Adapter poloniex() {
    return {"poloniex",
            "poloniex",
            "https://api-docs.poloniex.com/spot/api/public/market-data",
            [](const Get &get) {
                const auto response = get(poloniex_root);
                return catalog_rows(response.body, "symbol", [&](const Json &row) {
                    const auto start =
                        row.contains("tradableStartTime") ? integer_value(row.at("tradableStartTime")) : -1;
                    const bool eligible = row.value("state", Json(nullptr)) == "NORMAL" && start >= 0 &&
                                          start <= response.received_ms;
                    auto market =
                        product(row, "symbol", "baseCurrencyName", "quoteCurrencyName", "spot", eligible);
                    if (row.contains("symbolTradeLimit")) {
                        const auto &limits = row.at("symbolTradeLimit");
                        if (!limits.is_object() ||
                            (limits.contains("symbol") && limits.at("symbol") != market.id))
                            throw std::invalid_argument("inconsistent Poloniex trade limits");
                        size_precision(market, limits, "quantityScale");
                        bound_field(market, limits, "minQuantity", "min_size");
                        bound_field(market, limits, "maxQuantity", "max_size");
                        bound_field(market, limits, "minAmount", "min_notional");
                        bound_field(market, limits, "maxAmount", "max_notional");
                    }
                    return market;
                });
            },
            [](const Get &get, const Market &market) {
                auto response = get(poloniex_root + "/" + escape(market.id) + "/orderBook?limit=50");
                auto bids = flattened_levels(response.body.at("bids"));
                auto asks = flattened_levels(response.body.at("asks"));
                auto event = clock_value(response.body.at("time"));
                return make_book(std::move(response), std::move(bids), std::move(asks), event);
            },
            [](const Get &get, const Market &market, int limit) {
                if (limit <= 0)
                    return Json::array();
                auto response = get(poloniex_root + "/" + escape(market.id) +
                                    "/trades?limit=" + std::to_string(std::min(limit, 1000)));
                return recent(response.body, limit, [](const Json &row) {
                    return Json{{"id", scalar(row.at("id"))},
                                {"time_ms", clock_value(row.at("createTime"))},
                                {"price", scalar(row.at("price"))},
                                {"amount", scalar(row.at("quantity"))},
                                {"side", side_name(row.at("takerSide"))}};
                });
            }};
}

Adapter max_exchange() {
    return {"max",
            "max",
            "https://max-api.maicoin.com/doc/v3.html",
            [](const Get &get) {
                auto response = get(max_root + "markets");
                return catalog_rows(response.body, "id", [](const Json &row) {
                    auto market = product(row, "id", "base_unit", "quote_unit", "spot",
                                          row.value("status", Json(nullptr)) == "active");
                    size_precision(market, row, "base_unit_precision", true);
                    bound_field(market, row, "min_base_amount", "min_size");
                    bound_field(market, row, "min_quote_amount", "min_notional");
                    return market;
                });
            },
            [](const Get &get, const Market &market) {
                auto response = get(max_root + "depth?market=" + escape(market.id) + "&limit=50");
                auto bids = pair_levels(response.body.at("bids"));
                auto asks = pair_levels(response.body.at("asks"));
                auto event = clock_value(response.body.at("timestamp"), 1000);
                return make_book(std::move(response), std::move(bids), std::move(asks), event);
            },
            [](const Get &get, const Market &market, int limit) {
                if (limit <= 0)
                    return Json::array();
                auto response = get(max_root + "trades?market=" + escape(market.id) +
                                    "&limit=" + std::to_string(std::min(limit, 1000)));
                return recent(response.body, limit, [&](const Json &row) {
                    if (row.at("market") != market.id)
                        throw std::invalid_argument("MAX trade market mismatch");
                    const auto &maker = row.at("side");
                    Json side = maker == "bid" ? Json("sell") : maker == "ask" ? Json("buy") : Json(nullptr);
                    Json trade = {
                        {"id", scalar(row.at("id"))},       {"time_ms", clock_value(row.at("created_at"))},
                        {"price", scalar(row.at("price"))}, {"amount", scalar(row.at("volume"))},
                        {"side", std::move(side)},          {"venue_side", maker}};
                    if (row.contains("is_rpi_trade"))
                        trade["is_rpi_trade"] = row.at("is_rpi_trade");
                    return trade;
                });
            }};
}

Json bitopro_levels(const Json &rows) {
    if (!rows.is_array())
        throw std::invalid_argument("expected BitoPro depth array");
    Json result = Json::array();
    for (const auto &row : rows)
        result.push_back({scalar(row.at("price")), scalar(row.at("amount"))});
    return result;
}

Adapter bitopro() {
    return {"bitopro",
            "bitopro",
            "https://github.com/bitoex/bitopro-official-api-docs",
            [](const Get &get) {
                auto response = get(bitopro_root + "provisioning/trading-pairs");
                return catalog_rows(response.body.at("data"), "pair", [](const Json &row) {
                    auto market = product(row, "pair", "base", "quote", "spot",
                                          row.value("maintain", Json(nullptr)) == false);
                    // Size-specific quotes can be taken with a marketable limit order on either side.
                    // A market-buy order instead uses quote currency and its own minimum.
                    size_precision(market, row, "amountPrecision");
                    bound_field(market, row, "minLimitBaseAmount", "min_size");
                    bound_field(market, row, "maxLimitBaseAmount", "max_size");
                    market.details["constraint_order_type"] = "marketable_limit";
                    return market;
                });
            },
            [](const Get &get, const Market &market) {
                auto response = get(bitopro_root + "order-book/" + escape(market.id) + "?limit=50&scale=0");
                auto bids = bitopro_levels(response.body.at("bids"));
                auto asks = bitopro_levels(response.body.at("asks"));
                return make_book(std::move(response), std::move(bids), std::move(asks));
            },
            [](const Get &get, const Market &market, int limit) {
                if (limit <= 0)
                    return Json::array();
                auto response = get(bitopro_root + "trades/" + escape(market.id));
                return recent(response.body.at("data"), limit, [](const Json &row) {
                    return Json{{"id", nullptr},
                                {"time_ms", clock_value(row.at("timestamp"), 1000)},
                                {"price", scalar(row.at("price"))},
                                {"amount", scalar(row.at("amount"))},
                                {"side", nullptr},
                                {"venue_is_buyer", row.at("isBuyer")}};
                });
            }};
}
} // namespace
} // namespace arb

#include "extra_c_phemex.inc"
#include "extra_c_secondary.inc"

namespace arb {
std::vector<Adapter> extra_c() {
    std::vector<Adapter> adapters = {coinex(false), coinex(true), poloniex(), max_exchange(), bitopro()};
    for (auto &adapter : phemex_c())
        adapters.push_back(std::move(adapter));
    for (auto &adapter : secondary_c())
        adapters.push_back(std::move(adapter));
    return adapters;
}
} // namespace arb
