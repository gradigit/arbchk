// Additional public spot and swap protocols. All prices retain their wire text.
#include "arb/api.hpp"
#include <algorithm>
#include <charconv>
#include <stdexcept>
#include <unordered_map>

namespace arb::extra_c_secondary_detail {

constexpr auto woo_api = "https://api.woox.io/v3/public/";
constexpr auto lbank_api = "https://openapi.lbank.com/api/v3/market/";
constexpr auto toobit_api = "https://api.toobit.com/";

const Json &array(const Json &value) {
    if (!value.is_array())
        throw std::runtime_error("expected array");
    return value;
}

const Json &data(const Response &r, int code) {
    if (r.body.at("code") != code)
        throw std::runtime_error("venue returned error");
    return r.body.at("data");
}

const Json &woo_data(const Response &r) {
    if (r.body.at("success") != true)
        throw std::runtime_error("WOO X returned error");
    return r.body.at("data");
}

Millis timestamp(const Json &field) {
    const auto raw = scalar(field);
    Millis n = 0;
    const auto result = std::from_chars(raw.data(), raw.data() + raw.size(), n);
    if (result.ec != std::errc() || result.ptr != raw.data() + raw.size() || n <= 0)
        throw std::runtime_error("invalid millisecond timestamp");
    return n;
}

void expect_symbol(const Json &obj, const Market &m) {
    if (obj.at("symbol") != m.id)
        throw std::runtime_error("response symbol mismatch");
}

Json price_qty(const Json &levels) {
    Json out = Json::array();
    for (const auto &row : array(levels))
        out.push_back({scalar(row.at("price")), scalar(row.at("quantity"))});
    return out;
}

Book object_book(Response &r, const Json &obj, Millis ts) {
    auto bids = price_qty(obj.at("bids"));
    auto asks = price_qty(obj.at("asks"));
    return make_book(std::move(r), std::move(bids), std::move(asks), ts);
}

Book array_book(Response &r, const Json &obj, const char *bid, const char *ask, Millis ts) {
    auto bids = pair_levels(array(obj.at(bid)));
    auto asks = pair_levels(array(obj.at(ask)));
    return make_book(std::move(r), std::move(bids), std::move(asks), ts);
}

Json maker_side(const Json &row, const char *key) {
    if (!row.contains(key) || !row.at(key).is_boolean())
        return nullptr;
    return row.at(key) == true ? "sell" : "buy";
}

Json trade(const Json &row, const char *time, const char *price, const char *qty, Json id, Json side) {
    return {{"id", std::move(id)},
            {"time_ms", timestamp(row.at(time))},
            {"price", scalar(row.at(price))},
            {"amount", scalar(row.at(qty))},
            {"side", std::move(side)}};
}

Json latest(Json result, int limit) {
    std::stable_sort(result.begin(), result.end(),
                     [](const auto &a, const auto &b) { return a.at("time_ms") > b.at("time_ms"); });
    if (result.size() > static_cast<std::size_t>(limit))
        result.erase(result.begin() + limit, result.end());
    return result;
}

void constraint(Json &details, const char *name, const Json &row, const char *field) {
    if (!row.contains(field) || row.at(field).is_null())
        return;
    auto value = scalar(row.at(field));
    // Several venues return "0" (or "0.000") for an unset min or max.
    if (value == "0" ||
        (value.starts_with("0.") && value.size() > 2 && value.find_first_not_of('0', 2) == string::npos))
        return;
    details[name] = std::move(value);
}

template <class Map> void read_catalog(Catalog &result, const Json &rows, const string &section, Map parse) {
    if (array(rows).empty()) {
        result.complete = false;
        result.issues.push_back("empty " + section + " catalog");
        return;
    }
    std::size_t malformed = 0;
    std::unordered_map<string, std::size_t> counts;
    for (const auto &row : rows) {
        if (row.contains("symbol") && row.at("symbol").is_string())
            ++counts[row.at("symbol").get_ref<const string &>()];
    }
    for (const auto &row : rows) {
        try {
            Market m = parse(row);
            if (m.id.empty() || m.base.empty() || m.quote.empty() || counts.at(m.id) != 1)
                throw std::runtime_error("missing or duplicate market identifier");
            result.markets.push_back(std::move(m));
        } catch (const std::exception &) {
            ++malformed;
        }
    }
    if (malformed) {
        result.complete = false;
        result.issues.push_back(std::to_string(malformed) + " malformed " + section + " products");
    }
}

Adapter woox() {
    return {
        "woox",
        "woox",
        "https://developer.woox.io/api-reference/endpoint/public_data/instruments",
        [](const Get &get) {
            const auto system = get(string(woo_api) + "systemInfo");
            bool online = woo_data(system).at("status") == 0;
            const auto r = get(string(woo_api) + "instruments");
            Catalog result;
            read_catalog(result, woo_data(r).at("rows"), "WOO X", [online](const Json &row) {
                string id = row.at("symbol"), base = row.at("baseAsset"), quote = row.at("quoteAsset");
                bool spot = id.starts_with("SPOT_");
                if (!spot && !id.starts_with("PERP_"))
                    throw std::runtime_error("unknown WOO product");
                if (id != (spot ? "SPOT_" : "PERP_") + base + "_" + quote)
                    throw std::runtime_error("inconsistent WOO product");
                bool tradable = online && row.value("status", string{}) == "TRADING" &&
                                row.value("orderMode", string{}) == "NORMAL" &&
                                row.value("baseAssetMultiplier", Json{}) == 1;
                Json details = {{"baseId", base},
                                {"quoteId", quote},
                                {"status", row.value("status", string{})},
                                {"orderMode", row.value("orderMode", string{})},
                                {"system_online", online},
                                {"tape_scope", "venue prints within the last 100–1000 mixed-source trades"},
                                {"baseAssetMultiplier", row.value("baseAssetMultiplier", Json{})}};
                if (!spot)
                    details["settle"] = "USDT"; // WOO instruments API lists USDT perpetuals.
                constraint(details, "min_size", row, "baseMin");
                constraint(details, "max_size", row, "baseMax");
                constraint(details, "size_step", row, "baseTick");
                constraint(details, "min_notional", row, "minNotional");
                return Market{id,       upper(base),       upper(quote), spot ? "spot" : "swap",
                              tradable, std::move(details)};
            });
            return result;
        },
        [](const Get &get, const Market &m) {
            auto r = get(string(woo_api) + "orderbook?symbol=" + escape(m.id) + "&maxLevel=50&rpi=false");
            return object_book(r, woo_data(r), timestamp(r.body.at("timestamp")));
        },
        [](const Get &get, const Market &m, int limit) {
            if (limit <= 0)
                return Json::array();
            // The endpoint mixes external and venue prints and has no source filter.
            // A short window can miss native trades even on active markets.
            const auto r = get(string(woo_api) + "marketTrades?symbol=" + escape(m.id) +
                               "&limit=" + std::to_string(std::clamp(limit, 100, 1000)));
            auto out = Json::array();
            for (const auto &row : array(woo_data(r).at("rows"))) {
                expect_symbol(row, m);
                if (row.at("source") != 1)
                    continue; // 0 is an external, aggregated print.
                auto t =
                    trade(row, "executedTimestamp", "executedPrice", "executedQuantity", nullptr, nullptr);
                t["venue_side"] = row.value("side", Json{}); // API does not define maker/taker orientation.
                out.push_back(std::move(t));
            }
            return latest(std::move(out), limit);
        }};
}

Adapter lbank(string category) {
    const bool spot = category == "spot";
    return {
        spot ? "lbank" : "lbanklinear",
        "lbank",
        "https://www.lbank.info/apidocs/api-reference/market-data/",
        [category, spot](const Get &get) {
            const auto r = get.post(string(lbank_api) + "symbols", {{"category", category}});
            Catalog result;
            read_catalog(result, data(r, 200).at("list"), category, [&](const Json &row) {
                if (row.at("category") != category)
                    throw std::runtime_error("wrong LBank category");
                string base = row.at("baseCoin"), quote = row.at("quoteCoin");
                if (spot && row.at("symbol") != base + "_" + quote)
                    throw std::runtime_error("inconsistent LBank pair");
                bool enabled = row.value("status", string{}) == "online" && row.value("state", Json{}) == 1;
                Json details = {{"baseId", base},
                                {"quoteId", quote},
                                {"category", category},
                                {"status", row.value("status", string{})},
                                {"state", row.value("state", Json{})}};
                for (const char *key :
                     {"takerFeeRate", "pricePrecision", "quantityPrecision", "minOrderAmount", "minOrderQty"})
                    if (row.contains(key))
                        details[key] = row.at(key);
                constraint(details, "min_size", row, "minOrderQty");
                constraint(details, "max_size", row, "maxOrderQty");
                constraint(details, "size_step", row, "quantityPrecision");
                constraint(details, "min_notional", row, "minOrderAmount");
                constraint(details, "max_notional", row, "maxOrderAmount");
                return Market{row.at("symbol").get<string>(), upper(base), upper(quote),
                              spot ? "spot" : "swap",         enabled,     std::move(details)};
            });
            return result;
        },
        [category](const Get &get, const Market &m) {
            auto r = get.post(string(lbank_api) + "depth",
                              {{"category", category}, {"symbol", m.id}, {"depth", 50}});
            const auto &book = data(r, 200);
            expect_symbol(book, m);
            return object_book(r, book, timestamp(book.at("snapshotTime")));
        },
        [category](const Get &get, const Market &m, int limit) {
            if (limit <= 0)
                return Json::array();
            const auto r =
                get.post(string(lbank_api) + "trades",
                         {{"category", category}, {"symbol", m.id}, {"limit", std::clamp(limit, 1, 100)}});
            auto out = Json::array();
            for (const auto &row : array(data(r, 200).at("list"))) {
                auto id = row.value("execId", string{});
                auto t = trade(row, "ts", "price", "size", id.empty() ? Json(nullptr) : Json(id), nullptr);
                t["venue_side"] = row.value("side", Json{}); // native side; orientation unspecified
                out.push_back(std::move(t));
            }
            return latest(std::move(out), limit);
        }};
}

bool toobit_market_orders(const Json &row) {
    bool market_filter = false, open_filter = false;
    for (const auto &filter : array(row.at("filters"))) {
        const string type = filter.at("filterType");
        if (type == "MARKET_TRADING")
            market_filter = true;
        if (type == "OPEN_QUOTE") {
            // Conservative during scheduled opening restrictions.
            if (filter.value("noAllowMarketStartTime", string{}) != "0" ||
                filter.value("noAllowMarketEndTime", string{}) != "0")
                return false;
            open_filter = true;
        }
    }
    return market_filter && open_filter;
}

Adapter toobit() {
    return {"toobit",
            "toobit",
            "https://api-docs.toobit.com/api/spot-market-data",
            [](const Get &get) {
                const auto r = get(string(toobit_api) + "api/v1/exchangeInfo");
                if (r.body.contains("code"))
                    throw std::runtime_error("Toobit catalog error");
                Catalog result;
                // Both sections use one quote endpoint. Count even malformed rows so
                // another section cannot make an ambiguous symbol appear usable.
                std::unordered_map<string, int> raw_ids;
                for (const char *section : {"symbols", "contracts"}) {
                    if (!r.body.contains(section) || !r.body.at(section).is_array())
                        continue;
                    for (const auto &row : r.body.at(section))
                        if (row.contains("symbol") && row.at("symbol").is_string())
                            ++raw_ids[row.at("symbol").get_ref<const string &>()];
                }
                for (const string section : {"symbols", "contracts"}) {
                    if (!r.body.contains(section) || !r.body.at(section).is_array()) {
                        result.complete = false;
                        result.issues.push_back("unavailable Toobit " + section);
                        continue;
                    }
                    const bool spot = section == "symbols";
                    read_catalog(result, r.body.at(section), section, [&](const Json &row) {
                        string base = row.at(spot ? "baseAsset" : "underlying"), quote = row.at("quoteAsset"),
                               id = row.at("symbol");
                        if (raw_ids.at(id) != 1 || (spot && id != base + quote))
                            throw std::runtime_error("ambiguous Toobit product");
                        if (!spot && !id.ends_with("-SWAP") && id.find("-SWAP-") == string::npos)
                            throw std::runtime_error("unknown Toobit contract");
                        bool enabled =
                            row.value("status", string{}) == "TRADING" && toobit_market_orders(row);
                        Json details = {{"baseId", row.at("baseAsset")},
                                        {"quoteId", quote},
                                        {"status", row.value("status", string{})}};
                        if (spot) {
                            details["isAggregate"] = row.value("isAggregate", Json{});
                            enabled &= details["isAggregate"] == false;
                            for (const auto &f : row.at("filters")) {
                                if (f.at("filterType") == "LOT_SIZE") {
                                    constraint(details, "min_size", f, "minQty");
                                    constraint(details, "max_size", f, "maxQty");
                                    constraint(details, "size_step", f, "stepSize");
                                } else if (f.at("filterType") == "MIN_NOTIONAL") {
                                    constraint(details, "min_notional", f, "minNotional");
                                } else if (f.at("filterType") == "TRADE_AMOUNT") {
                                    constraint(details, "max_notional", f, "maxAmount");
                                }
                            }
                        } else {
                            details["amount_unit"] = "contracts";
                            details["contractSize"] = scalar(row.at("contractMultiplier"));
                            details["settle"] = row.at("marginToken");
                            details["inverse"] = row.at("inverse").get<bool>();
                            enabled &= row.value("isRwa", true) == false &&
                                       row.value("closingStartTime", string{}) == "0" &&
                                       row.value("closingEndTime", string{}) == "0";
                        }
                        return Market{id,      upper(base),       upper(quote), spot ? "spot" : "swap",
                                      enabled, std::move(details)};
                    });
                }
                return result;
            },
            [](const Get &get, const Market &m) {
                auto r = get(string(toobit_api) + "quote/v1/depth?symbol=" + escape(m.id) + "&limit=50");
                if (r.body.contains("code"))
                    throw std::runtime_error("Toobit book error");
                return array_book(r, r.body, "b", "a", timestamp(r.body.at("t")));
            },
            [](const Get &get, const Market &m, int limit) {
                if (limit <= 0)
                    return Json::array();
                const auto r = get(string(toobit_api) + "quote/v1/trades?symbol=" + escape(m.id) +
                                   "&limit=" + std::to_string(std::clamp(limit, 1, 60)));
                auto out = Json::array();
                for (const auto &row : array(r.body))
                    out.push_back(trade(row, "t", "p", "q", nullptr, maker_side(row, "ibm")));
                return latest(std::move(out), limit);
            }};
}
} // namespace arb::extra_c_secondary_detail

namespace arb {
std::vector<Adapter> secondary_c() {
    using namespace extra_c_secondary_detail;
    return {woox(), lbank("spot"), lbank("linear"), toobit()};
}
} // namespace arb
