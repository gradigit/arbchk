void test_hyperliquid() {
    const auto adapters = extra_b();
    auto pick = [&](const string &id) -> const Adapter & {
        for (const auto &a : adapters)
            if (a.id == id)
                return a;
        throw std::runtime_error("missing Hyperliquid adapter");
    };
    const auto &spot = pick("hyperliquidspot");
    const auto &perp = pick("hyperliquidcore");
    const auto ensure = [](bool ok) {
        if (!ok)
            throw std::runtime_error("Hyperliquid fixture failed");
    };
    const Json spot_meta = Json::parse(R"({
        "tokens":[{"name":"UBTC","index":150,"tokenId":"0xa","szDecimals":5},
                  {"name":"USDC","index":0,"tokenId":"0xb","szDecimals":8}],
        "universe":[{"name":"@107","index":107,"tokens":[150,0]},
                    {"name":"@108","index":108,"tokens":[108,0]}]})");
    Json payload;
    Json request;
    Get get;
    get.post = [&](const string &url, const Json &body) {
        ensure(url == "https://api.hyperliquid.xyz/info");
        request = body;
        return Response{payload, 1, 2, {}};
    };
    payload = spot_meta;
    const auto catalog = spot.catalog(get);
    ensure(request == Json{{"type", "spotMeta"}} && !catalog.complete && catalog.markets.size() == 1);
    const auto &m = catalog.markets.front();
    ensure(m.id == "@107" && m.base == "UBTC" && m.quote == "USDC" && m.tradable &&
           m.details.at("base_token_id") == "0xa");

    payload = Json::parse(R"({"coin":"@107","time":1700000000000,"levels":[
        [{"px":"100.00000000000000001","sz":"0.00000001"}],[{"px":"102","sz":"2"}]]})");
    const auto b = spot.book(get, m);
    ensure(request == Json{{"type", "l2Book"}, {"coin", "@107"}} && b.bids[0][0] == "100.00000000000000001" &&
           b.exchange_ms == 1700000000000);
    payload["coin"] = "BTC";
    bool rejected = false;
    try {
        (void)spot.book(get, m);
    } catch (const std::exception &) {
        rejected = true;
    }
    ensure(rejected);

    payload = Json::parse(R"([
        {"coin":"@107","side":"A","time":1700000000010,"px":"901","sz":"3","tid":43},
        {"coin":"@107","side":"B","time":1700000000020,"px":"900","sz":"2","tid":42}])");
    const auto trades = spot.trades(get, m, 1);
    ensure(request == Json{{"type", "recentTrades"}, {"coin", "@107"}} && trades.size() == 1 &&
           trades[0].at("side") == "buy" && trades[0].at("id") == "1700000000020:@107:42");

    payload = Json::parse(R"({"collateralToken":0,"universe":[
        {"name":"BTC","szDecimals":5},{"name":"HYPE","szDecimals":2,"isDelisted":true}]})");
    const auto derivatives = perp.catalog(get);
    ensure(request == Json{{"type", "meta"}} && derivatives.complete && derivatives.markets.size() == 2);
    ensure(derivatives.markets[0].type == "swap" && derivatives.markets[0].quote == "USDT" &&
           derivatives.markets[0].details.at("settle") == "USDC" && derivatives.markets[1].quote == "USDC" &&
           !derivatives.markets[1].tradable);
    ensure(spot.operator_id == perp.operator_id);
}
