void test_bitkub() {
    const auto all = extra_b();
    const auto it = std::find_if(all.begin(), all.end(), [](const auto &a) { return a.id == "bitkub"; });
    if (it == all.end())
        throw std::runtime_error("missing Bitkub adapter");
    const auto &adapter = *it;
    const auto check = [](bool ok) {
        if (!ok)
            throw std::runtime_error("Bitkub fixture assertion");
    };
    const auto reject = [&check](auto fn) {
        bool rejected = false;
        try {
            fn();
        } catch (const std::exception &) {
            rejected = true;
        }
        check(rejected);
    };
    const Json active = {{"symbol", "BTC_THB"},      {"base_asset", "BTC"},   {"quote_asset", "THB"},
                         {"market_segment", "SPOT"}, {"status", "active"},    {"source", "exchange"},
                         {"base_quantity_scale", 8}, {"min_quote_size", 10},  {"freeze_buy", false},
                         {"freeze_sell", false},     {"freeze_cancel", false}};
    auto broker = active;
    broker.update(Json{{"symbol", "ALT_THB"}, {"base_asset", "ALT"}, {"source", "broker"}});
    auto restricted = active;
    restricted.update(Json{{"symbol", "ETH_THB"}, {"base_asset", "ETH"}, {"freeze_buy", true}});
    auto missing_flag = active;
    missing_flag.update(Json{{"symbol", "ABC_THB"}, {"base_asset", "ABC"}});
    missing_flag.erase("freeze_sell");
    const auto success = [](Json value) { return Response{Json{{"error", 0}, {"result", value}}, 1, 2, {}}; };
    auto catalog = adapter.catalog([&](const string &) {
        return success(Json::array({active, broker, restricted, missing_flag, nullptr}));
    });
    check(catalog.markets.size() == 4 && catalog.markets.front().tradable && !catalog.complete);
    check(!catalog.markets[1].tradable && !catalog.markets[2].tradable && !catalog.markets[3].tradable);
    auto market = catalog.markets.front();
    check(market.details.at("min_notional") == "10" && market.details.at("size_step") == "1e-8");
    auto book = adapter.book(
        [&](const string &u) {
            check(u.ends_with("depth?sym=btc_thb&lmt=50"));
            return success(Json{{"bids", Json::array({Json::array({"101.00000000000001", "0.02"})})},
                                {"asks", Json::array({Json::array({"102", "0.01"})})}});
        },
        market);
    check(book.bids[0][0] == "101.00000000000001" && !book.exchange_ms && book.transport.received_ms == 2);
    auto tape = adapter.trades(
        [&](const string &u) {
            check(u.ends_with("trades?sym=btc_thb&lmt=2"));
            return success(Json::array({Json::array({1699999999000LL, 101, 2, "BUY"}),
                                        Json::array({1700000001, "102.1", "0.00000002", "SELL"})}));
        },
        market, 2);
    check(tape.size() == 2 && tape[0]["time_ms"] == 1700000001000LL && tape[1]["time_ms"] == 1699999999000LL);
    check(tape[0]["side"].is_null() && tape[0]["reported_side"] == "SELL" &&
          tape[0]["amount"] == "0.00000002");
    reject([&] {
        adapter.trades(
            [&](const string &) {
                return success(Json::array({Json::array({170000000100, 101, 2, "BUY"})}));
            },
            market, 1);
    });
    reject([&] { adapter.catalog([&](const string &) { return success(Json::array()); }); });
    reject(
        [&] { adapter.book([](const string &) { return Response{Json{{"error", 6}}, 0, 0, {}}; }, market); });
}
