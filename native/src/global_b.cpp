#include "arb/api.hpp"
#include "arb/pricing.hpp"

#include <algorithm>
#include <charconv>
#include <stdexcept>
#include <unordered_set>

namespace arb {
namespace {
const string kucoin_v2 = "https://api.kucoin.com/api/ua/v2/market/";
const string bitget_v3 = "https://api.bitget.com/api/v3/market/";
const string gate_v4 = "https://api.gateio.ws/api/v4/";

const Json &envelope(const Json &data, const char *code) {
    if (data.value("code", "") != code)
        throw std::runtime_error("exchange returned an error code");
    return data.at("data");
}

const Json &kucoin_list(const Json &data, const string &category) {
    const auto &body = envelope(data, "200000");
    if (body.at("tradeType") != category)
        throw std::runtime_error("unexpected KuCoin trade type");
    return body.at("list");
}

string name(const Json &row, const char *key) {
    auto text = row.at(key).get<string>();
    if (text.empty())
        throw std::runtime_error("empty symbol field");
    return text;
}

Json fields(const Json &row, std::initializer_list<const char *> keys) {
    Json info = Json::object();
    for (auto key : keys)
        if (row.contains(key))
            info[key] = row.at(key);
    return info;
}

// Some venues supply both a general limit and a market-order-specific limit.
void bound(Json &details, const Json &row, const char *destination,
           std::initializer_list<const char *> sources, bool minimum) {
    std::optional<mpq_class> strictest;
    for (const auto key : sources) {
        if (!row.contains(key) || row.at(key).is_null())
            continue;
        const auto value = parse_decimal(scalar(row.at(key)));
        if (value < 0)
            throw std::runtime_error("negative market limit");
        if (value > 0 && (!strictest || (minimum ? value > *strictest : value < *strictest)))
            strictest = value;
    }
    if (strictest)
        details[destination] = decimal_text(*strictest);
}

void precision_step(Json &details, const Json &row, const char *field) {
    if (!row.contains(field))
        return;
    const auto precision = scalar(row.at(field));
    unsigned places{};
    auto [end, err] = std::from_chars(precision.data(), precision.data() + precision.size(), places);
    if (err != std::errc{} || end != precision.data() + precision.size() || places > 64)
        throw std::runtime_error("invalid quantity precision");
    details["size_step"] = "1e-" + std::to_string(places);
}

// Only the digits needed for milliseconds enter the integer computation. Fractional
// seconds and fractional milliseconds on Gate are decimal strings on the wire.
Millis timestamp(const Json &value, int power) {
    const auto s = scalar(value);
    const auto dot = s.find('.');
    const auto digits = s.find_first_not_of("0123456789.");
    if (s.empty() || digits != string::npos || dot == 0 ||
        (dot != string::npos && (dot + 1 == s.size() || s.find('.', dot + 1) != string::npos)))
        throw std::runtime_error("invalid exchange timestamp");
    const auto whole = s.substr(0, dot);
    string scaled;
    if (power < 0) {
        if (whole.size() <= static_cast<size_t>(-power))
            throw std::runtime_error("invalid exchange timestamp");
        scaled = whole.substr(0, whole.size() - static_cast<size_t>(-power));
    } else {
        scaled = whole;
        auto fraction = dot == string::npos ? string{} : s.substr(dot + 1, power);
        fraction.resize(power, '0');
        scaled += fraction;
    }
    Millis result{};
    auto [end, error] = std::from_chars(scaled.data(), scaled.data() + scaled.size(), result);
    if (error != std::errc{} || end != scaled.data() + scaled.size() || result <= 0)
        throw std::runtime_error("invalid exchange timestamp");
    return result;
}

bool started(const Json &row, const char *key, int power) {
    if (!row.contains(key) || row.at(key).is_null() || row.at(key) == "" || row.at(key) == 0 ||
        row.at(key) == "0")
        return true;
    return timestamp(row.at(key), power) <= now_ms();
}

bool before_deadline(const Json &row, const char *key, int power, bool required = false) {
    if (!row.contains(key) || row.at(key).is_null())
        return !required;
    const auto raw = scalar(row.at(key));
    if (raw.empty() || raw == "-1" || raw == "0")
        return !required;
    return timestamp(row.at(key), power) > now_ms();
}

template <class Decode> Catalog decode_catalog(const Json &rows, const char *id_key, Decode decode) {
    if (!rows.is_array() || rows.empty())
        throw std::runtime_error("empty or invalid market catalog");
    Catalog result;
    std::unordered_set<string> ids, duplicates;
    size_t invalid = 0;
    for (const auto &row : rows) {
        try {
            const auto id = name(row, id_key);
            if (!ids.insert(id).second) {
                duplicates.insert(id);
                ++invalid;
            } else {
                result.markets.push_back(decode(row));
            }
        } catch (const std::exception &) {
            ++invalid;
        }
    }
    if (invalid) {
        result.complete = false;
        result.issues.push_back(std::to_string(invalid) + " malformed or duplicate market rows");
        std::erase_if(result.markets, [&](const Market &m) { return duplicates.contains(m.id); });
    }
    return result;
}

Json trade(const Json &id, const Json &price, const Json &size, string side, Millis time) {
    side = lower(std::move(side));
    const auto px = scalar(price), qty = scalar(size), trade_id = scalar(id);
    if (trade_id.empty() || parse_decimal(px) <= 0 || parse_decimal(qty) <= 0)
        throw std::runtime_error("invalid trade price, size or ID");
    return {{"id", trade_id},
            {"price", px},
            {"amount", qty},
            {"time_ms", time},
            {"side", side == "buy" || side == "sell" ? Json(side) : Json(nullptr)}};
}

template <class Decode> Json tape(const Json &rows, int limit, Decode decode) {
    if (!rows.is_array())
        throw std::runtime_error("invalid trade list");
    Json out = Json::array();
    for (const auto &row : rows)
        out.push_back(decode(row));
    std::stable_sort(out.begin(), out.end(), [](const Json &lhs, const Json &rhs) {
        return lhs.at("time_ms").get<Millis>() > rhs.at("time_ms").get<Millis>();
    });
    if (out.size() > static_cast<size_t>(limit))
        out.erase(out.begin() + limit, out.end());
    return out;
}

Adapter kucoin(bool derivatives) {
    const string category = derivatives ? "FUTURES" : "SPOT";
    const string query = "?tradeType=" + category;
    return {
        derivatives ? "kucoinfutures" : "kucoin",
        "kucoin",
        "https://www.kucoin.com/docs-new/",
        [=](const Get &get) {
            const auto response = get(kucoin_v2 + "instrument" + query);
            return decode_catalog(kucoin_list(response.body, category), "symbol", [=](const Json &row) {
                Market m{name(row, "symbol"), name(row, "baseCurrency"), name(row, "quoteCurrency"), "spot"};
                m.details = fields(row, {"baseCurrency", "quoteCurrency", "tradingStatus", "tickSize", "st",
                                         "minBaseOrderSize", "minQuoteOrderSize", "baseOrderStep", "minFunds",
                                         "callauctionIsEnabled", "tradingStartTime", "assetClass",
                                         "marketStage", "expiryTime"});
                if (derivatives) {
                    const auto type = scalar(row.at("contractType"));
                    if (type != "0" && type != "1")
                        throw std::runtime_error("unknown KuCoin derivative type");
                    m.type = type == "0" ? "swap" : "future";
                    const bool inverse = row.at("isInverse").get<bool>();
                    m.details["inverse"] = inverse;
                    m.details["settle"] = name(row, "settlementCurrency");
                    m.details["contract_size"] = scalar(row.at("unitSize"));
                    m.details["contract_size_unit"] = inverse ? m.quote : m.base;
                    m.details["amount_unit"] = "contracts";
                    if (m.base == "XBT")
                        m.base = "BTC";
                    m.tradable =
                        row.at("tradingStatus") == "Open" && row.value("marketStage", "") == "NORMAL" &&
                        row.value("assetClass", "") == "CRYPTO" && started(row, "tradingStartTime", 0) &&
                        before_deadline(row, "expiryTime", 0, m.type == "future");
                } else {
                    m.details["amount_unit"] = "base";
                    bound(m.details, row, "min_size", {"minBaseOrderSize"}, true);
                    bound(m.details, row, "max_size", {"maxBaseOrderSize"}, false);
                    bound(m.details, row, "min_notional", {"minQuoteOrderSize", "minFunds"}, true);
                    bound(m.details, row, "max_notional", {"maxQuoteOrderSize"}, false);
                    bound(m.details, row, "size_step", {"baseOrderStep"}, true);
                    m.tradable =
                        row.at("tradingStatus") == "TradingEnabled" && row.contains("callauctionIsEnabled") &&
                        row.at("callauctionIsEnabled") == false && started(row, "tradingStartTime", 0);
                }
                return m;
            });
        },
        [=](const Get &get, const Market &m) {
            const string endpoint = derivatives
                                        ? "https://api-futures.kucoin.com/api/v1/level2/depth20?symbol="
                                        : "https://api.kucoin.com/api/v1/market/orderbook/level2_20?symbol=";
            auto response = get(endpoint + escape(m.id));
            const auto &data = envelope(response.body, "200000");
            if (derivatives && data.at("symbol") != m.id)
                throw std::runtime_error("mismatched KuCoin book symbol");
            auto bids = pair_levels(data.at("bids")), asks = pair_levels(data.at("asks"));
            auto time = derivatives ? timestamp(data.at("ts"), -6) : timestamp(data.at("time"), 0);
            return make_book(std::move(response), std::move(bids), std::move(asks), time);
        },
        [=](const Get &get, const Market &m, int limit) {
            auto response = get(kucoin_v2 + "trade" + query + "&symbol=" + escape(m.id));
            return tape(kucoin_list(response.body, category), limit, [](const Json &row) {
                auto item = trade(row.at("tradeId"), row.at("price"), row.at("size"), name(row, "side"),
                                  timestamp(row.at("ts"), -6));
                if (row.contains("isRpiTrade"))
                    item["is_rpi"] = row.at("isRpiTrade");
                return item;
            });
        }};
}

Adapter bitget(const string &id, const string &category) {
    const bool derivatives = category != "SPOT";
    const bool inverse = category == "COIN-FUTURES";
    const string query = "?category=" + category;
    return {
        id,
        "bitget",
        "https://www.bitget.com/docs/catalog/market/market-data",
        [=](const Get &get) {
            auto response = get(bitget_v3 + "instruments" + query);
            return decode_catalog(envelope(response.body, "00000"), "symbol", [=](const Json &row) {
                if (row.at("category") != category)
                    throw std::runtime_error("unexpected Bitget category");
                Market m{name(row, "symbol"), name(row, "baseCoin"), name(row, "quoteCoin"), "spot"};
                m.details = fields(row, {"category", "baseCoin", "quoteCoin", "instrumentType", "isReality",
                                         "status", "launchTime", "deliveryTime", "limitOpenTime", "offTime",
                                         "minOrderQty", "quantityMultiplier", "minOrderAmount",
                                         "quantityPrecision", "pricePrecision", "maxMarketOrderQty"});
                m.details["amount_unit"] = inverse ? "quote" : "base";
                m.tradable = row.at("status") == "online" && row.value("instrumentType", "") == "crypto" &&
                             started(row, "launchTime", 0);
                if (derivatives) {
                    const auto type = name(row, "type");
                    if (type != "perpetual" && type != "delivery")
                        throw std::runtime_error("unknown Bitget derivative type");
                    m.type = type == "perpetual" ? "swap" : "future";
                    m.details["inverse"] = inverse;
                    m.details["settle"] = inverse ? m.base : m.quote;
                    m.tradable = m.tradable && before_deadline(row, "deliveryTime", 0, m.type == "future") &&
                                 before_deadline(row, "offTime", 0) &&
                                 before_deadline(row, "limitOpenTime", 0);
                } else {
                    m.tradable = m.tradable && row.value("isReality", "") == "no";
                    bound(m.details, row, "min_size", {"minOrderQty"}, true);
                    if (m.quote == "USDT")
                        bound(m.details, row, "min_notional", {"minOrderAmount"}, true);
                    precision_step(m.details, row, "quantityPrecision");
                }
                return m;
            });
        },
        [=](const Get &get, const Market &m) {
            auto response = get(bitget_v3 + "orderbook" + query + "&symbol=" + escape(m.id) + "&limit=50");
            const auto &data = envelope(response.body, "00000");
            auto bids = pair_levels(data.at("b")), asks = pair_levels(data.at("a"));
            auto time = timestamp(data.at("ts"), 0);
            return make_book(std::move(response), std::move(bids), std::move(asks), time);
        },
        [=](const Get &get, const Market &m, int limit) {
            auto response = get(bitget_v3 + "fills" + query + "&symbol=" + escape(m.id) +
                                "&limit=" + std::to_string(std::clamp(limit, 1, 100)));
            return tape(envelope(response.body, "00000"), limit, [](const Json &row) {
                auto item = trade(row.at("execId"), row.at("price"), row.at("size"), name(row, "side"),
                                  timestamp(row.at("ts"), 0));
                if (row.contains("isRPI"))
                    item["is_rpi"] = lower(name(row, "isRPI")) == "yes";
                return item;
            });
        }};
}

Json gate_levels(const Json &rows) {
    if (!rows.is_array())
        throw std::runtime_error("invalid Gate futures book");
    Json out = Json::array();
    for (const auto &row : rows)
        out.push_back({scalar(row.at("p")), scalar(row.at("s"))});
    return out;
}

Adapter gate(const string &id, const string &surface, const string &settle = "") {
    const bool spot = surface == "spot";
    const bool delivery = surface == "delivery";
    const string prefix = gate_v4 + surface + "/" + (spot ? "" : settle + "/");
    const string symbol_query = spot ? "?currency_pair=" : "?contract=";
    return {
        id,
        "gate",
        "https://www.gate.com/docs/developers/apiv4/en/" + surface + "/",
        [=](const Get &get) {
            // Omitting limit requests the full contract/catalog array on Gate.
            auto response = get(prefix + (spot ? "currency_pairs" : "contracts"));
            return decode_catalog(response.body, spot ? "id" : "name", [=](const Json &row) {
                if (spot) {
                    Market m{name(row, "id"), name(row, "base"), name(row, "quote"), "spot"};
                    m.details = fields(row, {"trade_status", "type", "min_base_amount", "min_quote_amount",
                                             "precision", "amount_precision", "buy_start", "sell_start",
                                             "trade_quotes", "delisting_time"});
                    m.details["amount_unit"] = "base";
                    bound(m.details, row, "min_size", {"min_base_amount"}, true);
                    bound(m.details, row, "max_size", {"max_base_amount", "market_order_max_stock"}, false);
                    bound(m.details, row, "min_notional", {"min_quote_amount"}, true);
                    bound(m.details, row, "max_notional", {"max_quote_amount", "market_order_max_money"},
                          false);
                    precision_step(m.details, row, "amount_precision");
                    m.tradable = row.at("trade_status") == "tradable" && row.value("type", "") == "normal" &&
                                 started(row, "buy_start", 3) && started(row, "sell_start", 3) &&
                                 before_deadline(row, "delisting_time", 3);
                    return m;
                }
                const auto symbol = name(row, "name");
                const auto pair = delivery ? name(row, "underlying") : symbol;
                const auto split = pair.rfind('_');
                if (split == string::npos || split == 0 || split + 1 == pair.size())
                    throw std::runtime_error("invalid Gate contract name");
                Market m{symbol, pair.substr(0, split), pair.substr(split + 1), delivery ? "future" : "swap"};
                const auto type = name(row, "type");
                if (type != "direct" && type != "inverse")
                    throw std::runtime_error("unknown Gate derivative type");
                m.details = fields(row, {"type", "status", "in_delisting", "is_pre_market", "expire_time",
                                         "order_size_min", "order_price_round", "quanto_multiplier",
                                         "enable_decimal"});
                m.details["settle"] = upper(settle);
                m.details["amount_unit"] = "contracts";
                m.details["inverse"] = type == "inverse";
                // Gate publishes zero as the inverse quanto multiplier; it is not a known face value.
                const string size = scalar(row.at("quanto_multiplier"));
                if (type == "direct") {
                    m.details["contract_size"] = size;
                    m.details["contract_size_unit"] = m.base;
                } else if (symbol == "BTC_USD" && settle == "btc") {
                    m.details["contract_size"] = "1";
                    m.details["contract_size_unit"] = "USD";
                }
                m.tradable = row.at("in_delisting") == false &&
                             (delivery ? timestamp(row.at("expire_time"), 3) > now_ms()
                                       : row.value("status", "") == "trading" &&
                                             row.value("is_pre_market", true) == false);
                return m;
            });
        },
        [=](const Get &get, const Market &m) {
            auto response = get(prefix + "order_book" + symbol_query + escape(m.id) + "&limit=50");
            auto &data = response.body;
            auto bids = spot ? pair_levels(data.at("bids")) : gate_levels(data.at("bids"));
            auto asks = spot ? pair_levels(data.at("asks")) : gate_levels(data.at("asks"));
            auto time = timestamp(data.at("update"), spot ? 0 : 3);
            return make_book(std::move(response), std::move(bids), std::move(asks), time);
        },
        [=](const Get &get, const Market &m, int limit) {
            auto response = get(prefix + "trades" + symbol_query + escape(m.id) +
                                "&limit=" + std::to_string(std::clamp(limit, 1, 100)));
            return tape(response.body, limit, [&](const Json &row) {
                if (row.at(spot ? "currency_pair" : "contract") != m.id)
                    throw std::runtime_error("mismatched Gate trade symbol");
                if (spot)
                    return trade(row.at("id"), row.at("price"), row.at("amount"), name(row, "side"),
                                 timestamp(row.at("create_time_ms"), 0));
                // The derivatives create_time field contains fractional *seconds*.
                const auto amount = scalar(row.at("size"));
                const bool sell = amount.starts_with('-');
                return trade(row.at("id"), row.at("price"), sell ? amount.substr(1) : amount,
                             sell ? "sell" : "buy", timestamp(row.at("create_time"), 3));
            });
        }};
}
} // namespace

std::vector<Adapter> global_b() {
    return {kucoin(false),
            kucoin(true),
            gate("gate", "spot"),
            gate("gateusdt", "futures", "usdt"),
            gate("gatebtc", "futures", "btc"),
            gate("gateusd1", "futures", "usd1"),
            gate("gatedelivery", "delivery", "usdt"),
            bitget("bitget", "SPOT"),
            bitget("bitgetusdt", "USDT-FUTURES"),
            bitget("bitgetusdc", "USDC-FUTURES"),
            bitget("bitgetcoin", "COIN-FUTURES")};
}
} // namespace arb
