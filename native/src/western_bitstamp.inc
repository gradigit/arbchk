// https://www.bitstamp.net/api/ (GetMarkets, GetOrderBook, GetTransactions)
static const string bs_root = "https://www.bitstamp.net/api/v2/";

static Millis bs_timestamp(const Json &value, bool microseconds) {
    const string token = scalar(value);
    Millis raw{};
    const auto end = token.data() + token.size();
    const auto parsed = std::from_chars(token.data(), end, raw);
    if (parsed.ec != std::errc{} || parsed.ptr != end || raw <= 0 || (microseconds && raw < 1000) ||
        (!microseconds && raw > std::numeric_limits<Millis>::max() / 1000)) {
        throw std::runtime_error("invalid Bitstamp timestamp");
    }
    return microseconds ? raw / 1000 : raw * 1000;
}

static Catalog bs_catalog(const Get &get) {
    const auto response = get(bs_root + "markets/");
    const auto &rows = response.body;
    Catalog result;
    if (!rows.is_array() || rows.empty()) {
        return {{}, false, {"invalid or empty Bitstamp market catalog"}};
    }
    std::set<string> seen, ambiguous;
    size_t malformed = 0;
    for (const auto &row : rows) {
        try {
            Market market;
            market.id = row.at("market_symbol").get<string>();
            if (!seen.insert(market.id).second) {
                ambiguous.insert(market.id);
                ++malformed;
                continue;
            }
            market.base = row.at("base_currency").get<string>();
            market.quote = row.at("counter_currency").get<string>();
            const auto type = row.at("market_type").get<string>();
            if (market.id.empty() || market.base.empty() || market.quote.empty() ||
                (type != "SPOT" && type != "PERPETUAL")) {
                ++malformed;
                continue;
            }
            market.type = type == "SPOT" ? "spot" : "swap";
            const auto enabled = [&](const char *field) {
                const auto it = row.find(field);
                return it != row.end() && *it == "Enabled";
            };
            market.tradable =
                enabled("trading") && enabled("matching") && enabled("instant_and_market_orders");
            // Native fields include base/quote precision, order minima and contract units.
            market.details = row;
            market.details["base_id"] = market.base;
            market.details["quote_id"] = market.quote;
            if (market.type == "swap") {
                market.details["contract_size_unit"] = market.base;
            } else {
                for (const auto &[native, canonical] : {std::pair{"minimum_order_value", "min_notional"},
                                                        {"maximum_order_value", "max_notional"},
                                                        {"minimum_order_amount", "min_size"},
                                                        {"maximum_order_amount", "max_size"}}) {
                    if (row.contains(native) && !row.at(native).is_null())
                        market.details[canonical] = scalar(row.at(native));
                }
                if (row.contains("base_decimals")) {
                    const auto &precision = row.at("base_decimals");
                    if (precision.is_number_integer() && precision >= 0 && precision <= 63) {
                        const int p = precision.get<int>();
                        market.details["size_step"] = p == 0 ? "1" : "0." + string(p - 1, '0') + "1";
                    } else {
                        market.tradable = false;
                    }
                }
            }
            result.markets.push_back(std::move(market));
        } catch (const Json::exception &) {
            ++malformed;
        } catch (const std::invalid_argument &) {
            ++malformed;
        }
    }
    if (malformed) {
        result.complete = false;
        result.issues.push_back("invalid, duplicate or unrecognized Bitstamp catalog rows: " +
                                std::to_string(malformed));
    }
    remove_ambiguous(result, ambiguous);
    return result;
}

static Book bs_book(const Get &get, const Market &market) {
    auto response = get(bs_root + "order_book/" + escape(market.id) + "/?group=1");
    const auto &body = response.body;
    const auto event_ms = body.contains("microtimestamp") ? bs_timestamp(body.at("microtimestamp"), true)
                                                          : bs_timestamp(body.at("timestamp"), false);
    auto bids = pair_levels(body.at("bids"));
    auto asks = pair_levels(body.at("asks"));
    return make_book(std::move(response), std::move(bids), std::move(asks), event_ms);
}

static Json bs_trades(const Get &get, const Market &market, int limit) {
    if (limit <= 0)
        return Json::array();
    const string url = bs_root + "transactions/" + escape(market.id) + "/?time=";
    auto rows = get(url + "hour").body;
    if (!rows.is_array())
        throw std::runtime_error("invalid Bitstamp transactions");
    if (rows.size() < static_cast<size_t>(limit)) {
        // Illiquid listings may have no prints in the past hour. A day is the widest public window.
        // Preserve current hour observations when the wider window comes from an older HTTP cache.
        try {
            const auto day = get(url + "day").body;
            if (!day.is_array())
                throw std::runtime_error("invalid Bitstamp daily transactions");
            std::set<string> seen;
            for (const auto &row : rows)
                seen.insert(scalar(row.at("tid")));
            for (const auto &row : day) {
                if (seen.insert(scalar(row.at("tid"))).second)
                    rows.push_back(row);
            }
        } catch (const std::exception &) {
            if (rows.empty())
                throw;
        }
    }
    // The API offers time windows, without a count argument. Decode only the newest K rows.
    std::vector<std::pair<Millis, size_t>> order;
    order.reserve(rows.size());
    for (size_t i = 0; i < rows.size(); ++i) {
        order.emplace_back(bs_timestamp(rows[i].at("date"), false), i);
    }
    const size_t count = std::min(order.size(), static_cast<size_t>(limit));
    std::partial_sort(order.begin(), order.begin() + count, order.end(), [](const auto &a, const auto &b) {
        return a.first != b.first ? a.first > b.first : a.second < b.second;
    });
    auto result = Json::array();
    for (size_t i = 0; i < count; ++i) {
        const auto &[time_ms, index] = order[i];
        const auto &row = rows[index];
        const auto type = scalar(row.at("type"));
        const Json side = type == "0" ? Json("buy") : type == "1" ? Json("sell") : Json(nullptr);
        result.push_back({{"id", scalar(row.at("tid"))},
                          {"time_ms", time_ms},
                          {"price", scalar(row.at("price"))},
                          {"amount", scalar(row.at("amount"))},
                          {"side", side}});
    }
    return result;
}

Adapter bitstamp_adapter() {
    return {"bitstamp", "bitstamp", "https://www.bitstamp.net/api/", bs_catalog, bs_book, bs_trades};
}
