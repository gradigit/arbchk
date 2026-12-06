void test_bybit_local() {
    const auto adapters = global_a();
    const auto &spot = lookup(adapters, "bybit");
    const auto &linear = lookup(adapters, "bybitlinear");
    const auto &inverse = lookup(adapters, "bybitinverse");
    const auto row = [](string id, string contract, string status) -> Json {
        return {{"symbol", id},
                {"baseCoin", "BTC"},
                {"quoteCoin", "USDT"},
                {"status", status},
                {"contractType", contract},
                {"settleCoin", "USDT"},
                {"deliveryTime", contract.ends_with("Futures") ? "900" : "0"}};
    };
    const auto page = [](string category, Json rows, string cursor) -> Response {
        return {
            Json{{"retCode", 0},
                 {"result", {{"category", category}, {"list", std::move(rows)}, {"nextPageCursor", cursor}}}},
            950, 1000};
    };
    int calls = 0;
    const auto catalog = linear.catalog([&](const string &url) {
        ++calls;
        if (url.find("PreLaunch") != string::npos)
            return page("linear", Json::array({row("BTCZ", "LinearFutures", "PreLaunch")}), "");
        if (url.find("cursor=") != string::npos)
            return page("linear", Json::array({row("BTCQ", "LinearFutures", "Trading")}), "");
        return page("linear", Json::array({row("BTCUSDT", "LinearPerpetual", "Trading")}), "next");
    });
    require(calls == 3, "Bybit pagination request count");
    if (!catalog.complete)
        throw std::runtime_error("Bybit fixture discovery: " + catalog.issues.at(0));
    require(catalog.markets.size() == 3, "Bybit pagination result count");
    require(catalog.markets[0].type == "swap" && catalog.markets[1].type == "future" &&
                !catalog.markets[1].tradable && catalog.markets[1].details.at("expiry_ms") == 900 &&
                !catalog.markets[2].tradable,
            "Bybit derivative classification");
    calls = 0;
    const auto broken = linear.catalog([&](const string &url) {
        ++calls;
        if (url.find("PreLaunch") != string::npos)
            return page("linear", Json::array(), "");
        return page("linear", Json::array({row("BTCUSDT", "LinearPerpetual", "Trading")}), "same");
    });
    require(calls == 3 && !broken.complete && broken.markets.size() == 2 &&
                broken.markets[0].id == broken.markets[1].id,
            "Bybit cursor cycle and duplicate quarantine");
    const auto mixed = inverse.catalog([&](const string &url) {
        if (url.find("PreLaunch") != string::npos)
            return page("inverse", Json::array(), "");
        auto usd = row("BTCUSD", "InversePerpetual", "Trading");
        usd["quoteCoin"] = "USD";
        usd["settleCoin"] = "BTC";
        return page("inverse", Json::array({usd, row("BAD", "LinearFutures", "Trading")}), "");
    });
    require(!mixed.complete && mixed.markets.size() == 1 &&
                mixed.markets[0].details.at("contract_value_currency") == "USD",
            "Bybit inverse units");
    const auto absent_prelaunch = inverse.catalog([&](const string &url) {
        if (url.find("PreLaunch") != string::npos)
            return page("", Json::array(), "");
        auto btc = row("BTCUSD", "InversePerpetual", "Trading");
        btc["quoteCoin"] = "USD";
        return page("inverse", Json::array({btc}), "");
    });
    require(absent_prelaunch.complete && absent_prelaunch.markets.size() == 1,
            "Bybit empty prelaunch segment returns blank category");
    const auto spot_catalog = spot.catalog([&](const string &url) {
        require(url.find("limit=") == string::npos, "Bybit spot forbids pagination");
        auto btc = row("BTCUSDT", "", "Trading");
        btc["lotSizeFilter"] = {{"basePrecision", "0.000001"},
                                {"maxMarketOrderQty", "120"},
                                {"minOrderAmt", "5"},
                                {"minOrderQty", "0.001"},
                                {"maxOrderAmt", "8"}};
        return page("spot", Json::array({btc}), "");
    });
    const auto &m = spot_catalog.markets.at(0);
    require(m.tradable && m.type == "spot" && m.base == "BTC", "Bybit spot metadata");
    require(m.details.at("size_step") == "0.000001" && m.details.at("max_size") == "120" &&
                m.details.at("min_notional") == "5" && !m.details.contains("max_notional") &&
                !m.details.contains("min_size"),
            "Bybit market lot rules exclude deprecated fields");
    const auto book = spot.book(
        [&](const string &) -> Response {
            return {Json{{"retCode", 0},
                         {"result",
                          {{"s", "BTCUSDT"},
                           {"b", Json::array({Json::array({"19.999999999999999999", "2"})})},
                           {"a", Json::array({Json::array({"20.1", "1"})})},
                           {"ts", 1100},
                           {"cts", 1000}}}},
                    950, 1150};
        },
        m);
    require(book.bids.at(0).at(0) == "19.999999999999999999" && book.exchange_ms == 1000,
            "Bybit book depth and matching-engine timestamp");
    const auto tape = spot.trades(
        [&](const string &url) {
            require(url.find("limit=60") != string::npos, "Bybit spot tape limit");
            const Json early{{"symbol", "BTCUSDT"}, {"side", "Buy"},   {"time", "1000"},
                             {"price", "20.0"},     {"size", "0.001"}, {"execId", "first"}};
            auto late = early;
            late["side"] = "Sell";
            late["execId"] = "last";
            late["time"] = "1001";
            return page("spot", Json::array({early, late}), "");
        },
        m, 200);
    require(tape.size() == 2 && tape.at(0).at("id") == "last" && tape.at(0).at("side") == "sell",
            "Bybit trade side and ordering");
    bool rejected = false;
    try {
        spot.book(
            [&](const string &) -> Response {
                return {Json{{"retCode", 0}, {"result", {{"s", "ETHUSDT"}}}}};
            },
            m);
    } catch (const std::exception &) {
        rejected = true;
    }
    require(rejected, "Bybit mismatched book symbol");
    const auto failed = spot.catalog(
        [](const string &) -> Response { return {Json{{"retCode", 10006}, {"result", Json::object()}}}; });
    require(!failed.complete && failed.markets.empty() && !failed.issues.empty(),
            "Bybit HTTP success with application error");
}
