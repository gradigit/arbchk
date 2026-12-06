#include "arb/api.hpp"
#include "arb/binance_filters.hpp"
#include "arb/pricing.hpp"
#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <stdexcept>

namespace arb {
namespace {
string txt(const Json &row, const char *key) {
    const auto &value = row.at(key);
    if (!value.is_string() || value.get_ref<const string &>().empty())
        throw std::invalid_argument(string("missing text: ") + key);
    return value.get<string>();
}
Millis millis(const Json &value) {
    const auto token = scalar(value);
    Millis ms{};
    auto [end, ec] = std::from_chars(token.data(), token.data() + token.size(), ms);
    if (ec != std::errc{} || end != token.data() + token.size() || ms <= 0)
        throw std::invalid_argument("invalid timestamp");
    return ms;
}
string quantum(const Json &value) {
    const auto token = scalar(value);
    int n{};
    auto [end, ec] = std::from_chars(token.data(), token.data() + token.size(), n);
    if (ec != std::errc{} || end != token.data() + token.size() || n < 0 || n > 32)
        throw std::invalid_argument("invalid decimal scale");
    return n == 0 ? "1" : "0." + string(n - 1, '0') + "1";
}
Catalog map_catalog(const Json &rows, const char *id_key, const std::function<Market(const Json &)> &parse) {
    Catalog result;
    if (!rows.is_array() || rows.empty()) {
        result.complete = false;
        result.issues.emplace_back("empty or invalid catalog");
        return result;
    }
    std::set<string> seen, duplicates;
    int invalid = 0;
    for (const auto &row : rows) {
        try {
            const auto raw_id = txt(row, id_key);
            if (!seen.insert(raw_id).second) {
                duplicates.insert(raw_id);
                continue;
            }
            auto m = parse(row);
            if (m.id.empty() || m.base.empty() || m.quote.empty() || m.type.empty())
                throw std::invalid_argument("missing market identity");
            if (raw_id != m.id)
                throw std::invalid_argument("mismatched product identity");
            result.markets.push_back(std::move(m));
        } catch (const std::bad_alloc &) {
            throw;
        } catch (const std::exception &) {
            ++invalid;
        }
    }
    if (!duplicates.empty())
        std::erase_if(result.markets, [&](const Market &m) { return duplicates.contains(m.id); });
    if (invalid || !duplicates.empty()) {
        result.complete = false;
        result.issues.push_back("malformed rows: " + std::to_string(invalid) +
                                ", duplicate IDs: " + std::to_string(duplicates.size()));
    }
    return result;
}
Json object_levels(const Json &rows, const char *price, const char *size) {
    if (!rows.is_array())
        throw std::invalid_argument("invalid book side");
    Json levels = Json::array();
    for (const auto &row : rows)
        levels.push_back({scalar(row.at(price)), scalar(row.at(size))});
    return levels;
}
Json recent(Json trades, int limit) {
    if (!trades.is_array() || limit < 0)
        throw std::invalid_argument("invalid trade list or limit");
    std::stable_sort(trades.begin(), trades.end(),
                     [](const Json &a, const Json &b) { return a.at("time_ms") > b.at("time_ms"); });
    if (trades.size() > static_cast<size_t>(limit))
        trades.erase(trades.begin() + limit, trades.end());
    return trades;
}
string normalized_currency(string code) {
    code = upper(std::move(code));
    return code == "XBT" ? "BTC" : code;
}
constexpr auto btcmarkets_origin = "https://api.btcmarkets.net/v3/markets";
Json btc_market_levels(const Json &rows) {
    // Level 1 returns individual orders; multiple entries can share a price.
    std::map<mpq_class, mpq_class> amounts;
    for (const auto &level : pair_levels(rows)) {
        const auto price = parse_decimal(scalar(level.at(0))), size = parse_decimal(scalar(level.at(1)));
        if (price <= 0 || size <= 0)
            throw std::invalid_argument("invalid BTC Markets order");
        amounts[price] += size;
    }
    Json levels = Json::array();
    for (const auto &[price, size] : amounts)
        levels.push_back({decimal_text(price), decimal_text(size)});
    return levels;
}
Adapter btc_markets() {
    return {"btcmarkets",
            "btcmarkets",
            "https://docs.btcmarkets.net/",
            [](const Get &get) {
                return map_catalog(get(btcmarkets_origin).body, "marketId", [](const Json &r) {
                    auto id = txt(r, "marketId"), base = txt(r, "baseAssetName"),
                         quote = txt(r, "quoteAssetName");
                    if (id != base + "-" + quote)
                        throw std::invalid_argument("inconsistent BTC Markets identity");
                    return Market{id,
                                  base,
                                  quote,
                                  "spot",
                                  r.at("status") == "Online",
                                  {{"status", r.at("status")},
                                   {"min_size", scalar(r.at("minOrderAmount"))},
                                   {"max_size", scalar(r.at("maxOrderAmount"))},
                                   {"size_step", quantum(r.at("amountDecimals"))},
                                   {"price_tick", quantum(r.at("priceDecimals"))}}};
                });
            },
            [](const Get &get, const Market &m) {
                auto r = get(string(btcmarkets_origin) + "/" + escape(m.id) + "/orderbook?level=1");
                if (r.body.at("marketId") != m.id)
                    throw std::runtime_error("unexpected BTC Markets book market");
                auto bids = btc_market_levels(r.body.at("bids")), asks = btc_market_levels(r.body.at("asks"));
                // snapshotId identifies a snapshot; the response does not specify a wall clock.
                return make_book(std::move(r), std::move(bids), std::move(asks));
            },
            [](const Get &get, const Market &m, int n) {
                const auto rows =
                    get(string(btcmarkets_origin) + "/" + escape(m.id) + "/trades?limit=" + std::to_string(n))
                        .body;
                if (!rows.is_array())
                    throw std::invalid_argument("invalid trade list");
                Json result = Json::array();
                for (const auto &t : rows)
                    result.push_back({{"id", scalar(t.at("id"))},
                                      {"time_ms", iso_ms(txt(t, "timestamp"))},
                                      {"price", scalar(t.at("price"))},
                                      {"amount", scalar(t.at("amount"))},
                                      {"side", nullptr},
                                      {"native_side", t.at("side")}});
                return recent(std::move(result), n);
            }};
}
constexpr auto valr_origin = "https://api.valr.com/v1/public/";
Adapter valr() {
    return {
        "valr",
        "valr",
        "https://docs.valr.com/",
        [](const Get &get) {
            const auto pairs = get(string(valr_origin) + "pairs").body;
            std::map<string, Json> ordertypes;
            string issue;
            try {
                const auto rows = get(string(valr_origin) + "ordertypes").body;
                if (!rows.is_array())
                    throw std::invalid_argument("invalid order type catalog");
                for (const auto &r : rows) {
                    const string id = txt(r, "currencyPair");
                    const auto &types = r.at("orderTypes");
                    if (!types.is_array() || !ordertypes.emplace(id, types).second)
                        throw std::invalid_argument("ambiguous order types");
                }
            } catch (const std::bad_alloc &) {
                throw;
            } catch (const std::exception &error) {
                ordertypes.clear();
                issue = error.what();
            }
            auto cat = map_catalog(pairs, "symbol", [&](const Json &r) {
                const string id = txt(r, "symbol"), kind = txt(r, "currencyPairType");
                if (kind != "SPOT" && kind != "FUTURE")
                    throw std::invalid_argument("unknown product type");
                const string base = txt(r, "baseCurrency"), quote = txt(r, "quoteCurrency");
                if (id != base + quote + (kind == "FUTURE" ? "PERP" : ""))
                    throw std::invalid_argument("inconsistent VALR market identity");
                const auto it = ordertypes.find(id);
                const Json types = it == ordertypes.end() ? Json(nullptr) : it->second;
                const bool tradable = r.at("active") == true && types.is_array() &&
                                      std::find(types.begin(), types.end(), Json("MARKET")) != types.end();
                Json detail = {{"active", r.at("active")},
                               {"order_types", types},
                               {"min_size", scalar(r.at("minBaseAmount"))},
                               {"max_size", scalar(r.at("maxBaseAmount"))},
                               {"min_notional", scalar(r.at("minQuoteAmount"))},
                               {"max_notional", scalar(r.at("maxQuoteAmount"))},
                               {"price_tick", scalar(r.at("tickSize"))},
                               {"size_step", quantum(r.at("baseDecimalPlaces"))},
                               {"amount_unit", "base"}};
                return Market{id, base, quote, kind == "SPOT" ? "spot" : "swap", tradable, std::move(detail)};
            });
            if (!issue.empty())
                cat.issues.push_back("order types unavailable: " + issue);
            return cat;
        },
        [](const Get &get, const Market &m) {
            auto r = get(string(valr_origin) + escape(m.id) + "/orderbook");
            auto levels = [&](const char *side) {
                const auto &rows = r.body.at(side);
                for (const auto &row : rows)
                    if (row.at("currencyPair") != m.id)
                        throw std::runtime_error("unexpected VALR book market");
                return object_levels(rows, "price", "quantity");
            };
            auto bids = levels("Bids"), asks = levels("Asks");
            const auto ts = iso_ms(txt(r.body, "LastChange"));
            return make_book(std::move(r), std::move(bids), std::move(asks), ts);
        },
        [](const Get &get, const Market &m, int n) {
            auto rows = get(string(valr_origin) + escape(m.id) + "/trades?limit=" + std::to_string(n)).body;
            if (!rows.is_array())
                throw std::invalid_argument("invalid trade list");
            Json result = Json::array();
            for (const auto &t : rows) {
                if (t.at("currencyPair") != m.id)
                    throw std::runtime_error("unexpected VALR trade market");
                result.push_back({{"id", txt(t, "id")},
                                  {"time_ms", iso_ms(txt(t, "tradedAt"))},
                                  {"price", scalar(t.at("price"))},
                                  {"amount", scalar(t.at("quantity"))},
                                  {"side", txt(t, "takerSide")}});
            }
            return recent(std::move(result), n);
        }};
}
constexpr auto ir_origin = "https://api.independentreserve.com/Public/";
string ir_query(const Market &m) {
    return "?primaryCurrencyCode=" + escape(m.details.at("native_base").get<string>()) +
           "&secondaryCurrencyCode=" + escape(m.details.at("native_quote").get<string>());
}
void ir_identity(const Json &body, const Market &m) {
    if (body.at("PrimaryCurrencyCode") != m.details.at("native_base") ||
        body.at("SecondaryCurrencyCode") != m.details.at("native_quote"))
        throw std::runtime_error("unexpected Independent Reserve market");
}
Adapter independent_reserve() {
    return {"independentreserve",
            "independentreserve",
            "https://www.independentreserve.com/features/api",
            [](const Get &get) {
                const auto assets = get(string(ir_origin) + "GetPrimaryCurrencyConfig2").body;
                const auto live_assets = get(string(ir_origin) + "GetValidPrimaryCurrencyCodes").body;
                const auto quotes = get(string(ir_origin) + "GetValidSecondaryCurrencyCodes").body;
                const auto minima = get(string(ir_origin) + "GetOrderMinimumVolumes").body;
                if (!live_assets.is_array() || live_assets.empty() || !quotes.is_array() || quotes.empty() ||
                    !minima.is_object())
                    throw std::invalid_argument("invalid Independent Reserve metadata");
                std::set<string> active_ids;
                for (const auto &value : live_assets) {
                    const auto id = value.get<string>();
                    if (id.empty() || !active_ids.insert(id).second)
                        throw std::invalid_argument("ambiguous Independent Reserve base");
                }
                // One multi-currency order book per crypto; fiat surfaces share liquidity.
                auto parsed = map_catalog(assets, "Currency", [&](const Json &row) {
                    const auto id = txt(row, "Currency");
                    const auto &dp = row.at("DecimalPlaces");
                    Json details = {{"native_base", id},
                                    {"size_step", quantum(dp.at("OrderPrimaryCurrency"))},
                                    {"multicurrency_book", true},
                                    {"trade_enabled", row.at("IsTradeEnabled")}};
                    if (minima.contains(id))
                        details["min_size"] = scalar(minima.at(id));
                    return Market{id,
                                  normalized_currency(id),
                                  "MULTI",
                                  "spot",
                                  row.at("IsTradeEnabled") == true && minima.contains(id),
                                  std::move(details)};
                });
                auto primary = std::move(parsed.markets);
                parsed.markets.clear();
                // Currency configuration outlives delisting. Only the valid primary
                // currency list establishes current catalog membership.
                std::erase_if(primary, [&](const Market &p) { return !active_ids.contains(p.id); });
                if (primary.size() != active_ids.size()) {
                    parsed.complete = false;
                    parsed.issues.emplace_back("missing or invalid configuration for a listed base");
                }
                std::set<string> known_quotes;
                for (const auto &q : quotes) {
                    const auto code = q.get<string>();
                    if (code.empty() || !known_quotes.insert(upper(code)).second)
                        throw std::runtime_error("ambiguous Independent Reserve quote");
                    for (const auto &p : primary) {
                        auto m = p;
                        m.quote = upper(code);
                        m.id = m.id + "/" + code;
                        m.details["native_quote"] = code;
                        parsed.markets.push_back(std::move(m));
                    }
                }
                return parsed;
            },
            [](const Get &get, const Market &m) {
                auto r = get(string(ir_origin) + "GetOrderBook" + ir_query(m));
                ir_identity(r.body, m);
                auto bids = object_levels(r.body.at("BuyOrders"), "Price", "Volume"),
                     asks = object_levels(r.body.at("SellOrders"), "Price", "Volume");
                auto time = iso_ms(txt(r.body, "CreatedTimestampUtc"));
                return make_book(std::move(r), std::move(bids), std::move(asks), time);
            },
            [](const Get &get, const Market &m, int n) {
                const auto body = get(string(ir_origin) + "GetRecentTrades" + ir_query(m) +
                                      "&numberOfRecentTradesToRetrieve=" + std::to_string(std::min(50, n)))
                                      .body;
                ir_identity(body, m);
                if (!body.at("Trades").is_array())
                    throw std::invalid_argument("invalid trade list");
                Json result = Json::array();
                for (const auto &t : body.at("Trades")) {
                    const auto side = t.at("Taker");
                    Json taker = nullptr;
                    if (side == "Bid")
                        taker = "buy";
                    if (side == "Offer")
                        taker = "sell";
                    result.push_back({{"id", txt(t, "TradeGuid")},
                                      {"time_ms", iso_ms(txt(t, "TradeTimestampUtc"))},
                                      {"price", scalar(t.at("SecondaryCurrencyTradePrice"))},
                                      {"amount", scalar(t.at("PrimaryCurrencyAmount"))},
                                      {"side", std::move(taker)}});
                }
                return recent(std::move(result), n);
            }};
}
constexpr auto luno_origin = "https://api.luno.com/api/";
Adapter luno() {
    return {"luno",
            "luno",
            "https://www.luno.com/en/developers/api",
            [](const Get &get) {
                const auto r = get(string(luno_origin) + "exchange/1/markets");
                return map_catalog(r.body.at("markets"), "market_id", [](const Json &v) {
                    const auto status = txt(v, "trading_status"), base = txt(v, "base_currency"),
                               quote = txt(v, "counter_currency");
                    const auto id = txt(v, "market_id");
                    if (id != base + quote)
                        throw std::invalid_argument("inconsistent Luno market identity");
                    // The order book status can remain ACTIVE during the launch post-only window.
                    return Market{
                        id,
                        normalized_currency(base),
                        normalized_currency(quote),
                        "spot",
                        false,
                        {{"status", status},
                         {"native_base", base},
                         {"native_quote", quote},
                         {"min_size", scalar(v.at("min_volume"))},
                         {"max_size", scalar(v.at("max_volume"))},
                         {"size_step", quantum(v.at("volume_scale"))},
                         {"price_tick", quantum(v.at("price_scale"))},
                         {"allowed_settlement_assets", v.value("allowed_settlement_assets", Json(nullptr))},
                         {"tape_window", "last five minutes, narrowed on page saturation"},
                         {"eligibility_basis", "market catalog cannot exclude launch restrictions"}}};
                });
            },
            [](const Get &get, const Market &m) {
                auto r = get(string(luno_origin) + "1/orderbook_top?pair=" + escape(m.id));
                auto time = millis(r.body.at("timestamp"));
                auto bids = object_levels(r.body.at("bids"), "price", "volume"),
                     asks = object_levels(r.body.at("asks"), "price", "volume");
                return make_book(std::move(r), std::move(bids), std::move(asks), time);
            },
            [](const Get &get, const Market &m, int n) {
                // Query a recent, explicit interval because the default can return null.
                // A full page since a start time can omit later trades; shrink the interval first.
                const auto end = now_ms();
                for (int window : {300000, 30000, 3000}) {
                    const auto r = get(string(luno_origin) + "1/trades?pair=" + escape(m.id) +
                                       "&since=" + std::to_string(end - window));
                    const auto &rows = r.body.at("trades");
                    if (rows.is_null())
                        return Json::array();
                    if (!rows.is_array())
                        throw std::invalid_argument("invalid trade list");
                    if (rows.size() >= 100)
                        continue;
                    Json out = Json::array();
                    for (const auto &t : rows)
                        out.push_back({{"id", scalar(t.at("sequence"))},
                                       {"price", scalar(t.at("price"))},
                                       {"amount", scalar(t.at("volume"))},
                                       {"time_ms", millis(t.at("timestamp"))},
                                       {"side", t.at("is_buy").get<bool>() ? "buy" : "sell"}});
                    return recent(std::move(out), n);
                }
                throw std::runtime_error("Luno tape saturated the bounded search window");
            }};
}

#include "regional_id.inc"
#include "regional_latam.inc"
} // namespace

std::vector<Adapter> regional() {
    std::vector<Adapter> result = {btc_markets(), independent_reserve(), valr(), luno()};
    for (auto family : {southeast, latam}) {
        auto rows = family();
        for (auto &row : rows)
            result.push_back(std::move(row));
    }
    return result;
}
} // namespace arb
