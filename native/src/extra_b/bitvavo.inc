// https://docs.bitvavo.com/docs/rest-api/get-markets/
const string bitvavo_api = "https://api.bitvavo.com/v2/";

Market bitvavo_market(const Json &row) {
    Market market{row.at("market").get<string>(), row.at("base").get<string>(), row.at("quote").get<string>(),
                  "spot"};
    if (market.base.empty() || market.quote.empty() || market.id != market.base + "-" + market.quote) {
        throw std::runtime_error("Bitvavo market and currencies disagree");
    }
    const auto &types = row.at("orderTypes");
    if (!types.is_array())
        throw std::runtime_error("Bitvavo orderTypes must be an array");
    market.tradable =
        row.at("status") == "trading" && std::find(types.begin(), types.end(), "market") != types.end();
    market.details = {{"base_id", market.base},
                      {"quote_id", market.quote},
                      {"amount_unit", "base"},
                      {"status", row.at("status")},
                      {"orderTypes", types}};
    for (const auto &[field, key] : {std::pair{"minOrderInBaseAsset", "min_size"},
                                     {"maxOrderInBaseAsset", "max_size"},
                                     {"minOrderInQuoteAsset", "min_notional"},
                                     {"maxOrderInQuoteAsset", "max_notional"},
                                     {"tickSize", "price_step"}})
        if (row.contains(field))
            market.details[key] = scalar(row.at(field));
    if (row.contains("quantityDecimals"))
        market.details["size_step"] = quantity_step(row.at("quantityDecimals"));
    return market;
}

Catalog bitvavo_catalog(const Get &get) {
    const auto rows = get(bitvavo_api + "markets").body;
    if (!rows.is_array() || rows.empty())
        throw std::runtime_error("Empty or invalid Bitvavo market catalog");
    Catalog catalog;
    std::size_t invalid = 0;
    for (const auto &row : rows) {
        try {
            catalog.markets.push_back(bitvavo_market(row));
        } catch (const std::exception &) {
            ++invalid;
        }
    }
    if (invalid) {
        catalog.complete = false;
        catalog.issues.push_back("Malformed Bitvavo markets: " + std::to_string(invalid));
    }
    return catalog;
}

Millis bitvavo_time(const Json &value) {
    if (!value.is_number_integer() ||
        (value.is_number_unsigned() && value.get<std::uint64_t>() > INT64_MAX) || value.get<Millis>() <= 0)
        throw std::runtime_error("Invalid Bitvavo timestamp");
    return value.get<Millis>();
}

Book bitvavo_book(const Get &get, const Market &market) {
    auto response = get(bitvavo_api + escape(market.id) + "/book?depth=50");
    const auto &row = response.body;
    if (row.at("market") != market.id)
        throw std::runtime_error("Bitvavo book market mismatch");
    auto bids = pair_levels(row.at("bids"));
    auto asks = pair_levels(row.at("asks"));
    // REST book snapshots use nanoseconds. Trade timestamps use milliseconds.
    const auto timestamp = bitvavo_time(row.at("timestamp")) / 1'000'000;
    return make_book(std::move(response), std::move(bids), std::move(asks), timestamp);
}

Json bitvavo_trades(const Get &get, const Market &market, int limit) {
    Json trades = Json::array();
    if (limit <= 0)
        return trades;
    const string url =
        bitvavo_api + escape(market.id) + "/trades?limit=" + std::to_string(std::min(limit, 1000));
    const auto rows = get(url).body;
    if (!rows.is_array())
        throw std::runtime_error("Invalid Bitvavo trade list");
    for (const auto &row : rows) {
        const auto &side = row.at("side");
        trades.push_back({{"id", row.at("id").get<string>()},
                          {"time_ms", bitvavo_time(row.at("timestamp"))},
                          {"price", scalar(row.at("price"))},
                          {"amount", scalar(row.at("amount"))},
                          {"side", side == "buy" || side == "sell" ? side : Json(nullptr)}});
    }
    std::stable_sort(trades.begin(), trades.end(),
                     [](const Json &a, const Json &b) { return a.at("time_ms") > b.at("time_ms"); });
    if (trades.size() > static_cast<std::size_t>(limit))
        trades.erase(trades.begin() + limit, trades.end());
    return trades;
}

Adapter bitvavo() {
    return {"bitvavo",       "bitvavo",    "https://docs.bitvavo.com/docs/rest-api/get-markets/",
            bitvavo_catalog, bitvavo_book, bitvavo_trades};
}
