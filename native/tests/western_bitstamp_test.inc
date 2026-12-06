void test_bitstamp_adapter() {
    auto adapters = western();
    const auto it =
        std::find_if(adapters.begin(), adapters.end(), [](const Adapter &a) { return a.id == "bitstamp"; });
    if (it == adapters.end())
        throw std::runtime_error("missing Bitstamp adapter");
    auto require = [](bool ok, const char *why) {
        if (!ok)
            throw std::runtime_error(why);
    };
    auto feed = [](string suffix, Json body) -> Get {
        return [suffix = std::move(suffix), body = std::move(body)](const string &url) {
            if (url != "https://www.bitstamp.net/api/v2/" + suffix)
                throw std::runtime_error("unexpected Bitstamp request " + url);
            return Response{body, 1000, 1001, 1000};
        };
    };
    const Json spot = {{"market_symbol", "btcusd"},
                       {"base_currency", "BTC"},
                       {"counter_currency", "USD"},
                       {"market_type", "SPOT"},
                       {"trading", "Enabled"},
                       {"matching", "Enabled"},
                       {"instant_and_market_orders", "Enabled"},
                       {"base_decimals", 5},
                       {"minimum_order_value", "10.00"},
                       {"maximum_order_amount", "100"}};
    auto perp = spot;
    perp["market_symbol"] = "btcusd-perp";
    perp["market_type"] = "PERPETUAL";
    perp["contract_size"] = "1.0000000000000000001";
    auto catalog = it->catalog(feed("markets/", Json::array({spot, perp})));
    require(catalog.complete && catalog.markets.size() == 2 && catalog.markets[0].tradable &&
                catalog.markets[1].type == "swap" &&
                catalog.markets[1].details.at("contract_size") == "1.0000000000000000001",
            "Bitstamp instrument classification");
    const auto market = catalog.markets[0];
    require(market.details.at("size_step") == "0.00001" && market.details.at("min_notional") == "10.00" &&
                market.details.at("max_size") == "100",
            "Bitstamp public lot and notional constraints");
    auto scheduled = perp;
    scheduled["has_market_hours"] = true;
    require(it->catalog(feed("markets/", Json::array({scheduled}))).markets.at(0).tradable,
            "Bitstamp index publishing schedule incorrectly disabled matching");
    for (const char *flag : {"trading", "matching", "instant_and_market_orders"}) {
        for (Json value : {Json("Disabled"), Json("Unknown"), Json(nullptr), Json(false)}) {
            auto suspended = spot;
            suspended[flag] = std::move(value);
            catalog = it->catalog(feed("markets/", Json::array({suspended})));
            require(!catalog.markets.at(0).tradable, "Bitstamp matching restriction ignored");
        }
        auto missing = spot;
        missing.erase(flag);
        require(!it->catalog(feed("markets/", Json::array({missing}))).markets.at(0).tradable,
                "Bitstamp missing status was treated as active");
    }
    require(!it->catalog(feed("markets/", Json::array())).complete, "Bitstamp empty discovery");
    auto bad = spot;
    bad["market_symbol"] = "another_symbol";
    bad.erase("counter_currency");
    catalog = it->catalog(feed("markets/", Json::array({bad, spot})));
    require(!catalog.complete && catalog.markets.size() == 1, "Bitstamp partial discovery");
    catalog = it->catalog(feed("markets/", Json::array({spot, spot})));
    require(!catalog.complete && catalog.markets.empty(), "Bitstamp ambiguous market");
    bad["market_symbol"] = spot.at("market_symbol");
    catalog = it->catalog(feed("markets/", Json::array({bad, spot})));
    require(!catalog.complete && catalog.markets.empty(), "Bitstamp malformed duplicate");
    const Json wirebook = {{"microtimestamp", "1733550000123456"},
                           {"bids", Json::array({Json::array({"100.000000000000000001", "3"})})},
                           {"asks", Json::array({Json::array({"100.000000000000000002", "4"})})}};
    const auto book = it->book(feed("order_book/btcusd/?group=1", wirebook), market);
    require(book.exchange_ms == 1733550000123 && book.asks.at(0).at(0) == "100.000000000000000002",
            "Bitstamp book precision");
    auto bad_time = wirebook;
    bad_time["microtimestamp"] = "1733550000123456abc";
    bool rejected = false;
    try {
        it->book(feed("order_book/btcusd/?group=1", bad_time), market);
    } catch (const std::exception &) {
        rejected = true;
    }
    require(rejected, "Bitstamp corrupt exchange clock");
    Json old = {{"date", "1733550000"},
                {"tid", "2197701324506778119"},
                {"price", "2.03"},
                {"amount", "0.00000000000000000001"},
                {"type", "0"}};
    Json newer = old;
    newer["date"] = "1733550001";
    newer["type"] = "1";
    newer["tid"] = "2197701324506778120";
    const auto trades =
        it->trades(feed("transactions/btcusd/?time=hour", Json::array({old, newer})), market, 1);
    require(trades.size() == 1 && trades[0].at("id") == "2197701324506778120" &&
                trades[0].at("side") == "sell" && trades[0].at("time_ms") == 1733550001000LL &&
                trades[0].at("amount") == "0.00000000000000000001",
            "Bitstamp bounded exact tape");
    const auto sparse = it->trades(
        [&](const string &url) {
            return Response{url.ends_with("?time=hour") ? Json::array({newer}) : Json::array({old, newer}),
                            1000, 1001, 1000};
        },
        market, 2);
    require(sparse.size() == 2 && sparse[0].at("side") == "sell" && sparse[1].at("side") == "buy",
            "Bitstamp sparse market tape fallback or deduplication");
}
