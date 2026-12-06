#include "arb/api.hpp"
#include "arb/pricing.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace arb {
namespace {

const string mexc_spot_api = "https://api.mexc.com/api/v3/";
const string htx_spot_api = "https://api.huobi.pro/";

const string &symbol_text(const Json &row, const char *key) {
    const auto &text = row.at(key).get_ref<const string &>();
    if (text.empty())
        throw std::runtime_error("empty instrument identifier");
    return text;
}

template <class Parse> Catalog spot_catalog(const Json &rows, Parse parse) {
    if (!rows.is_array() || rows.empty())
        throw std::runtime_error("missing or empty market catalog");
    Catalog result;
    result.markets.reserve(rows.size());
    std::unordered_set<string> ids;
    std::unordered_set<string> duplicates;
    std::size_t malformed = 0;
    for (const auto &row : rows) {
        try {
            auto market = parse(row);
            if (ids.insert(market.id).second)
                result.markets.push_back(std::move(market));
            else
                duplicates.insert(market.id);
        } catch (const Json::exception &) {
            ++malformed;
        } catch (const std::logic_error &) {
            ++malformed;
        } catch (const std::runtime_error &) {
            ++malformed;
        }
    }
    if (!duplicates.empty()) {
        std::erase_if(result.markets, [&](const Market &m) { return duplicates.contains(m.id); });
        result.issues.push_back("conflicting or duplicate instrument IDs: " +
                                std::to_string(duplicates.size()));
    }
    if (malformed)
        result.issues.push_back("malformed catalog rows: " + std::to_string(malformed));
    result.complete = result.issues.empty();
    return result;
}

bool is_one(const Json &row, const char *key) {
    const auto field = row.find(key);
    return field != row.end() && (*field == "1" || *field == 1);
}

Millis spot_timestamp(const Json &field) {
    const auto text = scalar(field);
    Millis value{};
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || value <= 0)
        throw std::runtime_error("invalid millisecond timestamp");
    return value;
}

bool opening_reached(const Json &row, const char *key, Millis received) {
    const auto open = row.find(key);
    return open == row.end() || open->is_null() || spot_timestamp(*open) <= received;
}

Json named_fields(const Json &row, std::initializer_list<const char *> names) {
    Json result = Json::object();
    for (const auto name : names) {
        if (const auto field = row.find(name); field != row.end())
            result[name] = *field;
    }
    return result;
}

void set_size_precision(Json &details, const Json &row, const char *key) {
    const auto precision = row.find(key);
    if (precision == row.end() || precision->is_null())
        return;
    const auto digits = scalar(*precision);
    if (digits.empty() || digits.size() > 2 || digits.find_first_not_of("0123456789") != string::npos)
        throw std::runtime_error("invalid amount precision");
    details["size_step"] = "1e-" + digits;
}

Catalog mexc_catalog(const Get &get) {
    const auto response = get(mexc_spot_api + "exchangeInfo");
    if (response.body.contains("code"))
        throw std::runtime_error("MEXC exchangeInfo returned an error");
    return spot_catalog(response.body.at("symbols"), [&](const Json &row) {
        const auto &base = symbol_text(row, "baseAsset");
        const auto &quote = symbol_text(row, "quoteAsset");
        const auto &id = symbol_text(row, "symbol");
        if (id != base + quote)
            throw std::runtime_error("inconsistent MEXC market identity");
        const auto types = row.find("orderTypes");
        const bool market_orders = types != row.end() && types->is_array() &&
                                   std::find(types->begin(), types->end(), "MARKET") != types->end();
        bool tradable = is_one(row, "status") && row.value("isSpotTradingAllowed", false) &&
                        is_one(row, "tradeSideType") && market_orders &&
                        opening_reached(row, "firstOpenTime", response.received_ms);
        auto details = named_fields(row, {"status", "tradeSideType", "orderTypes", "isSpotTradingAllowed",
                                          "firstOpenTime", "baseSizePrecision", "quoteAmountPrecisionMarket",
                                          "maxQuoteAmountMarket", "contractAddress", "filters"});
        details["base_id"] = base;
        details["quote_id"] = quote;
        set_size_precision(details, row, "baseAssetPrecision");
        tradable = tradable && details.contains("size_step");
        for (const auto &[native, normalized] : {std::pair{"baseSizePrecision", "min_size"},
                                                 {"quoteAmountPrecisionMarket", "min_notional"},
                                                 {"maxQuoteAmountMarket", "max_notional"}}) {
            const auto it = row.find(native);
            if (it == row.end() || it->is_null()) {
                tradable = false;
                continue;
            }
            const auto value = scalar(*it);
            const auto bound = parse_decimal(value);
            if (bound < 0 || (bound == 0 && std::string_view(normalized) == "max_notional"))
                tradable = false;
            details[normalized] = value;
        }
        return Market{id, upper(base), upper(quote), "spot", tradable, std::move(details)};
    });
}

