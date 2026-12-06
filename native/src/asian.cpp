#include "arb/api.hpp"
#include "arb/pricing.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace arb {
namespace {
const string flyer_api = "https://api.bitflyer.com/v1/";
const string bank_api = "https://api.bitbank.cc/v1/spot/";
const string bank_public = "https://public.bitbank.cc/";
const string coincheck_api = "https://coincheck.com/api/";
const string gmo_api = "https://api.coin.z.com/public/v1/";

void require(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

std::pair<string, string> split_pair(const string &id) {
    const auto separator = id.find('_');
    require(separator != string::npos && separator > 0 && separator + 1 < id.size() &&
                id.find('_', separator + 1) == string::npos,
            "invalid market ID");
    return {upper(id.substr(0, separator)), upper(id.substr(separator + 1))};
}

bool flag(const Json &row, const char *field, bool expected) {
    const auto it = row.find(field);
    return it != row.end() && it->is_boolean() && it->get<bool>() == expected;
}

template <typename F> Catalog read_markets(const Json &rows, F parse) {
    Catalog out;
    require(rows.is_array(), "invalid catalog");
    if (rows.empty()) {
        out.complete = false;
        out.issues.push_back("empty market catalog");
    }
    std::size_t malformed = 0;
    for (const auto &row : rows) {
        try {
            out.markets.push_back(parse(row));
        } catch (const std::exception &) {
            ++malformed;
        }
    }
    if (malformed) {
        out.complete = false;
        out.issues.push_back("malformed market records: " + std::to_string(malformed));
    }
    return out;
}

Json object_levels(const Json &rows) {
    require(rows.is_array(), "invalid order book");
    Json levels = Json::array();
    for (const auto &row : rows)
        levels.push_back({scalar(row.at("price")), scalar(row.at("size"))});
    return levels;
}

Millis positive_ms(const Json &value) {
    require(value.is_number_integer(), "invalid millisecond timestamp");
    const auto ms = value.get<Millis>();
    require(ms > 0, "invalid millisecond timestamp");
    return ms;
}

// Use the venue's published side. Auction trades can carry an empty or null side.
Json trade(Json id, Millis time, const Json &price, const Json &amount, const Json &side) {
    const string normalized = side.is_string() ? lower(side.get<string>()) : "";
    return {{"id", std::move(id)},
            {"time_ms", time},
            {"price", scalar(price)},
            {"amount", scalar(amount)},
            {"side", normalized == "buy" || normalized == "sell" ? Json(normalized) : Json(nullptr)}};
}

template <typename F> Json tape(const Json &rows, int limit, F parse) {
    require(rows.is_array(), "invalid trade list");
    Json out = Json::array();
    for (const auto &row : rows)
        out.push_back(parse(row));
    std::stable_sort(out.begin(), out.end(),
                     [](const Json &a, const Json &b) { return a.at("time_ms") > b.at("time_ms"); });
    require(limit >= 0, "invalid tape limit");
    if (out.size() > static_cast<std::size_t>(limit))
        out.erase(out.begin() + limit, out.end());
    return out;
}

Adapter bitflyer() {
    return {"bitflyer",
            "bitflyer",
            "https://lightning.bitflyer.com/docs?lang=en",
            [](const Get &get) {
                Catalog result;
                std::map<string, std::size_t> seen;
                for (const auto &[region, suffix] :
                     std::vector<std::pair<string, string>>{{"JP", ""}, {"US", "/usa"}, {"EU", "/eu"}}) {
                    try {
                        auto catalog =
                            read_markets(get(flyer_api + "getmarkets" + suffix).body, [&](const Json &row) {
                                const string id = row.at("product_code");
                                const string kind = row.at("market_type");
                                const bool cfd = kind == "FX" && id.starts_with("FX_");
                                require(cfd || kind == "Spot", "unknown bitFlyer product type");
                                auto [base, quote] = split_pair(cfd ? id.substr(3) : id);
                                return Market{
                                    id,
                                    base,
                                    quote,
                                    cfd ? "cfd" : "spot",
                                    true,
                                    {{"market_type", kind},
                                     {"regions", Json::array({region})},
                                     {"taker_check_at_book", true},
                                     {"eligibility_basis", "board state verified when sampling depth"}}};
                            });
                        for (const auto &issue : catalog.issues)
                            result.issues.push_back(region + ": " + issue);
                        result.complete &= catalog.complete;
                        for (auto &m : catalog.markets) {
                            auto [it, fresh] = seen.emplace(m.id, result.markets.size());
                            if (fresh)
                                result.markets.push_back(std::move(m));
                            else {
                                auto &previous = result.markets.at(it->second);
                                require(previous.type == m.type, "conflicting bitFlyer product type");
                                auto &regions = previous.details.at("regions");
                                if (std::find(regions.begin(), regions.end(), region) == regions.end())
                                    regions.push_back(region);
                            }
                        }
                    } catch (const std::exception &e) {
                        result.complete = false;
                        result.issues.push_back(region + ": " + e.what());
                    }
                }
                return result;
            },
            [](const Get &get, const Market &m) {
                const string query = "?product_code=" + escape(m.id);
                const auto status = get(flyer_api + "getboardstate" + query).body;
                require(status.value("state", "") == "RUNNING" && status.value("health", "") == "NORMAL",
                        "bitFlyer book outside normal continuous trading");
                auto r = get(flyer_api + "getboard" + query);
                auto bids = object_levels(r.body.at("bids"));
                auto asks = object_levels(r.body.at("asks"));
                return make_book(std::move(r), std::move(bids), std::move(asks));
            },
            [](const Get &get, const Market &m, int limit) {
                const auto r = get(flyer_api + "getexecutions?product_code=" + escape(m.id) +
                                   "&count=" + std::to_string(limit));
                return tape(r.body, limit, [](const Json &row) {
                    string date = row.at("exec_date");
                    // bitFlyer specifies UTC and omits the timezone suffix in production.
                    if (date.find_first_of("Zz+-", 10) == string::npos)
                        date += "Z";
                    return trade(scalar(row.at("id")), iso_ms(date), row.at("price"), row.at("size"),
                                 row.at("side"));
                });
            }};
}

const Json &bank_data(const Response &r) {
    require(r.body.at("success") == 1, "bitbank API error");
    return r.body.at("data");
}

Adapter bitbank() {
    return {"bitbank",
            "bitbank",
            "https://github.com/bitbankinc/bitbank-api-docs",
            [](const Get &get) {
                const auto pairs = get(bank_api + "pairs");
                std::map<string, Json> statuses;
                string status_error;
                try {
                    const auto r = get(bank_api + "status");
                    const auto &rows = bank_data(r).at("statuses");
                    require(rows.is_array(), "invalid bitbank statuses");
                    for (const auto &row : rows)
                        statuses.emplace(row.at("pair").get<string>(), row);
                } catch (const std::exception &e) {
                    statuses.clear();
                    status_error = e.what();
                }
                auto out = read_markets(bank_data(pairs).at("pairs"), [&](const Json &row) {
                    string id = row.at("name");
                    auto [base, quote] = split_pair(id);
                    const string native_base = row.at("base_asset"), native_quote = row.at("quote_asset");
                    require(upper(native_base) == base && upper(native_quote) == quote,
                            "inconsistent bitbank assets");
                    if (base == "BCC")
                        base = "BCH"; // bitbank's native code for Bitcoin Cash
                    const auto it = statuses.find(id);
                    const bool normal = it != statuses.end() && it->second.value("status", "") == "NORMAL";
                    const bool tradable =
                        normal && flag(row, "is_enabled", true) && flag(row, "stop_order", false) &&
                        flag(row, "stop_order_and_cancel", false) && flag(row, "stop_market_order", false) &&
                        flag(row, "stop_buy_order", false) && flag(row, "stop_sell_order", false);
                    Json info = {{"base_id", native_base},
                                 {"quote_id", native_quote},
                                 {"status", it == statuses.end() ? Json(nullptr) : it->second.at("status")}};
                    if (tradable)
                        info["taker_check_at_book"] = true; // per-pair circuit breaker
                    // unit_amount is the pair minimum. During congestion /spot/status may
                    // raise the effective minimum. Quantity precision comes from amount_digits.
                    if (row.contains("unit_amount"))
                        info["min_size"] = scalar(row.at("unit_amount"));
                    if (it != statuses.end() && it->second.contains("min_amount")) {
                        auto dynamic_min = scalar(it->second.at("min_amount"));
                        if (!info.contains("min_size") ||
                            parse_decimal(dynamic_min) > parse_decimal(info.at("min_size")))
                            info["min_size"] = std::move(dynamic_min);
                    }
                    if (row.contains("amount_digits")) {
                        const auto &digits = row.at("amount_digits");
                        require(digits.is_number_integer() && digits >= 0 && digits <= 64,
                                "invalid bitbank amount_digits");
                        info["size_step"] = "1e-" + scalar(digits);
                    }
                    if (row.contains("market_max_amount"))
                        info["max_size"] = row.at("market_max_amount");
                    return Market{id, base, quote, "spot", tradable, std::move(info)};
                });
                if (!status_error.empty())
                    out.issues.push_back("trading status unavailable: " + status_error);
                return out;
            },
            [](const Get &get, const Market &m) {
                const string prefix = bank_public + escape(m.id) + "/";
                const auto state = get(prefix + "circuit_break_info");
                require(bank_data(state).at("mode") == "NONE", "bitbank circuit breaker or auction");
                auto r = get(prefix + "depth");
                const auto &d = bank_data(r);
                auto bids = pair_levels(d.at("bids")), asks = pair_levels(d.at("asks"));
                auto ts = positive_ms(d.at("timestamp"));
                return make_book(std::move(r), std::move(bids), std::move(asks), ts);
            },
            [](const Get &get, const Market &m, int limit) {
                const auto r = get(bank_public + escape(m.id) + "/transactions");
                return tape(bank_data(r).at("transactions"), limit, [](const Json &row) {
                    return trade(scalar(row.at("transaction_id")), positive_ms(row.at("executed_at")),
                                 row.at("price"), row.at("amount"), row.at("side"));
                });
            }};
}

Adapter coincheck() {
    return {"coincheck",
            "coincheck",
            "https://coincheck.com/documents/exchange/api",
            [](const Get &get) {
                auto r = get(coincheck_api + "exchange_status");
                return read_markets(r.body.at("exchange_status"), [](const Json &row) {
                    string id = row.at("pair");
                    auto [base, quote] = split_pair(id);
                    Json availability = row.value("availability", Json::object());
                    const bool open = row.value("status", "") == "available" &&
                                      flag(availability, "market_order", true) &&
                                      flag(availability, "order", true);
                    return Market{
                        id,    base,
                        quote, "spot",
                        open,  {{"availability", availability}, {"status", row.value("status", "unknown")}}};
                });
            },
            [](const Get &get, const Market &m) {
                auto r = get(coincheck_api + "order_books?pair=" + escape(m.id));
                auto bids = pair_levels(r.body.at("bids")), asks = pair_levels(r.body.at("asks"));
                return make_book(std::move(r), std::move(bids), std::move(asks));
            },
            [](const Get &get, const Market &m, int limit) {
                const auto r =
                    get(coincheck_api + "trades?pair=" + escape(m.id) + "&limit=" + std::to_string(limit));
                require(flag(r.body, "success", true), "Coincheck trade request failed");
                return tape(r.body.at("data"), limit, [&](const Json &row) {
                    require(row.at("pair") == m.id, "mismatched Coincheck trade pair");
                    return trade(scalar(row.at("id")), iso_ms(row.at("created_at")), row.at("rate"),
                                 row.at("amount"), row.at("order_type"));
                });
            }};
}

Response gmo_get(const Get &get, const string &path) {
    auto r = get(gmo_api + path);
    if (r.body.at("status") != 0 && r.body.contains("messages") && r.body["messages"].is_array()) {
        const auto &messages = r.body["messages"];
        const bool throttled = std::any_of(messages.begin(), messages.end(), [](const Json &msg) {
            return msg.is_object() && msg.value("message_code", "") == "ERR-5003";
        });
        if (throttled) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            r = get(gmo_api + path);
        }
    }
    require(r.body.at("status") == 0, "GMO API returned non-success status");
    return r;
}

Adapter gmocoin() {
    return {"gmocoin",
            "gmocoin",
            "https://api.coin.z.com/docs/en/",
            [](const Get &get) {
                const auto r = gmo_get(get, "symbols");
                bool open = false;
                string issue;
                try {
                    open = gmo_get(get, "status").body.at("data").at("status") == "OPEN";
                } catch (const std::exception &e) {
                    issue = e.what();
                }
                auto out = read_markets(r.body.at("data"), [&](const Json &row) {
                    const string id = row.at("symbol");
                    require(!id.empty(), "empty GMO symbol");
                    const bool leveraged = id.find('_') != string::npos;
                    auto [base, quote] = leveraged ? split_pair(id) : std::pair{upper(id), string("JPY")};
                    require(quote == "JPY", "unknown GMO quote");
                    Json info = {{"min_size", scalar(row.at("minOrderSize"))},
                                 {"max_size", scalar(row.at("maxOrderSize"))},
                                 {"size_step", scalar(row.at("sizeStep"))},
                                 {"price_tick", scalar(row.at("tickSize"))},
                                 {"native_type", leveraged ? "margin" : "spot"}};
                    return Market{id, base, quote, leveraged ? "margin" : "spot", open, std::move(info)};
                });
                if (!issue.empty())
                    out.issues.push_back("trading status unavailable: " + issue);
                return out;
            },
            [](const Get &get, const Market &m) {
                auto r = gmo_get(get, "orderbooks?symbol=" + escape(m.id));
                const auto &d = r.body.at("data");
                require(d.at("symbol") == m.id, "mismatched GMO book");
                auto bids = object_levels(d.at("bids")), asks = object_levels(d.at("asks"));
                // responsetime timestamps the HTTP response, not the book's last event.
                return make_book(std::move(r), std::move(bids), std::move(asks));
            },
            [](const Get &get, const Market &m, int limit) {
                const auto r =
                    gmo_get(get, "trades?symbol=" + escape(m.id) + "&page=1&count=" + std::to_string(limit));
                return tape(r.body.at("data").at("list"), limit, [](const Json &row) {
                    return trade(nullptr, iso_ms(row.at("timestamp")), row.at("price"), row.at("size"),
                                 row.at("side"));
                });
            }};
}
Response zaif_get(const Get &get, const string &path) {
    // The public API permits ten requests per second across its endpoints.
    using Clock = std::chrono::steady_clock;
    static std::mutex mutex;
    static Clock::time_point last_request;
    {
        std::lock_guard lock(mutex);
        std::this_thread::sleep_until(last_request + std::chrono::milliseconds(101));
        last_request = Clock::now();
    }
    return get("https://api.zaif.jp/api/1/" + path);
}

Adapter zaif() {
    return {"zaif",
            "zaif",
            "https://zaif-api-document.readthedocs.io/ja/latest/PublicAPI.html",
            [](const Get &get) {
                return read_markets(zaif_get(get, "currency_pairs/all").body, [](const Json &row) {
                    string id = row.at("currency_pair");
                    auto [base, quote] = split_pair(id);
                    require(upper(row.at("name").get<string>()) == base + "/" + quote,
                            "inconsistent Zaif pair name");
                    Json info = {{"base_id", id.substr(0, id.find('_'))},
                                 {"quote_id", id.substr(id.find('_') + 1)},
                                 {"eligibility_basis", "public_pair_without_trading_status"}};
                    for (auto [native, key] :
                         {std::pair{"item_unit_min", "min_size"}, std::pair{"item_unit_step", "size_step"},
                          std::pair{"aux_unit_step", "price_tick"}})
                        if (row.contains(native))
                            info[key] = scalar(row.at(native));
                    return Market{id, base, quote, "spot", false, std::move(info)};
                });
            },
            [](const Get &get, const Market &market) {
                auto r = zaif_get(get, "depth/" + escape(market.id));
                auto levels = [](const Json &side) {
                    require(side.is_array(), "invalid Zaif book side");
                    Json out = Json::array();
                    for (const auto &level : side) {
                        require(level.is_array() && level.size() >= 2, "invalid Zaif book level");
                        // Zaif specifies the first element as price and the final element as quantity.
                        out.push_back({scalar(level.front()), scalar(level.back())});
                    }
                    return out;
                };
                auto bids = levels(r.body.at("bids")), asks = levels(r.body.at("asks"));
                return make_book(std::move(r), std::move(bids), std::move(asks));
            },
            [](const Get &get, const Market &market, int limit) {
                const auto r = zaif_get(get, "trades/" + escape(market.id));
                return tape(r.body, limit, [&](const Json &row) {
                    require(row.at("currency_pair") == market.id, "mismatched Zaif trade pair");
                    const auto seconds = positive_ms(row.at("date"));
                    require(seconds <= std::numeric_limits<Millis>::max() / 1000, "invalid Zaif timestamp");
                    const string native_side = row.at("trade_type");
                    Json side = nullptr;
                    if (native_side == "ask")
                        side = "sell";
                    if (native_side == "bid")
                        side = "buy";
                    return trade(scalar(row.at("tid")), seconds * 1000, row.at("price"), row.at("amount"),
                                 side);
                });
            }};
}
const Json &okj_data(const Response &r) {
    require(r.body.at("code") == "0", "OKJ API returned non-success status");
    const auto &data = r.body.at("data");
    require(data.is_array(), "invalid OKJ data envelope");
    return data;
}

Millis okj_time(const Json &value) {
    const string token = value.get<string>();
    require(!token.empty() && token.find_first_not_of("0123456789") == string::npos,
            "invalid OKJ millisecond timestamp");
    const auto ms = std::stoll(token);
    require(ms > 0, "invalid OKJ millisecond timestamp");
    return ms;
}

Adapter okj() {
    const string root = "https://api.okj.com/api/v5/";
    return {
        "okj",
        "okj",
        "https://dev.okj.com/apidoc/v5/en/",
        [root](const Get &get) {
            const auto r = get(root + "public/instruments?instType=SPOT");
            return read_markets(okj_data(r), [&](const Json &row) {
                require(row.at("instType") == "SPOT", "unexpected OKJ instrument type");
                const string base = row.at("baseCcy"), quote = row.at("quoteCcy"), id = row.at("instId");
                require(!base.empty() && !quote.empty() && id == base + "-" + quote, "ambiguous OKJ symbol");
                const auto list_ms = okj_time(row.at("listTime"));
                const string auction = row.at("auctionEndTime"), end = row.at("expTime");
                const auto start_ms = auction.empty() ? list_ms : std::max(list_ms, okj_time(auction));
                const bool open = row.at("state") == "live" && row.at("ruleType") == "normal" &&
                                  start_ms <= r.received_ms && (end.empty() || okj_time(end) > r.received_ms);
                Json info = {{"state", row.at("state")},
                             {"rule_type", row.at("ruleType")},
                             {"continuous_from_ms", start_ms},
                             {"price_tick", scalar(row.at("tickSz"))},
                             {"min_size", scalar(row.at("minSz"))},
                             {"size_step", scalar(row.at("lotSz"))}};
                if (!end.empty())
                    info["delisting_ms"] = okj_time(end);
                // OKJ denominates its SPOT market-order ceiling in JPY.
                if (quote == "JPY" && !row.value("maxMktAmt", "").empty())
                    info["max_notional"] = scalar(row.at("maxMktAmt"));
                return Market{id, base, quote, "spot", open, std::move(info)};
            });
        },
        [root](const Get &get, const Market &m) {
            auto r = get(root + "market/books?instId=" + escape(m.id) + "&sz=50");
            const auto &rows = okj_data(r);
            require(rows.size() == 1, "expected one OKJ book");
            const auto &row = rows.front();
            auto bids = pair_levels(row.at("bids")), asks = pair_levels(row.at("asks"));
            const auto ts = okj_time(row.at("ts"));
            return make_book(std::move(r), std::move(bids), std::move(asks), ts);
        },
        [root](const Get &get, const Market &m, int limit) {
            if (limit <= 0)
                return Json::array();
            const int count = std::min(limit, 500);
            const auto r =
                get(root + "market/trades?instId=" + escape(m.id) + "&limit=" + std::to_string(count));
            return tape(okj_data(r), count, [&](const Json &row) {
                require(row.at("instId") == m.id, "mismatched OKJ trade pair");
                return trade(scalar(row.at("tradeId")), okj_time(row.at("ts")), row.at("px"), row.at("sz"),
                             row.at("side"));
            });
        }};
}
} // namespace

std::vector<Adapter> asian() {
    return {bitflyer(), bitbank(), coincheck(), gmocoin(), zaif(), okj()};
}
} // namespace arb
