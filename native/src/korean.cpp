#include "arb/api.hpp"
#include "arb/pricing.hpp"

#include <algorithm>
#include <charconv>
#include <set>
#include <stdexcept>

namespace arb {
namespace {

const string coinone_api = "https://api.coinone.co.kr/public/v2/";
const string digitalx_api = "https://api.digitalx.miraeasset.com/v2/";
const string gopax_api = "https://api.gopax.co.kr/trading-pairs";

void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

const Json &array(const Json &rows) {
    require(rows.is_array(), "expected an array");
    return rows;
}

string name(const Json &row, const char *key) {
    const auto &value = row.at(key);
    require(value.is_string() && !value.get_ref<const string &>().empty(), "missing market identifier");
    return value.get<string>();
}

Millis timestamp(const Json &value) {
    const string text = scalar(value);
    Millis ms{};
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, ms);
    require(parsed.ptr == end && parsed.ec == std::errc{} && ms > 0, "invalid millisecond timestamp");
    return ms;
}

// A bad row can hide a requested listing, so preserve healthy rows but mark discovery incomplete.
template <class Decode> Catalog catalog_rows(const Json &rows, Decode decode) {
    Catalog result;
    std::set<string> ids;
    std::size_t invalid = 0;
    for (const auto &row : array(rows)) {
        try {
            auto market = decode(row);
            if (!ids.insert(market.id).second) {
                // Duplicates may disagree on tradability. Invalidate the catalog on this ambiguity.
                throw std::logic_error("duplicate market identifier");
            }
            result.markets.push_back(std::move(market));
        } catch (const Json::exception &) {
            ++invalid;
        } catch (const std::runtime_error &) {
            ++invalid;
        }
    }
    if (invalid || result.markets.empty()) {
        result.complete = false;
        result.issues.push_back(rows.empty() ? "empty market catalog"
                                             : "invalid catalog rows: " + std::to_string(invalid));
    }
    return result;
}

Json named_levels(const Json &rows, const char *price, const char *qty) {
    Json levels = Json::array();
    for (const auto &row : array(rows)) {
        levels.push_back({scalar(row.at(price)), scalar(row.at(qty))});
    }
    return levels;
}

std::size_t trim_upbit_padding(Json &levels, const char *side) {
    std::size_t padding = 0;
    for (std::size_t i = 0; i < levels.size(); ++i) {
        const auto &level = levels[i];
        const auto price = parse_decimal(scalar(level[0]));
        const auto size = parse_decimal(scalar(level[1]));
        if (price == 0 && size == 0) {
            ++padding;
            continue;
        }
        if (price > 0 && size > 0 && padding == 0)
            continue;
        const auto location = string("Upbit ") + side + " level " + std::to_string(i + 1);
        if (price <= 0 || size <= 0)
            throw std::invalid_argument(location + " has nonpositive " + (price <= 0 ? "price" : "size"));
        throw std::invalid_argument(location + " follows a zero-padded level");
    }
    // Upbit's paired depth can exhaust one side before the other. Only an
    // uninterrupted suffix of zero price and zero quantity is empty padding.
    levels.erase(levels.end() - static_cast<Json::difference_type>(padding), levels.end());
    return padding;
}

template <class Decode> Json tape_rows(const Json &rows, int count, Decode decode) {
    require(count >= 0, "invalid tape count");
    Json trades = Json::array();
    for (const auto &row : array(rows))
        trades.push_back(decode(row));
    std::stable_sort(trades.begin(), trades.end(), [](const Json &a, const Json &b) {
        return a.at("time_ms").get<Millis>() > b.at("time_ms").get<Millis>();
    });
    if (trades.size() > static_cast<std::size_t>(count))
        trades.erase(trades.begin() + count, trades.end());
    return trades;
}

Json trade(const Json &row, const char *id, const char *price, const char *qty, Millis ms, Json side) {
    return {{"id", scalar(row.at(id))},
            {"time_ms", ms},
            {"price", scalar(row.at(price))},
            {"amount", scalar(row.at(qty))},
            {"side", std::move(side)}};
}

Adapter quotation_api(const string &venue, const string &host, const string &docs) {
    const bool upbit = venue == "upbit";
    return {venue,
            venue,
            docs,
            [host, upbit](const Get &get) {
                const string query = upbit ? "?is_details=true" : "?isDetails=true";
                auto r = get(host + "/v1/market/all" + query);
                return catalog_rows(r.body, [](const Json &row) {
                    const string id = name(row, "market");
                    const auto pos = id.find('-');
                    require(pos != string::npos && pos != 0 && pos + 1 < id.size() &&
                                id.find('-', pos + 1) == string::npos,
                            "invalid quotation pair");
                    Json details = {{"taker_status", "unknown"}};
                    for (const auto *key : {"market_event", "market_warning"})
                        if (row.contains(key))
                            details[key] = row.at(key);
                    return Market{id,    id.substr(pos + 1), id.substr(0, pos), "spot",
                                  false, std::move(details)};
                });
            },
            [host, upbit](const Get &get, const Market &market) {
                auto r = get(host + "/v1/orderbook?markets=" + escape(market.id));
                require(array(r.body).size() == 1, "expected exactly one requested book");
                const auto &data = r.body.at(0);
                require(data.at("market") == market.id, "wrong order book market");
                if (upbit && market.quote == "KRW") {
                    require(scalar(data.at("level")) == "0", "grouped Upbit book");
                }
                const auto &units = data.at("orderbook_units");
                auto bids = named_levels(units, "bid_price", "bid_size");
                auto asks = named_levels(units, "ask_price", "ask_size");
                const auto padded_bids = upbit ? trim_upbit_padding(bids, "bid") : 0;
                const auto padded_asks = upbit ? trim_upbit_padding(asks, "ask") : 0;
                auto ms = timestamp(data.at("timestamp"));
                auto book = make_book(std::move(r), std::move(bids), std::move(asks), ms);
                book.zero_padded_bids = padded_bids;
                book.zero_padded_asks = padded_asks;
                return book;
            },
            [host](const Get &get, const Market &market, int count) {
                auto r = get(host + "/v1/trades/ticks?market=" + escape(market.id) +
                             "&count=" + std::to_string(std::min(count, 500)));
                return tape_rows(r.body, count, [&](const Json &row) {
                    require(row.at("market") == market.id, "wrong tape market");
                    Json side;
                    if (row.at("ask_bid") == "ASK")
                        side = "sell";
                    if (row.at("ask_bid") == "BID")
                        side = "buy";
                    return trade(row, "sequential_id", "trade_price", "trade_volume",
                                 timestamp(row.at("timestamp")), side);
                });
            }};
}

void coinone_ok(const Json &body) {
    require(body.at("result") == "success" && body.at("error_code") == "0", "Coinone API error");
}

void coinone_pair(const Json &data, const Market &market) {
    coinone_ok(data);
    require(data.at("target_currency") == market.base && data.at("quote_currency") == market.quote,
            "wrong Coinone market");
}

Adapter coinone() {
    return {"coinone",
            "coinone",
            "https://docs.coinone.co.kr/reference/markets",
            [](const Get &get) {
                auto r = get(coinone_api + "markets/KRW");
                coinone_ok(r.body);
                return catalog_rows(r.body.at("markets"), [](const Json &row) {
                    auto base = name(row, "target_currency");
                    auto quote = name(row, "quote_currency");
                    require(quote == "KRW", "wrong quote in KRW catalog");
                    bool allowed = row.contains("trade_status") && row.at("trade_status") == 1 &&
                                   row.contains("maintenance_status") && row.at("maintenance_status") == 0 &&
                                   row.contains("order_types") && row.at("order_types").is_array() &&
                                   std::find(row.at("order_types").begin(), row.at("order_types").end(),
                                             "market") != row.at("order_types").end();
                    Json details = Json::object();
                    for (const auto *key : {"trade_status", "maintenance_status", "order_types"})
                        if (row.contains(key))
                            details[key] = row.at(key);
                    for (auto [key, normalized] : {std::pair{"qty_unit", "size_step"},
                                                   {"min_qty", "min_size"},
                                                   {"max_qty", "max_size"},
                                                   {"min_order_amount", "min_notional"},
                                                   {"max_order_amount", "max_notional"}})
                        if (row.contains(key))
                            details[normalized] = row.at(key);
                    return Market{quote + "/" + base, base, quote, "spot", allowed, std::move(details)};
                });
            },
            [](const Get &get, const Market &market) {
                auto r = get(coinone_api + "orderbook/" + escape(market.quote) + "/" + escape(market.base) +
                             "?size=16&order_book_unit=0.0");
                const auto &data = r.body;
                coinone_pair(data, market);
                require(data.at("order_book_unit") == "0.0", "grouped Coinone book");
                auto bids = named_levels(data.at("bids"), "price", "qty");
                auto asks = named_levels(data.at("asks"), "price", "qty");
                auto ms = timestamp(data.at("timestamp"));
                return make_book(std::move(r), std::move(bids), std::move(asks), ms);
            },
            [](const Get &get, const Market &market, int count) {
                constexpr int sizes[] = {10, 50, 100, 150, 200, 500, 1000, 2000};
                auto size = std::lower_bound(std::begin(sizes), std::end(sizes), count);
                int limit = size == std::end(sizes) ? sizes[7] : *size;
                auto r = get(coinone_api + "trades/" + escape(market.quote) + "/" + escape(market.base) +
                             "?size=" + std::to_string(limit));
                coinone_pair(r.body, market);
                return tape_rows(r.body.at("transactions"), count, [](const Json &row) {
                    // The field name and the REST reference's side description use different conventions.
                    // Expose the original observation without assuming which side took liquidity.
                    auto value = trade(row, "id", "price", "qty", timestamp(row.at("timestamp")), nullptr);
                    if (row.contains("is_seller_maker"))
                        value["is_seller_maker"] = row.at("is_seller_maker");
                    return value;
                });
            }};
}

const Json &digitalx_data(const Response &r) {
    require(r.body.at("success") == true, "Digital X API error");
    return r.body.at("data");
}

Adapter digitalx() {
    return {"digitalx",
            "digitalx",
            "https://docs.digitalx.miraeasset.com/index.html",
            [](const Get &get) {
                auto r = get(digitalx_api + "currencyPairs");
                return catalog_rows(digitalx_data(r), [](const Json &row) {
                    auto id = name(row, "symbol");
                    auto base = name(row, "baseCurrency");
                    auto quote = name(row, "quoteCurrency");
                    require(id == base + "_" + quote, "inconsistent Digital X pair");
                    Json details = {{"base_id", base}, {"quote_id", quote}};
                    if (row.contains("status"))
                        details["status"] = row.at("status");
                    if (row.contains("minOrderValue"))
                        details["min_notional"] = row.at("minOrderValue");
                    if (row.contains("maxOrderValue"))
                        details["max_notional"] = row.at("maxOrderValue");
                    // A launched market may accept only sell-limit orders just after listing.
                    details["taker_status"] =
                        details.value("status", "") == "stopped" ? "disabled" : "unknown";
                    return Market{id, upper(base), upper(quote), "spot", false, std::move(details)};
                });
            },
            [](const Get &get, const Market &market) {
                auto r = get(digitalx_api + "orderbook?symbol=" + escape(market.id));
                const auto &data = digitalx_data(r);
                auto bids = named_levels(data.at("bids"), "price", "qty");
                auto asks = named_levels(data.at("asks"), "price", "qty");
                auto ms = timestamp(data.at("timestamp"));
                return make_book(std::move(r), std::move(bids), std::move(asks), ms);
            },
            [](const Get &get, const Market &market, int count) {
                auto r = get(digitalx_api + "trades?symbol=" + escape(market.id) +
                             "&limit=" + std::to_string(std::min(count, 500)));
                return tape_rows(digitalx_data(r), count, [](const Json &row) {
                    auto side = row.at("isBuyerTaker").get<bool>() ? "buy" : "sell";
                    return trade(row, "tradeId", "price", "qty", timestamp(row.at("timestamp")), side);
                });
            }};
}

Json gopax_levels(const Json &rows) {
    Json levels = Json::array();
    for (const auto &row : array(rows)) {
        // [entry sequence, price, base size, (optional) entry update time]
        require(row.is_array() && row.size() >= 3, "invalid GOPAX entry");
        levels.push_back({scalar(row.at(1)), scalar(row.at(2))});
    }
    return levels;
}

Adapter gopax() {
    return {"gopax",
            "gopax",
            "https://gopax.github.io/API/index.en.html",
            [](const Get &get) {
                auto r = get(gopax_api);
                return catalog_rows(r.body, [](const Json &row) {
                    auto base = name(row, "baseAsset");
                    auto quote = name(row, "quoteAsset");
                    auto id = name(row, "name");
                    require(id == base + "-" + quote, "inconsistent GOPAX pair");
                    return Market{id, base, quote, "spot", false, {{"taker_status", "unknown"}}};
                });
            },
            [](const Get &get, const Market &market) {
                auto r = get(gopax_api + "/" + escape(market.id) + "/book?level=2");
                auto bids = gopax_levels(r.body.at("bid"));
                auto asks = gopax_levels(r.body.at("ask"));
                return make_book(std::move(r), std::move(bids), std::move(asks));
            },
            [](const Get &get, const Market &market, int count) {
                auto r = get(gopax_api + "/" + escape(market.id) +
                             "/trades?limit=" + std::to_string(std::min(count, 100)));
                return tape_rows(r.body, count, [](const Json &row) {
                    Json side;
                    if (row.at("side") == "buy" || row.at("side") == "sell")
                        side = row.at("side");
                    return trade(row, "id", "price", "amount", iso_ms(name(row, "time")), side);
                });
            }};
}
} // namespace

std::vector<Adapter> korean() {
    return {quotation_api("upbit", "https://api.upbit.com",
                          "https://docs.upbit.com/kr/reference/list-trading-pairs"),
            quotation_api("bithumb", "https://api.bithumb.com",
                          "https://apidocs.bithumb.com/reference/거래-대상-목록-조회"),
            coinone(), digitalx(), gopax()};
}
} // namespace arb
