Millis whitebit_time(const Json &seconds) {
    // V4 uses Unix seconds for the snapshot observation and trade execution.
    if (!seconds.is_number_integer() || seconds <= 0 || seconds > std::numeric_limits<Millis>::max() / 1000) {
        throw std::runtime_error("invalid WhiteBIT timestamp");
    }
    return seconds.get<Millis>() * 1000;
}

Adapter whitebit() {
    const string base_url = "https://whitebit.com/api/v4/public/";
    auto catalog = [base_url](const Get &get) {
        const auto rows = get(base_url + "markets").body;
        if (!rows.is_array() || rows.empty()) {
            throw std::runtime_error("invalid WhiteBIT market catalog");
        }
        Catalog catalog;
        for (const auto &row : rows) {
            try {
                const string kind = row.at("type").get<string>();
                const string id = row.at("name").get<string>();
                const string stock = row.at("stock").get<string>();
                const string money = row.at("money").get<string>();
                const bool spot = kind == "spot";
                if (id.empty() || stock.empty() || money.empty() || (spot && id != stock + "_" + money) ||
                    (!spot && ((kind != "futures" && kind != "tradfiFutures") || id != stock + "_PERP"))) {
                    throw std::runtime_error("unknown market identity or type");
                }
                Market market{id, upper(stock), upper(money), spot ? "spot" : "swap",
                              row.at("tradesEnabled").get<bool>()};
                market.details = {
                    {"base_id", stock}, {"quote_id", money}, {"native_type", kind}, {"amount_unit", "base"}};
                for (const auto &[field, key] : {std::pair{"minAmount", "min_size"},
                                                 {"minTotal", "min_notional"},
                                                 {"maxTotal", "max_notional"},
                                                 {"tickSize", "price_step"},
                                                 {"stepSize", "size_step"}})
                    if (row.contains(field) && !row.at(field).is_null())
                        market.details[key] = scalar(row.at(field));
                if (row.contains("delistedAt"))
                    market.details["delistedAt"] = row.at("delistedAt");
                catalog.markets.push_back(std::move(market));
            } catch (const std::exception &) {
                if (catalog.complete)
                    catalog.issues.push_back("invalid WhiteBIT market row");
                catalog.complete = false;
            }
        }
        return catalog;
    };
    auto book = [base_url](const Get &get, const Market &m) {
        auto response = get(base_url + "orderbook/" + escape(m.id) + "?limit=50&level=0");
        const auto &payload = response.body;
        if (payload.at("ticker_id") != m.id)
            throw std::runtime_error("WhiteBIT book market mismatch");
        const auto time = whitebit_time(payload.at("timestamp"));
        auto bids = pair_levels(payload.at("bids"));
        auto asks = pair_levels(payload.at("asks"));
        return make_book(std::move(response), std::move(bids), std::move(asks), time);
    };
    auto trades = [base_url](const Get &get, const Market &m, int limit) {
        const auto rows = get(base_url + "trades/" + escape(m.id)).body;
        if (!rows.is_array())
            throw std::runtime_error("invalid WhiteBIT trades");
        Json result = Json::array();
        for (const auto &row : rows) {
            const auto &side = row.at("type");
            if (side != "buy" && side != "sell")
                throw std::runtime_error("invalid WhiteBIT trade side");
            // WhiteBIT names the stock quantity quote_volume on this endpoint.
            Json trade{{"id", scalar(row.at("tradeID"))},
                       {"price", scalar(row.at("price"))},
                       {"amount", scalar(row.at("quote_volume"))},
                       {"side", side},
                       {"time_ms", whitebit_time(row.at("trade_timestamp"))}};
            if (row.contains("rpi"))
                trade["rpi"] = row.at("rpi").get<bool>();
            result.push_back(std::move(trade));
        }
        std::stable_sort(result.begin(), result.end(),
                         [](const Json &a, const Json &b) { return a.at("time_ms") > b.at("time_ms"); });
        if (limit >= 0 && result.size() > static_cast<size_t>(limit))
            result.erase(result.begin() + limit, result.end());
        return result;
    };
    return {
        "whitebit",         "whitebit",      "https://docs.whitebit.com/api-reference/market-data/overview",
        std::move(catalog), std::move(book), std::move(trades)};
}
