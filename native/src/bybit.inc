// Bybit V5 public market API. Spot and derivatives have different pagination
// and quantity contracts; keep the category in each adapter's request path.
const string bybit_api = "https://api.bybit.com/v5/market/";

const Json &bybit_result(const Response &response) {
    const auto &code = response.body.at("retCode");
    if (!code.is_number_integer() || code != 0)
        throw std::runtime_error("Bybit returned retCode " + scalar(code));
    return response.body.at("result");
}

Market bybit_market(const Json &row, const string &category, Millis received) {
    Market market{required_text(row, "symbol"), required_text(row, "baseCoin"),
                  required_text(row, "quoteCoin"), "spot"};
    const string status = required_text(row, "status");
    market.tradable = status == "Trading";
    auto &d = market.details;
    d["status"] = status;
    d["amount_unit"] = category == "inverse" ? "contracts" : "base";
    for (const auto *key : {"symbolId", "symbolType", "xstockMultiplier", "lotSizeFilter", "priceFilter",
                            "marketRegion", "underlyingTicker"}) {
        if (row.contains(key))
            d[key] = row.at(key);
    }
    if (category == "spot") {
        // For a size in base units both sides can specify marketUnit=baseCoin.
        // minOrderQty and maxOrderAmt are deprecated and no longer enforced.
        if (row.contains("lotSizeFilter")) {
            const auto &lot = row.at("lotSizeFilter");
            if (!lot.is_object())
                throw std::runtime_error("invalid Bybit spot lot filter");
            if (lot.contains("basePrecision"))
                d["size_step"] = scalar(lot.at("basePrecision"));
            if (lot.contains("minOrderAmt"))
                d["min_notional"] = scalar(lot.at("minOrderAmt"));
            if (lot.contains("maxMarketOrderQty"))
                d["max_size"] = scalar(lot.at("maxMarketOrderQty"));
        }
        // Marketable limits may take liquidity. Market orders have additional
        // launch-window restrictions which the spot catalogue cannot resolve.
        d["new_listing_market_order_restriction_minutes"] = 5;
        return market;
    }

    const string contract = required_text(row, "contractType");
    const string prefix = category == "inverse" ? "Inverse" : "Linear";
    if (contract == prefix + "Perpetual")
        market.type = "swap";
    else if (contract == prefix + "Futures")
        market.type = "future";
    else
        throw std::runtime_error("Bybit returned incompatible contractType");
    d["contract_type"] = contract;
    d["settle"] = required_text(row, "settleCoin");
    d["inverse"] = category == "inverse";
    d["linear"] = category == "linear";
    d["contract_size"] = "1";
    d["contract_value_currency"] = category == "inverse" ? market.quote : market.base;
    // deliveryTime can also be a perpetual delisting date; it does not
    // determine the contract type.
    if (market.type == "future" || (row.contains("deliveryTime") && scalar(row.at("deliveryTime")) != "0")) {
        const auto delivery_ms = positive_ms(row.at("deliveryTime"));
        d[market.type == "future" ? "expiry_ms" : "delisting_ms"] = delivery_ms;
        market.tradable = market.tradable && delivery_ms > received;
    }
    if (row.contains("fundingInterval"))
        d["funding_interval_minutes"] = row.at("fundingInterval");
    if (row.contains("isPreListing")) {
        d["is_pre_listing"] = row.at("isPreListing");
        market.tradable = market.tradable && row.at("isPreListing") == false;
    }
    return market;
}

