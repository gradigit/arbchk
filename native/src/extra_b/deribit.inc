// Deribit publishes inverse amounts in USD and linear amounts in the base asset.
// Its routed spot markets share Coinbase Exchange liquidity.
const string deribit_public = "https://www.deribit.com/api/v2/public/";

const Json &deribit_result(const Response &response) {
    const auto &body = response.body;
    if (body.value("jsonrpc", "") != "2.0" || body.contains("error"))
        throw std::runtime_error("Deribit JSON-RPC error or invalid envelope");
    return body.at("result");
}

string deribit_identifier(const Json &row, const char *key) {
    const auto value = row.at(key).get<string>();
    if (value.empty())
        throw std::runtime_error("empty Deribit identifier");
    return value;
}

Millis deribit_time(const Json &row, const char *key) {
    const auto &value = row.at(key);
    if (!value.is_number_integer() || value.get<Millis>() <= 0)
        throw std::runtime_error("invalid Deribit timestamp");
    return value.get<Millis>();
}

Market deribit_market(const Json &row, const string &kind) {
    if (row.at("kind") != kind)
        throw std::runtime_error("unexpected Deribit instrument kind");
    Market market{deribit_identifier(row, "instrument_name"), deribit_identifier(row, "base_currency"),
                  deribit_identifier(row, "quote_currency"), kind};
    market.tradable = row.value("state", "") == "open" && row.value("is_active", false);
    market.details = {{"amount_unit", market.base},
                      {"instrument_id", scalar(row.at("instrument_id"))},
                      {"state", row.value("state", "")},
                      {"min_trade_amount", scalar(row.at("min_trade_amount"))},
                      {"tick_size", scalar(row.at("tick_size"))}};
    if (kind == "future") {
        const auto period = deribit_identifier(row, "settlement_period");
        market.type = period == "perpetual" ? "swap" : "future";
        if (market.type == "future")
            market.details["expiry_ms"] = deribit_time(row, "expiration_timestamp");
        const auto convention = deribit_identifier(row, "instrument_type");
        if (convention != "linear" && convention != "reversed")
            throw std::runtime_error("unknown Deribit instrument type");
        const bool inverse = convention == "reversed";
        market.details["inverse"] = inverse;
        market.details["linear"] = !inverse;
        market.details["settle"] = deribit_identifier(row, "settlement_currency");
        market.details["contract_size"] = scalar(row.at("contract_size"));
        market.details["amount_unit"] = inverse ? market.quote : market.base;
    } else {
        market.details["min_size"] = market.details.at("min_trade_amount");
        if (row.value("is_cbe_routed", false) || row.value("is_csr", false))
            market.details["liquidity_source"] = "coinbase";
    }
    return market;
}

Catalog deribit_catalog(const Get &get) {
    Catalog catalog;
    for (const string kind : {"spot", "future"}) {
        try {
            const auto response =
                get(deribit_public + "get_instruments?currency=any&kind=" + kind + "&expired=false");
            const auto &rows = deribit_result(response);
            if (!rows.is_array() || rows.empty())
                throw std::runtime_error("empty or invalid instrument list");
            std::size_t malformed = 0;
            for (const auto &row : rows) {
                try {
                    catalog.markets.push_back(deribit_market(row, kind));
                } catch (const std::exception &) {
                    ++malformed;
                }
            }
            if (malformed > 0) {
                catalog.complete = false;
                catalog.issues.push_back("invalid " + kind + " instruments: " + std::to_string(malformed));
            }
        } catch (const std::exception &e) {
            catalog.complete = false;
            catalog.issues.push_back(kind + ": " + e.what());
        }
    }
    return catalog;
}

Book deribit_book(const Get &get, const Market &market) {
    auto response = get(deribit_public + "get_order_book?instrument_name=" + escape(market.id) + "&depth=50");
    const auto &result = deribit_result(response);
    if (result.at("instrument_name") != market.id || result.at("state") != "open")
        throw std::runtime_error("Deribit book has wrong instrument or market is restricted");
    const auto stamp = deribit_time(result, "timestamp");
    auto bids = pair_levels(result.at("bids"));
    auto asks = pair_levels(result.at("asks"));
    return make_book(std::move(response), std::move(bids), std::move(asks), stamp);
}

Json deribit_trades(const Get &get, const Market &market, int count) {
    Json tape = Json::array();
    if (count <= 0)
        return tape;
    if (market.details.value("liquidity_source", "") == "coinbase")
        throw std::runtime_error("Deribit does not publish tape for Coinbase-routed spot markets");
    const auto response =
        get(deribit_public + "get_last_trades_by_instrument?instrument_name=" + escape(market.id) +
            "&sorting=desc&count=" + std::to_string(std::min(count, 1000)));
    const auto &rows = deribit_result(response).at("trades");
    if (!rows.is_array())
        throw std::runtime_error("invalid Deribit trades array");
    for (const auto &row : rows) {
        if (row.at("instrument_name") != market.id)
            throw std::runtime_error("Deribit trade instrument mismatch");
        auto side = row.at("direction").get<string>();
        if (side != "buy" && side != "sell")
            throw std::runtime_error("invalid Deribit trade direction");
        tape.push_back({{"id", deribit_identifier(row, "trade_id")},
                        {"time_ms", deribit_time(row, "timestamp")},
                        {"side", side},
                        {"price", scalar(row.at("price"))},
                        {"amount", scalar(row.at("amount"))}});
    }
    std::stable_sort(tape.begin(), tape.end(),
                     [](const auto &lhs, const auto &rhs) { return lhs.at("time_ms") > rhs.at("time_ms"); });
    if (tape.size() > static_cast<std::size_t>(count))
        tape.erase(tape.begin() + count, tape.end());
    return tape;
}

Adapter deribit() {
    return {"deribit",
            "deribit",
            "https://docs.deribit.com/api-reference/market-data/public-get_instruments",
            deribit_catalog,
            deribit_book,
            deribit_trades};
}
