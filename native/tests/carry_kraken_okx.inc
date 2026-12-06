void kraken_okx_fixtures() {
    constexpr Millis as_of = 1700000000000LL;
    const auto snapshot_time = "2023-11-14T22:13:20Z";
    Market kraken = fixture_market("PF_XBTUSD", "USD");
    kraken.details["contract_type"] = "flexible_futures";
    Json ticker = {{"result", "success"},
                   {"serverTime", snapshot_time},
                   {"ticker",
                    {{"symbol", kraken.id},
                     {"tag", "perpetual"},
                     {"pair", "XBT:USD"},
                     {"suspended", false},
                     {"markPrice", "101"},
                     {"indexPrice", "100"},
                     {"fundingRate", "22.5"},
                     {"relativeFundingRate", "0.00005"},
                     {"relativeFundingRatePrediction", "-0.00002"}}}};
    const Get kraken_get = [&](const string &url) {
        require(url == "https://futures.kraken.com/derivatives/api/v3/tickers/PF_XBTUSD",
                "incorrect Kraken carry URL");
        return fixture_response(ticker);
    };
    auto report = fixture_carry("krakenfutures", kraken, kraken_get);
    auto row = report.at("observations").at(0);
    require(row.at("mark_index_basis_bps") == "100", "Kraken mark/index normalization");
    require(row.at("settlement") == "USD" && row.at("funding").size() == 2, "Kraken settlement and funding");
    require(row.at("funding").at(0).at("value") == "0.00005" &&
                row.at("funding").at(1).at("kind") == "next_period_prediction",
            "Kraken hourly relative units");
    require(row.at("funding").at(0).at("valid_until_ms") == 1700002800000LL &&
                row.at("funding").at(1).at("effective_ms") == 1700002800000LL,
            "Kraken UTC hourly rollover");
    ticker["serverTime"] = "2023-11-14T22:59:59.990Z";
    Get near_roll = [&](const string &) { return fixture_response(ticker, 1700002799990LL); };
    row = fixture_carry("krakenfutures", kraken, near_roll, 1700002800001LL).at("observations").at(0);
    require(row.at("funding").at(0).at("quality") == "settlement_due" &&
                row.at("funding").at(1).at("quality") == "settlement_due",
            "Kraken hourly accrual or estimate remained current through settlement");
    ticker["serverTime"] = snapshot_time;
    ticker["ticker"].erase("relativeFundingRate");
    report = fixture_carry("krakenfutures", kraken, kraken_get);
    row = report.at("observations").at(0);
    require(row.at("issues").size() && row.at("funding").size() == 1 &&
                row.at("funding").at(0).at("kind") == "next_period_prediction",
            "Kraken missing fraction incorrectly replaced with absolute funding");
    ticker["ticker"]["isUnderlyingMarketClosed"] = true;
    report = fixture_carry("krakenfutures", kraken, kraken_get);
    require(report.at("observations").empty(), "Kraken closed underlying index treated as current");
    ticker["ticker"]["isUnderlyingMarketClosed"] = false;
    // A symbol match alone cannot identify an unrelated base currency.
    ticker["ticker"]["pair"] = "ETH:USD";
    report = fixture_carry("krakenfutures", kraken, kraken_get);
    require(report.at("observations").empty(), "Kraken accepted a mismatched underlying");

    auto okx = fixture_market("BTC-USDT-SWAP");
    okx.details["underlying"] = "BTC-USDT";
    Json mark = {{"instId", okx.id}, {"instType", "SWAP"}, {"markPx", "99"}, {"ts", as_of}};
    Json index = {{"instId", "BTC-USDT"}, {"idxPx", "100"}, {"ts", as_of - 100}};
    Json funding = {{"instId", okx.id},
                    {"instType", "SWAP"},
                    {"method", "current_period"},
                    {"fundingRate", "-0.00001"},
                    {"settFundingRate", "0.00002"},
                    {"settState", "settled"},
                    {"ts", as_of},
                    {"fundingTime", as_of + 60000},
                    {"nextFundingTime", as_of + 7260000},
                    {"prevFundingTime", as_of - 3540000}};
    const Get okx_get = [&](const string &url) {
        const auto &data = url.ends_with("public/mark-price?instType=SWAP&instId=BTC-USDT-SWAP") ? mark
                           : url.ends_with("market/index-tickers?instId=BTC-USDT")               ? index
                                                                                                 : funding;
        return fixture_response({{"code", "0"}, {"data", Json::array({data})}});
    };
    report = fixture_carry("okxswap", okx, okx_get);
    row = report.at("observations").at(0);
    require(row.at("mark_index_basis_bps") == "-100" && row.at("funding").size() == 2,
            "OKX basis and funding");
    require(row.at("funding").at(0).at("kind") == "indicative_next" &&
                row.at("funding").at(0).at("interval_minutes") == 60 &&
                row.at("funding").at(1).at("kind") == "settled" &&
                row.at("funding").at(1).at("interval_minutes").is_null(),
            "OKX funding rate period labels");
    funding["fundingTime"] = as_of + 10;
    row = fixture_carry("okxswap", okx, okx_get, as_of + 20).at("observations").at(0);
    require(row.at("funding").at(0).at("quality") == "settlement_due",
            "OKX returned a forecast after its settlement boundary");
    funding["fundingTime"] = as_of + 60000;
    funding.erase("prevFundingTime");
    row = fixture_carry("okxswap", okx, okx_get).at("observations").at(0);
    require(row.at("funding").at(0).at("interval_minutes").is_null(),
            "OKX substituted following interval for forecast period");
    funding["instId"] = "ETH-USDT-SWAP";
    row = fixture_carry("okxswap", okx, okx_get).at("observations").at(0);
    require(row.at("mark_index_basis_bps") == "-100" && row.at("funding").empty() && row.at("issues").size(),
            "OKX funding failure discarded valid basis or attached wrong funding");
    index["ts"] = as_of - 100000;
    row = fixture_carry("okxswap", okx, okx_get).at("observations").at(0);
    require(row.at("mark_index_basis_bps").is_null(), "stale OKX index ranked as fresh");
    index["instId"] = "BTC-USDC";
    report = fixture_carry("okxswap", okx, okx_get);
    require(report.at("observations").empty(), "OKX accepted mismatched index quote");
}