void require_htx_ok(const Json &body) {
    if (body.at("status") != "ok")
        throw std::runtime_error("HTX rejected public request");
}

// The market-settings feed supplies API availability and quantity/value bounds.
// Its symbol is a native ID that can survive a rename (e.g. maticusdc => POL).
void htx_limits(const Get &get, Catalog &catalog) {
    Catalog rules;
    try {
        auto response = get(htx_spot_api + "v1/settings/common/market-symbols");
        require_htx_ok(response.body);
        rules = spot_catalog(response.body.at("data"), [](const Json &row) {
            Market rule{symbol_text(row, "symbol"), upper(symbol_text(row, "bc")),
                        upper(symbol_text(row, "qc")), "spot"};
            rule.tradable = row.value("state", string{}) == "online" &&
                            row.value("at", string{}) == "enabled" &&
                            (!row.contains("castate") || row["castate"].is_null() || row["castate"] == "");
            // Applying both side-specific bounds to either leg is conservative.
            for (const auto &[native, normalized] : {std::pair{"smminoa", "min_size"},
                                                     {"smmaxoa", "max_size"},
                                                     {"minov", "min_notional"},
                                                     {"bmmaxov", "max_notional"}}) {
                const auto it = row.find(native);
                if (it == row.end() || it->is_null()) {
                    rule.tradable = false;
                } else {
                    const auto value = scalar(*it);
                    if (parse_decimal(value) <= 0)
                        rule.tradable = false;
                    rule.details[normalized] = value;
                }
            }
            if (row.contains("maxov") && !row.at("maxov").is_null() &&
                rule.details.contains("max_notional")) {
                const auto text = scalar(row.at("maxov"));
                rule.details["maxov"] = text;
                const auto cap = parse_decimal(text);
                if (cap > 0) {
                    if (rule.quote != "USDT")
                        rule.tradable = false;
                    else if (cap < parse_decimal(scalar(rule.details.at("max_notional"))))
                        rule.details["max_notional"] = text;
                }
            }
            if (row.contains("msormlt") || row.contains("mbormlt"))
                rule.details["price_protection_unchecked"] = true;
            return rule;
        });
    } catch (const std::exception &) {
        catalog.issues.push_back("HTX market order rules unavailable");
    }
    std::map<string, const Market *> by_id;
    for (const auto &rule : rules.markets)
        by_id.emplace(rule.id, &rule);
    std::size_t unavailable = 0;
    for (auto &market : catalog.markets) {
        const auto it = by_id.find(market.id);
        if (it == by_id.end() || it->second->base != market.base || it->second->quote != market.quote) {
            ++unavailable;
            market.tradable = false;
            continue;
        }
        market.tradable = market.tradable && it->second->tradable;
        market.details.update(it->second->details);
    }
    if (unavailable)
        catalog.issues.push_back("instruments missing matching order rules: " + std::to_string(unavailable));
}

Catalog htx_catalog(const Get &get) {
    const auto response = get(htx_spot_api + "v2/settings/common/symbols");
    require_htx_ok(response.body);
    auto result = spot_catalog(response.body.at("data"), [&](const Json &row) {
        const auto &base = symbol_text(row, "bc");
        const auto &quote = symbol_text(row, "qc");
        const bool tradable = row.value("state", string{}) == "online" && row.value("te", false) &&
                              !row.value("whe", true) && !row.value("cd", true) &&
                              opening_reached(row, "toa", response.received_ms) &&
                              (!row.contains("castate") || row["castate"].is_null() || row["castate"] == "");
        auto details = named_fields(row, {"state", "te", "whe", "cd", "castate", "tap", "tpp"});
        details["base_id"] = base;
        details["quote_id"] = quote;
        set_size_precision(details, row, "tap");
        return Market{symbol_text(row, "sc"), upper(base), upper(quote), "spot", tradable,
                      std::move(details)};
    });
    if (!is_one(response.body, "full")) {
        result.complete = false;
        result.issues.push_back("HTX did not return a full catalog");
    }
    htx_limits(get, result);
    return result;
}

