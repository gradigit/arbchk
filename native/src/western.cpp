#include "arb/api.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <set>
#include <stdexcept>

namespace arb {
namespace {

void remove_ambiguous(Catalog &catalog, const std::set<string> &ids) {
    if (!ids.empty())
        std::erase_if(catalog.markets, [&](const Market &m) { return ids.contains(m.id); });
}

#include "western_bitstamp.inc"
#include "western_coinbase.inc"

const string spot_api = "https://api.kraken.com/0/public/";
const string future_api = "https://futures.kraken.com/derivatives/api/v3/";

const Json &spot_result(const Json &reply) {
    const auto &errors = reply.at("error");
    if (!errors.is_array() || !errors.empty())
        throw std::runtime_error("Kraken API error");
    return reply.at("result");
}

const Json &future_result(const Json &reply, const char *field) {
    if (reply.at("result") != "success")
        throw std::runtime_error("Kraken Futures API error");
    return reply.at(field);
}

string symbol_field(const Json &row, const char *key) {
    auto value = row.at(key).get<string>();
    if (value.empty())
        throw std::invalid_argument("empty instrument identifier");
    return value;
}

string kraken_ticker(const string &native) {
    if (native == "XBT")
        return "BTC";
    if (native == "XDG")
        return "DOGE";
    return native;
}

void catalog_issue(Catalog &catalog, const string &reason) {
    catalog.complete = false;
    if (std::find(catalog.issues.begin(), catalog.issues.end(), reason) == catalog.issues.end())
        catalog.issues.push_back(reason);
}

void copy_fields(Json &target, const Json &row, std::initializer_list<const char *> keys) {
    for (const auto *key : keys)
        if (row.contains(key))
            target[key] = row.at(key);
}

Catalog kraken_spot_catalog(const Get &get) {
    const auto response = get(spot_api + "AssetPairs");
    const auto &pairs = spot_result(response.body);
    if (!pairs.is_object() || pairs.empty())
        throw std::runtime_error("empty or invalid Kraken pair catalog");
    Catalog catalog;
    string system_status;
    try {
        const auto system = get(spot_api + "SystemStatus");
        system_status = symbol_field(spot_result(system.body), "status");
    } catch (const std::exception &) {
        // Discovery remains conclusive; unknown system status closes the taker gate.
        catalog.issues.emplace_back("Kraken system status unavailable");
    }
    for (const auto &[id, row] : pairs.items()) {
        try {
            const auto name = symbol_field(row, "wsname");
            const auto slash = name.find('/');
            if (id.empty() || slash == string::npos || slash == 0 || slash + 1 == name.size() ||
                name.find('/', slash + 1) != string::npos)
                throw std::invalid_argument("invalid Kraken pair name");
            Market market{id, kraken_ticker(name.substr(0, slash)), kraken_ticker(name.substr(slash + 1)),
                          "spot"};
            market.details["base_id"] = symbol_field(row, "base");
            market.details["quote_id"] = symbol_field(row, "quote");
            market.details["system_status"] = system_status.empty() ? Json(nullptr) : Json(system_status);
            copy_fields(
                market.details, row,
                {"wsname", "status", "execution_venue", "lot_decimals", "ordermin", "costmin", "tick_size"});
            if (row.contains("ordermin"))
                market.details["min_size"] = scalar(row.at("ordermin"));
            if (row.contains("costmin"))
                market.details["min_notional"] = scalar(row.at("costmin"));
            if (row.contains("lot_decimals") && row.contains("lot_multiplier")) {
                const auto decimals = row.at("lot_decimals");
                const auto multiplier = row.at("lot_multiplier");
                if (!decimals.is_number_integer() || decimals < 0 || decimals > 64 ||
                    !multiplier.is_number_integer() || multiplier <= 0)
                    throw std::invalid_argument("invalid Kraken lot precision");
                market.details["size_step"] = scalar(multiplier) + "e-" + scalar(decimals);
            }
            market.tradable = system_status == "online" && row.value("status", string{}) == "online";
            catalog.markets.push_back(std::move(market));
        } catch (const std::exception &) {
            catalog_issue(catalog, "malformed Kraken pair");
        }
    }
    return catalog;
}

Book kraken_spot_book(const Get &get, const Market &market) {
    auto response = get(spot_api + "Depth?count=50&pair=" + escape(market.id));
    const auto &data = spot_result(response.body).at(market.id);
    auto bids = pair_levels(data.at("bids"));
    auto asks = pair_levels(data.at("asks"));
    // Each level's third field is its last change, not a snapshot generation time.
    return make_book(std::move(response), std::move(bids), std::move(asks));
}

Millis seconds_to_ms(const Json &wire) {
    const string value = scalar(wire);
    const auto point = value.find('.');
    const auto whole = value.substr(0, point);
    Millis seconds{};
    const auto [end, error] = std::from_chars(whole.data(), whole.data() + whole.size(), seconds);
    if (error != std::errc{} || end != whole.data() + whole.size() || seconds <= 0 ||
        seconds > (std::numeric_limits<Millis>::max() - 999) / 1000)
        throw std::invalid_argument("bad Kraken trade timestamp");
    Millis ms = seconds * 1000;
    if (point != string::npos) {
        auto fraction = value.substr(point + 1);
        if (fraction.empty() || fraction.find_first_not_of("0123456789") != string::npos)
            throw std::invalid_argument("bad Kraken trade timestamp fraction");
        fraction.resize(3, '0');
        ms += std::stoi(fraction);
    }
    return ms;
}

Json complete_tape(Json tape, int limit) {
    // Source precision can exceed milliseconds. Kraken spot supplies increasing trade
    // IDs and oldest-first results; its caller reverses before this stable sort.
    std::stable_sort(tape.begin(), tape.end(),
                     [](const auto &lhs, const auto &rhs) { return lhs.at("time_ms") > rhs.at("time_ms"); });
    if (tape.size() > static_cast<std::size_t>(limit))
        tape.erase(tape.begin() + limit, tape.end());
    return tape;
}

Json kraken_spot_trades(const Get &get, const Market &market, int limit) {
    if (limit <= 0)
        return Json::array();
    const auto response = get(spot_api + "Trades?pair=" + escape(market.id) +
                              "&count=" + std::to_string(std::min(limit, 1000)));
    const auto &trades = spot_result(response.body).at(market.id);
    if (!trades.is_array())
        throw std::runtime_error("invalid Kraken tape");
    Json tape = Json::array();
    for (auto it = trades.rbegin(); it != trades.rend(); ++it) {
        if (!it->is_array() || it->size() < 6)
            throw std::runtime_error("invalid Kraken trade row");
        const auto &side = it->at(3);
        tape.push_back({{"id", it->size() > 6 ? Json(scalar(it->at(6))) : Json(nullptr)},
                        {"time_ms", seconds_to_ms(it->at(2))},
                        {"price", scalar(it->at(0))},
                        {"amount", scalar(it->at(1))},
                        {"side", side == "b"   ? Json("buy")
                                 : side == "s" ? Json("sell")
                                               : Json(nullptr)}});
    }
    return complete_tape(std::move(tape), limit);
}

Catalog kraken_futures_catalog(const Get &get) {
    const auto response = get(future_api + "instruments");
    const auto &rows = future_result(response.body, "instruments");
    if (!rows.is_array() || rows.empty())
        throw std::runtime_error("empty or invalid Kraken Futures catalog");
    Catalog catalog;
    std::set<string> seen, ambiguous;
    for (const auto &row : rows) {
        try {
            const auto id = symbol_field(row, "symbol");
            if (!seen.insert(id).second) {
                ambiguous.insert(id);
                catalog_issue(catalog, "duplicate Kraken Futures instrument");
                continue;
            }
            const string format = symbol_field(row, "type");
            if (format == "options")
                continue;
            // Historical contracts can retain tradeable=true after expiry.
            if (row.value("isExpired", Json(nullptr)) == true)
                continue;
            if (format != "flexible_futures" && format != "futures_inverse" && format != "futures_vanilla")
                throw std::invalid_argument("unknown Kraken contract family");
            const bool perpetual = id.starts_with("PF_") || id.starts_with("PI_") || id.starts_with("PV_");
            const bool dated = id.starts_with("FF_") || id.starts_with("FI_") || id.starts_with("FV_");
            if (!perpetual && !dated)
                throw std::invalid_argument("unknown Kraken contract symbol");
            const auto base = symbol_field(row, "base");
            const auto quote = symbol_field(row, "quote");
            Market market{id, kraken_ticker(base), kraken_ticker(quote), perpetual ? "swap" : "future"};
            market.tradable = row.value("tradeable", false) && !row.value("isExpired", true) &&
                              !row.value("postOnly", true) && !row.value("suspended", true);
            market.details = {{"base_id", base},
                              {"quote_id", quote},
                              {"contract_type", format},
                              {"inverse", format == "futures_inverse"},
                              {"amount_unit", "contracts"}};
            copy_fields(market.details, row,
                        {"contractSize", "contractValueTradePrecision", "tickSize", "lastTradingTime",
                         "tradeable", "postOnly", "suspended", "isExpired", "tradfi", "isin"});
            catalog.markets.push_back(std::move(market));
        } catch (const std::exception &) {
            catalog_issue(catalog, "malformed or unsupported Kraken Futures instrument");
        }
    }
    remove_ambiguous(catalog, ambiguous);
    return catalog;
}

Book kraken_futures_book(const Get &get, const Market &market) {
    auto response = get(future_api + "orderbook?symbol=" + escape(market.id));
    const auto &book = future_result(response.body, "orderBook");
    auto bids = pair_levels(book.at("bids"));
    auto asks = pair_levels(book.at("asks"));
    // serverTime is the time of response, not a matching-engine snapshot timestamp.
    return make_book(std::move(response), std::move(bids), std::move(asks));
}

Json kraken_futures_trades(const Get &get, const Market &market, int limit) {
    if (limit <= 0)
        return Json::array();
    const auto response = get(future_api + "history?symbol=" + escape(market.id));
    const auto &history = future_result(response.body, "history");
    if (!history.is_array())
        throw std::runtime_error("invalid Kraken Futures tape");
    // The response can arrive oldest-first. Several fills may share one millisecond.
    struct Fill {
        Millis time_ms;
        string fraction;
        std::uint64_t sequence;
        const Json *row;
    };
    std::vector<Fill> fills;
    fills.reserve(history.size());
    for (const auto &row : history) {
        const auto time = symbol_field(row, "time");
        string fraction;
        if (const auto point = time.find('.'); point != string::npos) {
            const auto stop = time.find_first_not_of("0123456789", point + 1);
            fraction = time.substr(point + 1, stop - point - 1);
            while (!fraction.empty() && fraction.back() == '0')
                fraction.pop_back();
        }
        std::uint64_t sequence = 0;
        if (row.contains("sequence_id")) {
            const auto token = scalar(row.at("sequence_id"));
            const auto [end, err] = std::from_chars(token.data(), token.data() + token.size(), sequence);
            if (err != std::errc{} || end != token.data() + token.size())
                throw std::invalid_argument("bad Kraken Futures trade sequence");
        }
        fills.push_back({iso_ms(time), std::move(fraction), sequence, &row});
    }
    const auto count = std::min(fills.size(), static_cast<std::size_t>(limit));
    std::partial_sort(fills.begin(), fills.begin() + count, fills.end(), [](const Fill &a, const Fill &b) {
        if (a.time_ms != b.time_ms)
            return a.time_ms > b.time_ms;
        if (a.fraction != b.fraction)
            return a.fraction > b.fraction;
        return a.sequence > b.sequence;
    });
    Json tape = Json::array();
    for (std::size_t i = 0; i < count; ++i) {
        const auto &row = *fills[i].row;
        const auto side = row.at("side");
        // trade_id on this endpoint is a result-local counter; uid identifies the fill.
        tape.push_back({{"id", row.value("uid", Json(nullptr))},
                        {"time_ms", fills[i].time_ms},
                        {"price", scalar(row.at("price"))},
                        {"amount", scalar(row.at("size"))},
                        {"side", side == "buy" || side == "sell" ? side : Json(nullptr)}});
    }
    return tape;
}
} // namespace

std::vector<Adapter> western() {
    return {{"kraken", "kraken", "https://docs.kraken.com/api-reference/market-data/get-tradable-asset-pairs",
             kraken_spot_catalog, kraken_spot_book, kraken_spot_trades},
            {"krakenfutures", "kraken",
             "https://docs.kraken.com/api-reference/instrument-details/get-instruments",
             kraken_futures_catalog, kraken_futures_book, kraken_futures_trades},
            coinbase_adapter(),
            bitstamp_adapter()};
}
} // namespace arb
