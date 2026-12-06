// Coinbase Advanced Trade's public market API serves both spot and FCM products.
const string cb_root = "https://api.coinbase.com/api/v3/brokerage/market/";

string cb_required_text(const Json &row, const char *key) {
    const string result = row.at(key).get<string>();
    if (result.empty())
        throw std::runtime_error(string("Coinbase empty ") + key);
    return result;
}

Market cb_market(const Json &row, const string &expected_type) {
    if (row.at("product_type") != expected_type)
        throw std::runtime_error("Coinbase product type mismatch");
    Market m;
    m.id = cb_required_text(row, "product_id");
    m.quote = cb_required_text(row, "quote_currency_id");
    const bool spot = expected_type == "SPOT";
    const auto &session = row.value("fcm_trading_session_details", Json(nullptr));
    if (spot) {
        m.type = "spot";
        m.base = cb_required_text(row, "base_currency_id");
    } else {
        const auto &future = row.at("future_product_details");
        const auto expiry_type = cb_required_text(future, "contract_expiry_type");
        if (expiry_type != "EXPIRING" && expiry_type != "PERPETUAL")
            throw std::runtime_error("Coinbase unknown contract expiry type");
        m.type = expiry_type == "PERPETUAL" ? "swap" : "future";
        m.base = cb_required_text(future, "contract_root_unit");
        m.details["amount_unit"] = "contracts";
        for (const auto *key :
             {"contract_expiry", "contract_size", "contract_expiry_type", "contract_root_unit",
              "funding_interval", "funding_rate", "funding_time", "non_crypto", "venue"})
            if (future.contains(key))
                m.details[key] = future.at(key);
        if (session.is_object())
            m.details["session_open"] = session.value("is_session_open", Json(nullptr));
    }
    // The FCM catalog can provide a positive session state with an empty spot-style status.
    const auto status = row.value("status", Json(nullptr));
    const bool fcm_open = !spot && row.value("product_venue", "") == "FCM" && session.is_object() &&
                          session.value("is_session_open", Json(nullptr)) == true;
    m.tradable = (status == "online" || (status == "" && fcm_open)) &&
                 (row.value("product_venue", "") != "FCM" || fcm_open) &&
                 row.value("alias", Json(nullptr)) == "";
    for (const auto *flag : {"is_disabled", "trading_disabled", "cancel_only", "limit_only", "post_only",
                             "view_only", "auction_mode"}) {
        const auto value = row.value(flag, Json(nullptr));
        m.tradable = m.tradable && value == false;
        m.details[flag] = value;
    }
    for (const auto *key : {"base_increment", "base_min_size", "base_max_size", "quote_min_size",
                            "quote_max_size", "price_increment", "product_venue", "alias", "status"})
        if (row.contains(key))
            m.details[key] = row.at(key);
    if (spot) {
        for (const auto &[source, target] : {std::pair{"base_increment", "size_step"},
                                             {"base_min_size", "min_size"},
                                             {"base_max_size", "max_size"},
                                             {"quote_min_size", "min_notional"},
                                             {"quote_max_size", "max_notional"}})
            if (row.contains(source))
                m.details[target] = row.at(source);
    }
    return m;
}

Catalog cb_catalog(const Get &get) {
    Catalog result;
    std::set<string> seen, ambiguous;
    // The unqualified FUTURE list can omit INTX perpetuals even with has_next=false.
    for (const string family : {"SPOT", "EXPIRING", "PERPETUAL"}) {
        const string type = family == "SPOT" ? "SPOT" : "FUTURE";
        std::set<string> cursors;
        std::size_t malformed = 0;
        string cursor;
        try {
            for (;;) {
                string url = cb_root + "products?product_type=" + type + "&limit=1000";
                if (type == "FUTURE")
                    url += "&contract_expiry_type=" + family;
                if (!cursor.empty())
                    url += "&cursor=" + escape(cursor);
                const auto reply = get(url);
                const auto &rows = reply.body.at("products");
                if (!rows.is_array() || rows.empty())
                    throw std::runtime_error("empty or invalid product page");
                for (const auto &row : rows) {
                    try {
                        const auto id = cb_required_text(row, "product_id");
                        if (!seen.insert(id).second) {
                            ambiguous.insert(id);
                            ++malformed;
                            continue;
                        }
                        if (row.value("status", Json(nullptr)) == "delisted")
                            continue;
                        auto m = cb_market(row, type);
                        if (type == "FUTURE" && m.details.at("contract_expiry_type") != family)
                            throw std::runtime_error("Coinbase product family mismatch");
                        result.markets.push_back(std::move(m));
                    } catch (const std::exception &) {
                        ++malformed;
                    }
                }
                const auto &pagination = reply.body.at("pagination");
                if (!pagination.at("has_next").get<bool>())
                    break;
                cursor = cb_required_text(pagination, "next_cursor");
                if (!cursors.insert(cursor).second || cursors.size() >= 32)
                    throw std::runtime_error("product pagination stalled or exceeded page limit");
            }
        } catch (const std::exception &e) {
            result.complete = false;
            result.issues.push_back("Coinbase " + family + " discovery: " + e.what());
        }
        if (malformed) {
            result.complete = false;
            result.issues.push_back("Coinbase " + family +
                                    " invalid or duplicate products: " + std::to_string(malformed));
        }
    }
    remove_ambiguous(result, ambiguous);
    return result;
}

