static void test_global_c_bingxt() {
    auto ensure = [](bool condition, const char *message) {
        if (!condition)
            throw std::runtime_error(message);
    };
    auto get_fixture = [](Json data) -> Get {
        return [data = std::move(data)](const string &) {
            return Response{data, 1700000000000LL, 1700000000010LL, {}};
        };
    };
    const auto adapters = global_c();
    for (bool bing : {true, false}) {
        const string name = bing ? "bingx" : "xt";
        auto found =
            std::find_if(adapters.begin(), adapters.end(), [&](const Adapter &a) { return a.id == name; });
        ensure(found != adapters.end(), "missing BingX/XT spot adapter");
        auto wrap = [&](Json payload) {
            return bing ? Json{{"code", 0}, {"data", std::move(payload)}}
                        : Json{{"rc", 0}, {"result", std::move(payload)}};
        };
        Json active = bing ? Json{{"symbol", "ABC-OLD-USDT"},
                                  {"status", 1},
                                  {"apiStateBuy", true},
                                  {"apiStateSell", true}}
                           : Json{{"symbol", "abc_usdt"},
                                  {"baseCurrency", "abc"},
                                  {"quoteCurrency", "usdt"},
                                  {"state", "ONLINE"},
                                  {"tradingEnabled", true},
                                  {"openapiEnabled", true},
                                  {"orderTypes", {"LIMIT", "MARKET"}}};
        if (bing) {
            active.update(Json{{"minQty", "0.1"},
                               {"maxQty", "90"},
                               {"stepSize", "0.1"},
                               {"minNotional", "1"},
                               {"maxMarketNotional", "10"},
                               {"maxNotional", "20"}});
        } else {
            active["quantityPrecision"] = 5;
            active["filters"] =
                Json::array({Json{{"filter", "QUANTITY"}, {"min", "0.1"}, {"max", "90"}, {"tickSize", "0.1"}},
                             Json{{"filter", "QUOTE_QTY"}, {"min", "1"}}});
        }
        auto with_rows = [&](Json rows) { return get_fixture(wrap(Json{{"symbols", std::move(rows)}})); };
        const auto partial = found->catalog(with_rows(Json::array({active, Json{{"symbol", "bad"}}})));
        ensure(!partial.complete && partial.markets.size() == 1, "malformed catalog row changed siblings");
        const auto market = partial.markets[0];
        ensure(market.tradable && market.base == (bing ? "ABC-OLD" : "ABC") && market.quote == "USDT",
               "spot catalog identity or active state");
        ensure(market.details.at("min_size") == "0.1" && market.details.at("max_size") == "90" &&
                   market.details.at("size_step") == "0.1" && market.details.at("min_notional") == "1" &&
                   (!bing || market.details.at("max_notional") == "10"),
               "spot order bounds");
        if (!bing) {
            auto incompatible = active;
            incompatible["quantityPrecision"] = 0;
            incompatible["filters"].push_back(
                Json{{"filter", "PROTECTION_MARKET"}, {"maxDeviation", "0.02"}});
            const auto constrained = found->catalog(with_rows(Json::array({incompatible})));
            ensure(!constrained.markets.at(0).tradable &&
                       constrained.markets.at(0).details.at("price_protection_unchecked") == true,
                   "XT precision conflict or unpriced protection");
            auto corrupted = active;
            corrupted["filters"][0]["tickSize"] = "-1";
            auto bad_lots = found->catalog(with_rows(Json::array({corrupted})));
            ensure(!bad_lots.complete && bad_lots.markets.empty(), "negative XT lot grid accepted");
            corrupted = active;
            corrupted["filters"].push_back(Json{{"filter", "QUANTITY"}, {"tickSize", "10"}});
            bad_lots = found->catalog(with_rows(Json::array({corrupted})));
            ensure(!bad_lots.complete && bad_lots.markets.empty(), "conflicting XT lot grids accepted");
        }
        auto restricted = active;
        restricted[bing ? "apiStateSell" : "openapiEnabled"] = false;
        const auto limited = found->catalog(with_rows(Json::array({restricted})));
        ensure(limited.complete && !limited.markets.at(0).tradable, "one-way or API-closed pair accepted");
        const auto conflicts = found->catalog(with_rows(Json::array({active, restricted})));
        ensure(!conflicts.complete && conflicts.markets.empty(), "conflicting symbol retained");
        bool threw = false;
        try {
            Json bad = wrap(Json{{"symbols", Json::array({active})}});
            bad[bing ? "code" : "rc"] = 2;
            found->catalog(get_fixture(bad));
        } catch (const std::exception &) {
            threw = true;
        }
        ensure(threw, "successful HTTP body containing exchange error accepted");
        Json depth = {{"bids", Json::array({Json::array({"2.123456789012345678", "0.12"})})},
                      {"asks", Json::array({Json::array({"4", "0.1"}), Json::array({"3", "0.1"})})},
                      {bing ? "ts" : "timestamp", 1700000000000LL}};
        const Book book = found->book(get_fixture(wrap(depth)), market);
        ensure(book.exchange_ms == 1700000000000LL && book.bids.at(0).at(0) == "2.123456789012345678",
               "spot book lost tick precision or exchange time");
        depth["symbol"] = "WRONG";
        threw = false;
        try {
            found->book(get_fixture(wrap(depth)), market);
        } catch (const std::exception &) {
            threw = true;
        }
        ensure(threw, "wrong response symbol accepted");
        Json trade = {{bing ? "id" : "i", 9007199254740993ULL},
                      {bing ? "time" : "t", 1700000000000LL},
                      {bing ? "price" : "p", "2.123456789012345678"},
                      {bing ? "qty" : "q", "0.001"},
                      {bing ? "buyerMaker" : "b", true}};
        auto next = trade;
        next[bing ? "time" : "t"] = 1700000000001LL;
        next[bing ? "buyerMaker" : "b"] = false;
        const auto tape = found->trades(get_fixture(wrap(Json::array({trade, next}))), market, 2);
        ensure(tape.size() == 2 && tape[0]["side"] == "buy" && tape[1]["side"] == "sell" &&
                   tape[1]["id"] == "9007199254740993" && tape[1]["price"] == "2.123456789012345678",
               "spot tape precision, recency or aggressor side");
        trade[bing ? "qty" : "q"] = "-1";
        threw = false;
        try {
            found->trades(get_fixture(wrap(Json::array({trade}))), market, 1);
        } catch (const std::exception &) {
            threw = true;
        }
        ensure(threw, "negative trade quantity accepted");
    }
}
