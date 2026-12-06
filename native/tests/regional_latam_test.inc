void test_latam() {
    auto all = arb::regional();
    auto venue = [&](const string &id) -> const Adapter & {
        for (const auto &a : all)
            if (a.id == id)
                return a;
        throw std::runtime_error("missing regional adapter: " + id);
    };
    auto payload = [](Json x) -> Get { return [x](const string &) { return Response{x, 1, 2, {}}; }; };
    auto check = [](bool test, const char *error) {
        if (!test)
            throw std::runtime_error(error);
    };
    auto fails = [&](const auto &op) {
        try {
            op();
        } catch (const std::exception &) {
            return;
        }
        throw std::runtime_error("invalid LatAm response passed");
    };
    const Json bitso_market = {{"book", "btc_mxn"},    {"minimum_amount", "0.0001"}, {"maximum_amount", "50"},
                               {"minimum_value", "5"}, {"maximum_value", "800000"},  {"tick_size", "0.01"}};
    const auto &bs = venue("bitso");
    auto bc = bs.catalog(payload({{"success", true}, {"payload", Json::array({bitso_market})}}));
    check(bc.complete && bc.markets.size() == 1, "Bitso catalog");
    const auto &bm = bc.markets.at(0);
    check(bm.base == "BTC" && bm.quote == "MXN" && !bm.tradable && bm.details.at("min_notional") == "5",
          "Bitso rules");
    auto trade =
        Json{{"book", "btc_mxn"},          {"tid", 123},        {"maker_side", "buy"},
             {"price", "100.00000001"}, {"amount", "0.123"}, {"created_at", "2023-11-14T22:13:21+0000"}};
    auto bt = bs.trades(payload({{"success", true}, {"payload", Json::array({trade})}}), bm, 1);
    check(bt.at(0).at("side") == "sell" && bt.at(0).at("time_ms") == iso_ms("2023-11-14T22:13:21Z") &&
              bt.at(0).at("price") == "100.00000001",
          "Bitso maker side or offset");
    trade["book"] = "eth_mxn";
    fails([&] { bs.trades(payload({{"success", true}, {"payload", Json::array({trade})}}), bm, 1); });
    fails([&] { bs.catalog(payload({{"success", false}, {"payload", Json::array({bitso_market})}})); });

    const auto &fox = venue("foxbit");
    Json fm = {{"symbol", "btcbrl"},           {"base", {{"symbol", "btc"}}},
               {"quote", {{"symbol", "brl"}}}, {"order_type", {"LIMIT", "MARKET"}},
               {"quantity_min", "0.001"},      {"quantity_increment", "0.0001"},
               {"price_increment", "1.0"}};
    auto fc = fox.catalog(payload({{"data", Json::array({fm})}}));
    check(fc.complete && fc.markets.at(0).tradable && fc.markets.at(0).details.at("size_step") == "0.0001",
          "Foxbit market authorization");
    fm["order_type"] = Json::array({"LIMIT"});
    check(!fox.catalog(payload({{"data", Json::array({fm})}})).markets.at(0).tradable,
          "Foxbit limit-only eligible");
    Json levels = {{"bids", Json::array({Json::array({"100", "2"})})},
                   {"asks", Json::array({Json::array({"101", "3"})})},
                   {"timestamp", 1700000000000LL}};
    auto book = fox.book(payload(levels), fc.markets.at(0));
    check(book.exchange_ms == 1700000000000LL && book.bids.at(0).at(1) == "2", "Foxbit book");
    auto ft = fox.trades(payload({{"data", Json::array({Json{{"id", 2},
                                                             {"price", "100"},
                                                             {"volume", "0.2"},
                                                             {"taker_side", "SELL"},
                                                             {"created_at", "2023-11-14T22:13:21.001Z"}}})}}),
                         fc.markets.at(0), 1);
    check(ft.at(0).at("side") == "sell" && ft.at(0).at("amount") == "0.2", "Foxbit taker trade");

    const auto &buda = venue("buda");
    Json bdm = {{"id", "BTC-CLP"},         {"base_currency", "BTC"},
                {"quote_currency", "CLP"}, {"minimum_order_amount", {"0.0001", "BTC"}},
                {"disabled", false},       {"illiquid", false}};
    auto bdc = buda.catalog(payload({{"markets", Json::array({bdm})}}));
    check(bdc.complete && bdc.markets.at(0).tradable && bdc.markets.at(0).quote == "CLP", "Buda catalog");
    bdm["disabled"] = true;
    check(!buda.catalog(payload({{"markets", Json::array({bdm})}})).markets.at(0).tradable,
          "Buda disabled status");
    bdm["minimum_order_amount"][1] = "CLP";
    check(!buda.catalog(payload({{"markets", Json::array({bdm})}})).complete, "Buda invalid minimum asset");
    auto buda_tape = buda.trades(
        payload({{"trades",
                  {{"market_id", "BTC-CLP"},
                   {"entries", Json::array({Json::array({"1700000000000", "0.67", "50000000", "sell"})})}}}}),
        bdc.markets.at(0), 1);
    check(buda_tape.at(0).at("amount") == "0.67" && buda_tape.at(0).at("price") == "50000000" &&
              buda_tape.at(0).at("side").is_null(),
          "Buda tuple units and ambiguous direction");
}
