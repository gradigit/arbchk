#include "arb/api.hpp"
#include "arb/binance_filters.hpp"
#include "arb/pricing.hpp"

#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace arb {
namespace {

void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

string field(const Json &row, const char *name) {
    const auto &v = row.at(name);
    check(v.is_string() && !v.get_ref<const string &>().empty(), "missing market identifier");
    return v.get<string>();
}

Millis milliseconds(const Json &value) {
    const auto s = scalar(value);
    Millis ms{};
    const auto [p, err] = std::from_chars(s.data(), s.data() + s.size(), ms);
    check(err == std::errc{} && p == s.data() + s.size() && ms > 0, "invalid millisecond timestamp");
    return ms;
}

Json attributes(const Json &row, std::initializer_list<const char *> keys) {
    Json details = Json::object();
    for (auto key : keys) {
        if (row.contains(key))
            details[key] = row.at(key);
    }
    return details;
}

template <class Parse> Catalog markets(const Json &rows, Parse parse) {
    check(rows.is_array() && !rows.empty(), "empty or invalid market catalog");
    Catalog out;
    size_t malformed = 0;
    std::set<string> seen, ambiguous;
    for (const auto &row : rows) {
        try {
            auto m = parse(row);
            if (!m)
                continue;
            if (!seen.insert(m->id).second) {
                ambiguous.insert(m->id);
                throw std::runtime_error("duplicate market id");
            }
            out.markets.push_back(std::move(*m));
        } catch (const std::exception &) {
            ++malformed;
        }
    }
    if (!ambiguous.empty()) {
        std::erase_if(out.markets, [&](const Market &m) { return ambiguous.contains(m.id); });
    }
    if (malformed) {
        out.complete = false;
        out.issues.push_back(std::to_string(malformed) + " malformed or duplicate catalog entries");
    }
    return out;
}

Json trade(const Json &id, const Json &time, const Json &price, const Json &qty, const Json &side) {
    const auto px = scalar(price), amount = scalar(qty);
    check(parse_decimal(px) > 0 && parse_decimal(amount) > 0, "invalid trade price or amount");
    Json taker = nullptr;
    if (side.is_string()) {
        const auto s = lower(side.get<string>());
        if (s == "buy" || s == "sell")
            taker = s;
    }
    return {{"id", id.is_null() ? Json(nullptr) : Json(scalar(id))},
            {"time_ms", milliseconds(time)},
            {"price", px},
            {"amount", amount},
            {"side", taker}};
}

template <class Parse> Json trades(const Json &rows, int limit, Parse parse) {
    check(rows.is_array(), "invalid trades array");
    Json out = Json::array();
    for (const auto &r : rows)
        out.push_back(parse(r));
    std::stable_sort(out.begin(), out.end(),
                     [](const Json &a, const Json &b) { return a.at("time_ms") > b.at("time_ms"); });
    if (limit >= 0 && out.size() > static_cast<size_t>(limit))
        out.erase(out.begin() + limit, out.end());
    return out;
}

Book pair_book(Response response) {
    auto bids = pair_levels(response.body.at("bids"));
    auto asks = pair_levels(response.body.at("asks"));
    return make_book(std::move(response), std::move(bids), std::move(asks));
}

// Bitrue and Binance.US publish the same spot depth and trades schema.
// The US venue additionally publishes an explicit spot permission per symbol.
Adapter binance_style(bool us) {
    const string id = us ? "binanceus" : "bitrue";
    const string url = us ? "https://api.binance.us/api/v3/" : "https://openapi.bitrue.com/api/v1/";
    const string docs =
        us ? "https://docs.binance.us/" : "https://github.com/Bitrue-exchange/Spot-official-api-docs";
    return {id,
            id,
            docs,
            [=](const Get &get) {
                const auto response = get(url + "exchangeInfo");
                return markets(response.body.at("symbols"), [=](const Json &row) -> std::optional<Market> {
                    const auto &types = row.at("orderTypes");
                    const bool enabled = types.is_array() &&
                                         std::find(types.begin(), types.end(), "MARKET") != types.end() &&
                                         row.value("status", "") == "TRADING" &&
                                         (!us || row.value("isSpotTradingAllowed", false));
                    auto details = attributes(row, {"baseAsset", "quoteAsset", "status", "orderTypes",
                                                    "isSpotTradingAllowed", "filters"});
                    details["amount_unit"] = "base";
                    if (row.contains("filters")) {
                        binance_constraints(details, row.at("filters"));
                        // Bitrue includes its minimum order value in LOT_SIZE.
                        if (!us) {
                            for (const auto &f : row.at("filters")) {
                                if (f.at("filterType") == "LOT_SIZE" && f.contains("minVal") &&
                                    parse_decimal(scalar(f.at("minVal"))) > 0) {
                                    details["min_notional"] = scalar(f.at("minVal"));
                                    details["notional_validation"] = "exchange_last_price";
                                }
                            }
                        }
                    }
                    return Market{field(row, "symbol"),
                                  upper(field(row, "baseAsset")),
                                  upper(field(row, "quoteAsset")),
                                  "spot",
                                  enabled,
                                  std::move(details)};
                });
            },
            [=](const Get &get, const Market &m) {
                return pair_book(get(url + "depth?symbol=" + escape(m.id) + "&limit=50"));
            },
            [=](const Get &get, const Market &m, int limit) {
                const auto r = get(url + "trades?symbol=" + escape(m.id) + "&limit=" + std::to_string(limit));
                return trades(r.body, limit, [](const Json &v) {
                    const auto &maker = v.at("isBuyerMaker");
                    check(maker.is_boolean(), "invalid maker flag");
                    return trade(v.at("id"), v.at("time"), v.at("price"), v.at("qty"),
                                 maker.get<bool>() ? "sell" : "buy");
                });
            }};
}

const Json &crypto_result(const Response &response) {
    check(response.body.at("code") == 0, "Crypto.com returned an error");
    return response.body.at("result");
}

Adapter crypto_com() {
    const string url = "https://api.crypto.com/exchange/v1/public/";
    return {"cryptocom",
            "cryptocom",
            "https://exchange-developer.crypto.com/exchange/v1/docs/api/rest-single-page/",
            [=](const Get &get) {
                const auto r = get(url + "get-instruments");
                return markets(crypto_result(r).at("data"), [](const Json &row) -> std::optional<Market> {
                    auto kind = field(row, "inst_type");
                    string type;
                    if (kind == "CCY_PAIR")
                        type = "spot";
                    else if (kind == "PERPETUAL_SWAP")
                        type = "swap";
                    else if (kind == "FUTURE")
                        type = "future";
                    else
                        return {};
                    auto details = attributes(row, {"base_ccy", "quote_ccy", "qty_tick_size",
                                                    "price_tick_size", "contract_size", "expiry_timestamp_ms",
                                                    "product_type", "underlying_symbol", "tradable"});
                    if (row.contains("qty_tick_size"))
                        details["size_step"] = scalar(row.at("qty_tick_size"));
                    details["amount_unit"] = type == "spot" ? "base" : "venue_contract_quantity";
                    if (row.at("quote_ccy") == "USD")
                        details["quote_settlement"] = "Crypto.com USD Bundle";
                    return Market{field(row, "symbol"),           upper(field(row, "base_ccy")),
                                  upper(field(row, "quote_ccy")), type,
                                  row.value("tradable", false),   std::move(details)};
                });
            },
            [=](const Get &get, const Market &m) {
                auto r = get(url + "get-book?instrument_name=" + escape(m.id) + "&depth=50");
                const auto &result = crypto_result(r);
                check(result.at("instrument_name") == m.id, "Crypto.com book symbol mismatch");
                const auto &data = result.at("data").at(0);
                auto bids = pair_levels(data.at("bids"));
                auto asks = pair_levels(data.at("asks"));
                auto ms = milliseconds(data.at("t"));
                return make_book(std::move(r), std::move(bids), std::move(asks), ms);
            },
            [=](const Get &get, const Market &m, int limit) {
                auto r = get(url + "get-trades?instrument_name=" + escape(m.id) +
                             "&count=" + std::to_string(limit));
                return trades(crypto_result(r).at("data"), limit, [&](const Json &v) {
                    check(v.at("i") == m.id, "Crypto.com trade symbol mismatch");
                    return trade(v.at("d"), v.at("t"), v.at("p"), v.at("q"), v.at("s"));
                });
            }};
}

Json gemini_levels(const Json &rows) {
    check(rows.is_array(), "invalid Gemini levels");
    auto out = Json::array();
    for (const auto &r : rows)
        out.push_back({scalar(r.at("price")), scalar(r.at("amount"))});
    return out;
}

Adapter gemini() {
    const string url = "https://api.gemini.com/v1/";
    return {
        "gemini",
        "gemini",
        "https://developer.gemini.com/trading/rest-api/market-data/get-symbol-details",
        [=](const Get &get) {
            const auto r = get(url + "symbols/details/all");
            return markets(r.body, [](const Json &row) -> std::optional<Market> {
                auto type = field(row, "product_type");
                if (type != "spot" && type != "swap" && type != "future")
                    return {};
                auto details = attributes(row, {"base_currency", "quote_currency", "status", "tick_size",
                                                "quote_increment", "min_order_size", "contract_type",
                                                "contract_price_currency", "wrap_enabled"});
                if (row.contains("min_order_size"))
                    details["min_size"] = scalar(row.at("min_order_size"));
                if (row.contains("tick_size"))
                    details["size_step"] = scalar(row.at("tick_size"));
                details["amount_unit"] = type == "spot" ? "base" : "venue_contract_quantity";
                if (type == "spot") {
                    const auto quote = field(row, "quote_currency");
                    if (quote == "USD" || quote == "USDC" || quote == "RLUSD" || quote == "GUSD")
                        details["book_program"] = "Gemini combined USD and stablecoin books where available";
                }
                return Market{field(row, "symbol"),
                              upper(field(row, "base_currency")),
                              upper(field(row, "quote_currency")),
                              type,
                              row.value("status", "") == "open",
                              std::move(details)};
            });
        },
        [=](const Get &get, const Market &m) {
            auto r = get(url + "book/" + escape(lower(m.id)) + "?limit_bids=50&limit_asks=50");
            auto bids = gemini_levels(r.body.at("bids"));
            auto asks = gemini_levels(r.body.at("asks"));
            // Gemini documents the per-level timestamp as a dummy value.
            return make_book(std::move(r), std::move(bids), std::move(asks));
        },
        [=](const Get &get, const Market &m, int limit) {
            auto r = get(url + "trades/" + escape(lower(m.id)) + "?limit_trades=" + std::to_string(limit));
            return trades(r.body, limit, [](const Json &v) {
                check(!v.value("broken", false), "received broken Gemini trade");
                return trade(v.at("tid"), v.at("timestampms"), v.at("price"), v.at("amount"), v.at("type"));
            });
        }};
}

std::pair<string, string> split_bitfinex(const string &id) {
    const auto colon = id.find(':');
    if (colon == string::npos) {
        check(id.size() == 6, "ambiguous Bitfinex pair");
        return {id.substr(0, 3), id.substr(3)};
    }
    check(colon > 0 && colon + 1 < id.size() && id.find(':', colon + 1) == string::npos,
          "invalid Bitfinex pair");
    return {id.substr(0, colon), id.substr(colon + 1)};
}

using Aliases = std::map<string, string>;

Aliases aliases(const Json &rows) {
    check(rows.is_array() && !rows.empty(), "invalid Bitfinex aliases");
    Aliases result;
    for (const auto &r : rows) {
        check(r.is_array() && r.size() == 2, "invalid Bitfinex alias row");
        auto [it, inserted] = result.emplace(r.at(0).get<string>(), r.at(1).get<string>());
        check(inserted || it->second == r.at(1).get_ref<const string &>(), "ambiguous Bitfinex alias");
    }
    return result;
}

string lookup(const Aliases &table, string key) {
    const auto it = table.find(key);
    return it == table.end() ? key : it->second;
}

struct SignedAmount {
    bool sell;
    string amount;
};

SignedAmount bitfinex_amount(const Json &value) {
    auto s = scalar(value);
    check(!s.empty(), "empty Bitfinex quantity");
    bool sell = s.front() == '-';
    if (sell)
        s.erase(0, 1);
    return {sell, std::move(s)};
}

Adapter bitfinex() {
    const string url = "https://api-pub.bitfinex.com/v2/";
    return {"bitfinex",
            "bitfinex",
            "https://docs.bitfinex.com/reference/rest-public-conf",
            [=](const Get &get) {
                const auto conf = get(url + "conf/pub:list:pair:exchange,pub:list:pair:futures,"
                                            "pub:map:currency:sym,pub:map:currency:undl,pub:info:pair");
                const auto &data = conf.body;
                check(data.is_array() && data.size() == 5, "invalid Bitfinex config");
                const auto symbols = aliases(data.at(2)), underlying = aliases(data.at(3));
                std::map<string, Json> limits;
                check(data.at(4).is_array(), "invalid Bitfinex trading pair info");
                for (const auto &entry : data.at(4)) {
                    const auto &info = entry.at(1);
                    limits.emplace(entry.at(0).get<string>(),
                                   Json{{"min_size", scalar(info.at(3))}, {"max_size", scalar(info.at(4))}});
                }
                // Public platform status is 1 for operable and 0 for maintenance.
                Json active = nullptr;
                try {
                    const auto status = get(url + "platform/status").body;
                    if (status == Json::array({1}))
                        active = true;
                    else if (status == Json::array({0}))
                        active = false;
                } catch (const std::exception &) { /* discovery remains useful during maintenance */
                }
                Catalog out;
                for (int i = 0; i < 2; ++i) {
                    auto part = markets(data.at(i), [&](const Json &raw) -> std::optional<Market> {
                        const auto pair = raw.get<string>();
                        auto [base, quote] = split_bitfinex(pair);
                        // Paper products have real-currency aliases; filter before normalization.
                        if (base.starts_with("TEST") || quote.starts_with("TEST"))
                            return {};
                        Json details = {{"baseId", base}, {"quoteId", quote}, {"platform_operable", active}};
                        details["amount_unit"] = i == 0 ? "base" : "venue_contract_quantity";
                        if (const auto it = limits.find(pair); it != limits.end())
                            details.update(it->second);
                        if (i == 1) {
                            auto resolve = [&](string &id, const char *evidence) {
                                if (underlying.contains(id))
                                    id = underlying.at(id);
                                else if (!symbols.contains(id) && id.size() > 2 && id.ends_with("F0")) {
                                    id.resize(id.size() - 2);
                                    details[evidence] = "derived_from_native_F0_identifier";
                                }
                            };
                            resolve(base, "base_basis");
                            resolve(quote, "quote_basis");
                        }
                        return Market{"t" + pair,
                                      upper(lookup(symbols, base)),
                                      upper(lookup(symbols, quote)),
                                      i == 0 ? "spot" : "swap",
                                      active == true,
                                      std::move(details)};
                    });
                    out.markets.insert(out.markets.end(), part.markets.begin(), part.markets.end());
                    out.issues.insert(out.issues.end(), part.issues.begin(), part.issues.end());
                    out.complete = out.complete && part.complete;
                }
                return out;
            },
            [=](const Get &get, const Market &m) {
                auto r = get(url + "book/" + escape(m.id) + "/P0?len=25");
                check(r.body.is_array(), "invalid Bitfinex book");
                Json bids = Json::array(), asks = Json::array();
                for (const auto &row : r.body) {
                    check(row.is_array() && row.size() == 3 && row.at(1).is_number_integer() && row.at(1) > 0,
                          "invalid Bitfinex aggregated book row");
                    auto qty = bitfinex_amount(row.at(2));
                    (qty.sell ? asks : bids).push_back({scalar(row.at(0)), qty.amount});
                }
                return make_book(std::move(r), std::move(bids), std::move(asks));
            },
            [=](const Get &get, const Market &m, int limit) {
                const auto r =
                    get(url + "trades/" + escape(m.id) + "/hist?sort=-1&limit=" + std::to_string(limit));
                return trades(r.body, limit, [](const Json &v) {
                    auto qty = bitfinex_amount(v.at(2));
                    return trade(v.at(0), v.at(1), v.at(3), qty.amount, qty.sell ? "sell" : "buy");
                });
            }};
}

} // namespace

std::vector<Adapter> extra_a() {
    return {crypto_com(), bitfinex(), gemini(), binance_style(true), binance_style(false)};
}
} // namespace arb
