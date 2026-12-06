void test_whitebit() {
    const auto adapters = extra_b();
    const auto it =
        std::find_if(adapters.begin(), adapters.end(), [](const Adapter &a) { return a.id == "whitebit"; });
    const auto check = [](bool value) {
        if (!value)
            throw std::runtime_error("WhiteBIT fixture failed");
    };
    check(it != adapters.end());
    auto source = [](std::string suffix, Json body) -> Get {
        return [suffix = std::move(suffix), body = std::move(body)](const string &url) {
            if (url != "https://whitebit.com/api/v4/public/" + suffix)
                throw std::runtime_error("unexpected WhiteBIT fixture URL");
            return Response{body, 1000, 1001, 1000};
        };
    };
    const auto catalog = it->catalog(source("markets", Json::parse(R"([
        {"type":"spot","name":"BTC_USDT","stock":"BTC","money":"USDT","tradesEnabled":false,"minAmount":"0.00001","minTotal":"1","stepSize":"0.000001"},
        {"type":"futures","name":"BTC_PERP","stock":"BTC","money":"USDT","tradesEnabled":true},
        {"type":"spot","name":"BTC_USDT","stock":"ETH","money":"USDT","tradesEnabled":true}
    ])")));
    check(!catalog.complete && catalog.markets.size() == 2 && !catalog.markets[0].tradable);
    check(catalog.markets[0].details.at("size_step") == "0.000001" &&
          catalog.markets[0].details.at("min_size") == "0.00001" &&
          catalog.markets[0].details.at("min_notional") == "1");
    const auto &market = catalog.markets.at(1);
    check(market.type == "swap" && market.base == "BTC" && market.quote == "USDT");
    const string endpoint = "orderbook/BTC_PERP?limit=50&level=0";
    auto payload = Json::parse(
        R"({"ticker_id":"BTC_PERP","timestamp":1700000000,"asks":[["22","2.03"]],"bids":[["21","3.04"]]})");
    const auto book = it->book(source(endpoint, payload), market);
    check(book.exchange_ms == 1700000000000LL && book.asks.at(0).at(1) == "2.03");
    payload["ticker_id"] = "ETH_PERP";
    bool rejected = false;
    try {
        (void)it->book(source(endpoint, payload), market);
    } catch (const std::exception &) {
        rejected = true;
    }
    check(rejected);
    const auto tape = it->trades(source("trades/BTC_PERP", Json::parse(R"([
        {"tradeID":2,"price":"49000","quote_volume":"0.050","base_volume":"2450","type":"sell","trade_timestamp":1700000000},
        {"tradeID":3,"price":"50000","quote_volume":"0.040","base_volume":"2000","type":"buy","trade_timestamp":1700000002,"rpi":true}
    ])")),
                                 market, 1);
    check(tape.size() == 1 && tape.at(0).at("time_ms") == 1700000002000LL &&
          tape.at(0).at("amount") == "0.040" && tape.at(0).at("side") == "buy");
}