Catalog cb_direct_spot(const Get &get, const string &base, const string &quote) {
    const auto id = base + "-" + quote;
    const auto response = get(cb_root + "products/" + escape(id));
    const auto &row = response.body;
    if (cb_required_text(row, "product_id") != id || cb_required_text(row, "product_type") != "SPOT" ||
        cb_required_text(row, "product_venue") != "CBE" ||
        cb_required_text(row, "base_currency_id") != base ||
        cb_required_text(row, "quote_currency_id") != quote)
        throw std::runtime_error("Coinbase direct spot product identity mismatch");
    if (row.value("status", Json(nullptr)) == "delisted")
        return {};
    return {{cb_market(row, "SPOT")}, true, {}};
}

Json cb_levels(const Json &rows) {
    if (!rows.is_array())
        throw std::runtime_error("Coinbase invalid pricebook levels");
    Json levels = Json::array();
    for (const auto &r : rows)
        levels.push_back({scalar(r.at("price")), scalar(r.at("size"))});
    return levels;
}

Book cb_book(const Get &get, const Market &market) {
    auto response = get(cb_root + "product_book?product_id=" + escape(market.id) + "&limit=50");
    const auto &pb = response.body.at("pricebook");
    if (pb.at("product_id") != market.id)
        throw std::runtime_error("Coinbase book product ID mismatch");
    auto bids = cb_levels(pb.at("bids"));
    auto asks = cb_levels(pb.at("asks"));
    const auto timestamp = iso_ms(cb_required_text(pb, "time"));
    return make_book(std::move(response), std::move(bids), std::move(asks), timestamp);
}

Json cb_trades(const Get &get, const Market &market, int limit) {
    Json result = Json::array();
    if (limit <= 0)
        return result;
    const auto response =
        get(cb_root + "products/" + escape(market.id) + "/ticker?limit=" + std::to_string(limit));
    const auto &trades = response.body.at("trades");
    if (!trades.is_array())
        throw std::runtime_error("Coinbase invalid trades array");
    for (const auto &trade : trades) {
        if (trade.at("product_id") != market.id)
            throw std::runtime_error("Coinbase trade product ID mismatch");
        const auto maker = trade.value("side", Json(nullptr));
        Json side = nullptr;
        if (maker == "BUY")
            side = "sell";
        if (maker == "SELL")
            side = "buy";
        result.push_back({{"id", scalar(trade.at("trade_id"))},
                          {"time_ms", iso_ms(cb_required_text(trade, "time"))},
                          {"price", scalar(trade.at("price"))},
                          {"amount", scalar(trade.at("size"))},
                          {"side", side}});
    }
    std::stable_sort(result.begin(), result.end(),
                     [](const Json &a, const Json &b) { return a.at("time_ms") > b.at("time_ms"); });
    if (result.size() > static_cast<std::size_t>(limit))
        result.erase(result.begin() + limit, result.end());
    return result;
}

Adapter coinbase_adapter() {
    return {
        "coinbase",
        "coinbase",
        "https://docs.cdp.coinbase.com/api-reference/advanced-trade-api/rest-api/public/list-public-products",
        cb_catalog,
        cb_book,
        cb_trades,
        cb_direct_spot};
}
