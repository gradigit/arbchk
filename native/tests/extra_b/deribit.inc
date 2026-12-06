void test_deribit() {
    auto adapters = extra_b();
    auto it = std::find_if(adapters.begin(), adapters.end(), [](const auto &a) { return a.id == "deribit"; });
    auto check = [](bool value, const char *msg) {
        if (!value)
            throw std::runtime_error(msg);
    };
    check(it != adapters.end(), "missing Deribit adapter");
    auto envelope = [](Json result) {
        return Response{Json{{"jsonrpc", "2.0"}, {"result", result}}, 1, 2, {}};
    };
    Json spot = {{"instrument_name", "BTC_USDC"},
                 {"instrument_id", 456},
                 {"kind", "spot"},
                 {"base_currency", "BTC"},
                 {"quote_currency", "USDC"},
                 {"is_active", true},
                 {"state", "open"},
                 {"is_cbe_routed", true},
                 {"tick_size", "0.0001"},
                 {"min_trade_amount", "0.000001"}};
    Json future = {{"instrument_name", "BTC-PERPETUAL"},
                   {"instrument_id", 123},
                   {"kind", "future"},
                   {"base_currency", "BTC"},
                   {"quote_currency", "USD"},
                   {"is_active", true},
                   {"state", "open"},
                   {"settlement_period", "perpetual"},
                   {"settlement_currency", "BTC"},
                   {"instrument_type", "reversed"},
                   {"contract_size", "10.0"},
                   {"min_trade_amount", "10.0"},
                   {"tick_size", "0.5"}};
    auto dated = future;
    dated.update(Json{{"instrument_name", "BTC_USDC-25DEC26"},
                      {"instrument_type", "linear"},
                      {"settlement_period", "month"},
                      {"expiration_timestamp", 1798185600000LL},
                      {"settlement_currency", "USDC"},
                      {"quote_currency", "USDC"},
                      {"contract_size", "0.0001"},
                      {"state", "locked"}});
    auto catalog = it->catalog([&](const string &url) {
        if (url.find("kind=spot") != string::npos)
            return envelope(Json::array({spot}));
        return envelope(Json::array({future, dated}));
    });
    check(catalog.complete && catalog.markets.size() == 3, "Deribit product coverage");
    check(catalog.markets[0].tradable && catalog.markets[0].details.at("liquidity_source") == "coinbase",
          "Deribit routed spot liquidity");
    const auto &perp = catalog.markets[1];
    bool attempted = false, unavailable = false;
    try {
        (void)it->trades(
            [&](const string &) {
                attempted = true;
                return envelope(Json::object());
            },
            catalog.markets[0], 1);
    } catch (const std::exception &) {
        unavailable = true;
    }
    check(unavailable && !attempted, "Deribit routed tape should be unavailable without a request");
    check(perp.type == "swap" && perp.details.at("inverse") == true &&
              perp.details.at("amount_unit") == "USD" && perp.details.at("settle") == "BTC",
          "Deribit inverse notional");
    check(!catalog.markets[2].tradable && catalog.markets[2].type == "future" &&
              catalog.markets[2].details.at("amount_unit") == "BTC",
          "Deribit linear and locked market");
    auto partial = it->catalog([&](const string &url) {
        if (url.find("kind=spot") != string::npos)
            return Response{Json{{"jsonrpc", "2.0"}, {"error", Json::object()}}, 1, 2, {}};
        return envelope(Json::array({future, Json::object()}));
    });
    check(!partial.complete && partial.markets.size() == 1 && partial.issues.size() == 2,
          "Deribit partial catalog lost evidence");

    auto book_response = parse_wire(
        R"({"instrument_name":"BTC-PERPETUAL","state":"open","timestamp":1700000000123,"bids":[[100.5000000001,10.0]],"asks":[[101.5,20]]})");
    auto book = it->book([&](const string &) { return envelope(book_response); }, perp);
    check(book.bids[0][0] == "100.5000000001" && book.exchange_ms == 1700000000123LL,
          "Deribit book precision");
    book_response["instrument_name"] = "BTC_USDC";
    bool rejected = false;
    try {
        (void)it->book([&](const string &) { return envelope(book_response); }, perp);
    } catch (const std::exception &) {
        rejected = true;
    }
    check(rejected, "Deribit mismatched book");
    auto fill = Json{{"instrument_name", perp.id}, {"trade_id", "t1"}, {"timestamp", 30},
                     {"price", "100.25"},          {"amount", "30.0"}, {"direction", "sell"}};
    auto newer = fill;
    newer.update(Json{{"timestamp", 31}, {"trade_id", "t2"}, {"direction", "buy"}});
    auto tape = it->trades(
        [&](const string &) { return envelope(Json{{"trades", Json::array({fill, newer})}}); }, perp, 1);
    check(tape.size() == 1 && tape[0].at("id") == "t2" && tape[0].at("amount") == "30.0" &&
              tape[0].at("side") == "buy",
          "Deribit taker tape");
}