void bybit_pages(Catalog &catalog, const Get &get, const string &category, bool prelaunch,
                 std::set<string> &ids) {
    string page = bybit_api + "instruments-info?category=" + category;
    if (category != "spot")
        page += "&limit=1000";
    if (prelaunch)
        page += "&status=PreLaunch";
    string cursor;
    std::set<string> seen_cursors;
    for (int i = 0; i < 64; ++i) {
        const auto response = get(page + (cursor.empty() ? "" : "&cursor=" + escape(cursor)));
        const auto &result = bybit_result(response);
        const auto &rows = result.at("list");
        // Bybit returns an empty category when this optional segment has no
        // instruments. Accept it only with both an empty list and end cursor.
        if (prelaunch && result.at("category") == "" && rows.is_array() && rows.empty() &&
            result.at("nextPageCursor") == "")
            return;
        if (required_text(result, "category") != category)
            throw std::runtime_error("Bybit instruments category mismatch");
        // A separate pre-market query can legitimately return zero products.
        if (!(prelaunch && rows.is_array() && rows.empty())) {
            parse_catalog_rows(catalog, rows, [&](const Json &row) {
                Market market = bybit_market(row, category, response.received_ms);
                if (!ids.insert(market.id).second && catalog.complete) {
                    // Preserve both occurrences for the scanner's ID quarantine.
                    catalog.complete = false;
                    catalog.issues.emplace_back("duplicate product ID in Bybit catalog");
                }
                return market;
            });
        }
        if (category == "spot") {
            if (result.value("nextPageCursor", string{}).empty())
                return;
            throw std::runtime_error("Bybit returned unexpected spot pagination");
        }
        cursor = result.at("nextPageCursor").get<string>();
        if (cursor.empty())
            return;
        if (rows.empty() || !seen_cursors.insert(cursor).second)
            throw std::runtime_error("Bybit invalid pagination cursor");
    }
    throw std::runtime_error("Bybit instruments exceeds page limit");
}

Catalog bybit_catalog(const Get &get, const string &category) {
    Catalog catalog;
    std::set<string> ids;
    for (bool prelaunch : {false, true}) {
        if (category == "spot" && prelaunch)
            break;
        try {
            bybit_pages(catalog, get, category, prelaunch, ids);
        } catch (const std::exception &error) {
            catalog.complete = false;
            catalog.issues.emplace_back(error.what());
            // A denied primary endpoint will also deny the secondary query.
            if (catalog.markets.empty())
                break;
        }
    }
    return catalog;
}

Book bybit_book(const Get &get, const Market &market, const string &category) {
    auto response =
        get(bybit_api + "orderbook?category=" + category + "&symbol=" + escape(market.id) + "&limit=50");
    const auto &result = bybit_result(response);
    if (required_text(result, "s") != market.id)
        throw std::runtime_error("Bybit book symbol mismatch");
    auto bids = pair_levels(result.at("b"));
    auto asks = pair_levels(result.at("a"));
    const auto timestamp = positive_ms(result.contains("cts") ? result.at("cts") : result.at("ts"));
    return make_book(std::move(response), std::move(bids), std::move(asks), timestamp);
}

Json bybit_trades(const Get &get, const Market &market, const string &category, int requested) {
    if (requested <= 0)
        return Json::array();
    const auto limit = std::min(requested, category == "spot" ? 60 : 1000);
    const auto response = get(bybit_api + "recent-trade?category=" + category +
                              "&symbol=" + escape(market.id) + "&limit=" + std::to_string(limit));
    const auto &result = bybit_result(response);
    if (required_text(result, "category") != category || !result.at("list").is_array())
        throw std::runtime_error("Bybit invalid trade envelope");
    Json trades = Json::array();
    for (const auto &row : result.at("list")) {
        if (required_text(row, "symbol") != market.id)
            throw std::runtime_error("Bybit trade symbol mismatch");
        const auto side = required_text(row, "side");
        if (side != "Buy" && side != "Sell")
            throw std::runtime_error("Bybit invalid taker side");
        Json trade = {{"id", required_text(row, "execId")},
                      {"time_ms", positive_ms(row.at("time"))},
                      {"price", scalar(row.at("price"))},
                      {"amount", scalar(row.at("size"))},
                      {"side", lower(side)}};
        for (const auto *key : {"isBlockTrade", "isRPITrade"})
            if (row.contains(key))
                trade[key] = row.at(key);
        trades.push_back(std::move(trade));
    }
    return sorted_trades(std::move(trades), limit);
}

std::vector<Adapter> bybit_adapters() {
    std::vector<Adapter> out;
    for (const string category : {"spot", "linear", "inverse"}) {
        const string id = category == "spot" ? "bybit" : "bybit" + category;
        out.push_back({id, "bybit", "https://bybit-exchange.github.io/docs/v5/market/instrument",
                       [category](const Get &get) { return bybit_catalog(get, category); },
                       [category](const Get &get, const Market &m) { return bybit_book(get, m, category); },
                       [category](const Get &get, const Market &m, int n) {
                           return bybit_trades(get, m, category, n);
                       }});
    }
    return out;
}
