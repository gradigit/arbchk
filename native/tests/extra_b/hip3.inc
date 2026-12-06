void test_hip3() {
    auto adapters = extra_b();
    auto it = std::find_if(adapters.begin(), adapters.end(),
                           [](const auto &a) { return a.id == "hyperliquidbuilders"; });
    auto check = [](bool ok) {
        if (!ok)
            throw std::runtime_error("HIP-3 fixture failed");
    };
    check(it != adapters.end() && it->operator_id == "hyperliquid");
    const auto metas = Json::parse(R"([
        {"universe":[{"name":"BTC"}],"collateralToken":0},
        {"universe":[{"name":"xyz:TSLA","szDecimals":4}],"collateralToken":0},
        {"universe":[{"name":"flx:TSLA","szDecimals":2,"isDelisted":true}],"collateralToken":360}
    ])");
    Json fixtures = {
        {"allPerpMetas", metas},
        {"spotMeta", Json::parse(R"({"tokens":[{"index":0,"name":"USDC"},{"index":360,"name":"USDH"}]})")}};
    Get get;
    get.post = [&](const string &url, const Json &request) {
        check(url == "https://api.hyperliquid.xyz/info");
        return Response{fixtures.at(request.at("type").get<string>()), 1, 2, {}};
    };
    const auto catalog = it->catalog(get);
    check(catalog.complete && catalog.markets.size() == 2);
    const auto &listed = catalog.markets.at(0);
    const auto &halted = catalog.markets.at(1);
    check(listed.base == "TSLA" && listed.id == "xyz:TSLA" && listed.tradable && listed.quote == "UNKNOWN" &&
          listed.details.at("settle") == "USDC");
    check(halted.base == listed.base && halted.id == "flx:TSLA" && !halted.tradable &&
          halted.details.at("settle") == "USDH" && halted.type == "swap");
    fixtures.at("allPerpMetas")[2]["universe"].push_back({{"name", "BTC"}, {"szDecimals", 6}});
    fixtures.erase("spotMeta");
    auto partial = it->catalog(get);
    check(!partial.complete && partial.markets.size() == 2 &&
          partial.markets[0].details.at("settle").is_null());
}