Book mexc_book(const Get &get, const Market &market) {
    auto response = get(mexc_spot_api + "depth?symbol=" + escape(market.id) + "&limit=50");
    if (response.body.contains("code"))
        throw std::runtime_error("MEXC depth returned an error");
    auto bids = pair_levels(response.body.at("bids"));
    auto asks = pair_levels(response.body.at("asks"));
    // lastUpdateId is a sequence number. MEXC sometimes includes a separate millisecond timestamp.
    const auto field = response.body.find("timestamp");
    std::optional<Millis> ts;
    if (field != response.body.end() && !field->is_null())
        ts = spot_timestamp(*field);
    return make_book(std::move(response), std::move(bids), std::move(asks), ts);
}

void htx_channel(const Json &body, const string &expected) {
    require_htx_ok(body);
    if (body.at("ch") != expected)
        throw std::runtime_error("HTX response channel mismatch");
}

Book htx_book(const Get &get, const Market &market) {
    auto response = get(htx_spot_api + "market/depth?symbol=" + escape(market.id) + "&type=step0&depth=20");
    htx_channel(response.body, "market." + market.id + ".depth.step0");
    const auto &tick = response.body.at("tick");
    auto bids = pair_levels(tick.at("bids"));
    auto asks = pair_levels(tick.at("asks"));
    const auto ts = spot_timestamp(tick.at("ts"));
    return make_book(std::move(response), std::move(bids), std::move(asks), ts);
}

Json trade_id(const Json &row, const char *name) {
    const auto id = row.find(name);
    return id == row.end() || id->is_null() ? Json(nullptr) : Json(scalar(*id));
}

string positive_trade_value(const Json &field) {
    auto text = scalar(field);
    if (parse_decimal(text) <= 0)
        throw std::runtime_error("trade price and amount must be positive");
    return text;
}

void newest_first(Json &trades, int count) {
    std::stable_sort(trades.begin(), trades.end(), [](const Json &a, const Json &b) {
        return a.at("time_ms").get<Millis>() > b.at("time_ms").get<Millis>();
    });
    if (trades.size() > static_cast<std::size_t>(count))
        trades.erase(trades.begin() + count, trades.end());
}

Json mexc_trades(const Get &get, const Market &market, int count) {
    Json result = Json::array();
    if (count <= 0)
        return result;
    const auto response = get(mexc_spot_api + "trades?symbol=" + escape(market.id) +
                              "&limit=" + std::to_string(std::min(count, 1000)));
    if (!response.body.is_array())
        throw std::runtime_error("invalid MEXC recent trades");
    for (const auto &row : response.body) {
        Json side = nullptr;
        if (const auto maker = row.find("isBuyerMaker"); maker != row.end() && maker->is_boolean())
            side = maker->get<bool>() ? "sell" : "buy";
        result.push_back({{"id", trade_id(row, "id")},
                          {"time_ms", spot_timestamp(row.at("time"))},
                          {"price", positive_trade_value(row.at("price"))},
                          {"amount", positive_trade_value(row.at("qty"))},
                          {"side", side}});
    }
    newest_first(result, count);
    return result;
}

Json htx_trades(const Get &get, const Market &market, int count) {
    Json result = Json::array();
    if (count <= 0)
        return result;
    const auto response = get(htx_spot_api + "market/history/trade?symbol=" + escape(market.id) +
                              "&size=" + std::to_string(std::min(count, 2000)));
    htx_channel(response.body, "market." + market.id + ".trade.detail");
    const auto &groups = response.body.at("data");
    if (!groups.is_array())
        throw std::runtime_error("invalid HTX trade groups");
    for (const auto &group : groups) {
        const auto &rows = group.at("data");
        if (!rows.is_array())
            throw std::runtime_error("invalid HTX trade group");
        for (const auto &row : rows) {
            const auto direction = row.value("direction", string{});
            Json side = direction == "buy" || direction == "sell" ? Json(direction) : Json(nullptr);
            result.push_back({{"id", trade_id(row, "trade-id")},
                              {"time_ms", spot_timestamp(row.at("ts"))},
                              {"price", positive_trade_value(row.at("price"))},
                              {"amount", positive_trade_value(row.at("amount"))},
                              {"side", side}});
        }
    }
    newest_first(result, count);
    return result;
}
} // namespace

#include "global_c_bingxt.inc"
#include "global_c_derivatives.inc"

std::vector<Adapter> global_c() {
    std::vector<Adapter> result{
        {"mexc", "mexc", "https://www.mexc.com/api-docs/spot-v3/market-data-endpoints/exchange-information",
         mexc_catalog, mexc_book, mexc_trades},
        {"htx", "htx", "https://huobiapi.github.io/docs/spot/v1/en/", htx_catalog, htx_book, htx_trades},
    };
    for (auto &adapter : global_c_bingxt())
        result.push_back(std::move(adapter));
    for (auto &adapter : global_c_derivatives())
        result.push_back(std::move(adapter));
    return result;
}
} // namespace arb
