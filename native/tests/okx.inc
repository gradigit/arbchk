void test_okx_local() {
    const auto adapters = global_a();
    const auto &spot = lookup(adapters, "okx");
    const auto &future = lookup(adapters, "okxfutures");
    const auto &swap = lookup(adapters, "okxswap");
    const Millis observed = 1800000000000LL;
    auto feed = [=](Json rows, string code = "0") -> Get {
        return [=](const string &) {
            return Response{Json{{"code", code}, {"data", rows}}, observed - 4, observed, {}};
        };
    };
    Json btc = {{"instType", "SPOT"},
                {"instId", "BTC-USDT"},
                {"baseCcy", "BTC"},
                {"quoteCcy", "USDT"},
                {"state", "live"},
                {"ruleType", "normal"},
                {"tradeQuoteCcyList", {"USDT"}},
                {"lotSz", "0.0001"},
                {"minSz", "0.0002"},
                {"maxMktSz", "1000000"}};
    Json post = btc, pre = btc, unified = btc, malformed = btc;
    post["instId"] = "A-USDT";
    post["baseCcy"] = "A";
    post["state"] = "post_only";
    pre["instId"] = "B-USDT";
    pre["baseCcy"] = "B";
    pre["contTdSwTime"] = "1800000001000";
    unified["instId"] = "BTC-USD";
    unified["quoteCcy"] = "USD";
    unified["tradeQuoteCcyList"] = {"USD", "USDC"};
    malformed.erase("instId");
    const auto catalog = spot.catalog(feed(Json::array({btc, post, pre, unified, malformed})));
    require(!catalog.complete && catalog.markets.size() == 4, "OKX incomplete catalog isolation");
    const auto &m = catalog.markets.front();
    require(m.details.at("size_step") == "0.0001" && m.details.at("min_size") == "0.0002" &&
                m.details.at("max_notional") == "1000000",
            "OKX spot pricing constraints preserve units");
    require(m.tradable && !catalog.markets[1].tradable && !catalog.markets[2].tradable &&
                !catalog.markets[3].tradable,
            "OKX taker, auction and settlement restrictions");
    Json delisted = btc;
    delisted["expTime"] = "1799999999999";
    const auto ended = spot.catalog(feed(Json::array({delisted}))).markets.at(0);
    require(!ended.tradable && ended.details.at("delisting_ms") == observed - 1,
            "OKX announced delisting overrides cached live state");
    const Json dated = {{"instType", "FUTURES"},
                        {"instId", "BTC-USD_UM_XPERP-310912"},
                        {"state", "live"},
                        {"ruleType", "xperp"},
                        {"uly", "BTC-USD"},
                        {"ctType", "linear"},
                        {"ctMult", "1"},
                        {"ctVal", "0.01"},
                        {"ctValCcy", "BTC"},
                        {"settleCcy", "USD"},
                        {"expTime", "1946966400000"}};
    const auto contract = future.catalog(feed(Json::array({dated}))).markets.at(0);
    require(contract.type == "future" && contract.quote == "USD" && contract.base == "BTC" &&
                contract.details.at("contract_size") == "0.01" && contract.details.at("linear") == true &&
                contract.details.at("amount_unit") == "contracts",
            "OKX X-Perp expiry and units");
    Json inverse = dated;
    inverse.update(Json{{"instType", "SWAP"},
                        {"instId", "BTC-USD-SWAP"},
                        {"ruleType", "normal"},
                        {"ctType", "inverse"},
                        {"ctVal", "100"},
                        {"ctValCcy", "USD"},
                        {"settleCcy", "BTC"},
                        {"expTime", ""}});
    const auto perp = swap.catalog(feed(Json::array({inverse}))).markets.at(0);
    require(perp.type == "swap" && perp.details.at("inverse") == true && perp.details.at("settle") == "BTC",
            "OKX inverse settlement distinct from quote");
    const Json book_rows = Json::array({Json{{"bids", {{"1.000000000000000002", "0.1", "0", "1"}}},
                                             {"asks", {{"1.000000000000000003", "0.15", "0", "4"}}},
                                             {"ts", "1799999999999"}}});
    const auto book = spot.book(feed(book_rows), m);
    require(book.exchange_ms == 1799999999999LL && book.bids.at(0).at(0) == "1.000000000000000002",
            "OKX exact levels and exchange time");
    const Json trade = {{"instId", m.id}, {"tradeId", "00001"},    {"px", "1.000000000000000003"},
                        {"sz", "0.15"},   {"ts", "1799999999999"}, {"side", "sell"}};
    const auto tape = spot.trades(feed(Json::array({trade})), m, 1);
    require(tape.at(0).at("id") == "00001" && tape.at(0).at("side") == "sell", "OKX taker side");
    bool rejected = false;
    try {
        (void)spot.book(feed(book_rows, "50011"), m);
    } catch (const std::exception &) {
        rejected = true;
    }
    require(rejected, "OKX error envelopes must not emit prices");
    Json wrong = trade;
    wrong["instId"] = "ETH-USDT";
    rejected = false;
    try {
        (void)spot.trades(feed(Json::array({wrong})), m, 1);
    } catch (const std::exception &) {
        rejected = true;
    }
    require(rejected, "OKX wrong market trade rejected");
}
