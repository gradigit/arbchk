void test_southeast() {
    auto adapters = arb::regional();
    auto find = [&](const string &id) -> const Adapter & {
        for (const auto &a : adapters)
            if (a.id == id)
                return a;
        throw std::runtime_error("missing regional adapter " + id);
    };
    auto http = [](string match, Json body) -> Get {
        return [match = std::move(match), body = std::move(body)](const string &url) {
            if (url.find(match) == string::npos)
                throw std::runtime_error("incorrect regional feed selection " + url);
            return Response{body, 1000, 1001, 1000};
        };
    };
    auto verify = [](bool value) {
        if (!value)
            throw std::runtime_error("regional matching-engine fixture");
    };
    Json r = {{"symbol", "BTC_IDR"},
              {"baseAsset", "BTC"},
              {"quoteAsset", "IDR"},
              {"type", 1},
              {"permissions", {"SPOT"}},
              {"orderTypes", {"MARKET"}},
              {"spotTradingEnable", 1},
              {"filters",
               Json::array(
                   {{{"filterType", "LOT_SIZE"}, {"minQty", "0.001"}, {"maxQty", "5"}, {"stepSize", "0.001"}},
                    {{"filterType", "NOTIONAL"}, {"minNotional", "10000"}, {"applyToMarket", false}}})}};
    auto cat = [&](const Adapter &a, const Json &row) {
        return a.catalog(http("common/symbols", Json{{"code", 0}, {"data", {{"list", Json::array({row})}}}}));
    };
    for (const string id : {"tokocrypto", "binancetr"}) {
        const auto &a = find(id);
        const auto c = cat(a, r);
        verify(c.complete && c.markets.size() == 1);
        const auto &m = c.markets.at(0);
        verify(m.tradable && m.details.at("liquidity_source") == "binance" &&
               m.details.at("min_notional") == "10000" && m.details.at("min_size") == "0.001");
        Json book = {{"bids", Json::array({Json::array({"1.00000000000000001", "1"})})},
                     {"asks", Json::array({Json::array({"2", "2"})})}};
        auto b = a.book(http("/api/v3/depth?symbol=BTCIDR", book), m);
        verify(b.bids.at(0).at(0) == "1.00000000000000001" && !b.exchange_ms);
        auto tape = a.trades(http("/api/v3/trades?symbol=BTCIDR", Json::array({{{"id", 1},
                                                                                {"price", "2"},
                                                                                {"qty", "3"},
                                                                                {"time", 1000000000000},
                                                                                {"isBuyerMaker", false}},
                                                                               {{"id", 2},
                                                                                {"price", "1"},
                                                                                {"qty", "3"},
                                                                                {"time", 1000000000001},
                                                                                {"isBuyerMaker", true}}})),
                             m, 1);
        verify(tape.size() == 1 && tape[0].at("side") == "sell" && tape[0].at("id") == "2");
        auto disabled = r;
        disabled["orderTypes"] = {"LIMIT"};
        verify(!cat(a, disabled).markets.at(0).tradable);
        disabled["symbol"] = "XXX_BTC";
        verify(!cat(a, disabled).complete);
        auto x = r, y = r;
        x["symbol"] = "AB_C";
        x["baseAsset"] = "AB";
        x["quoteAsset"] = "C";
        y["symbol"] = "A_BC";
        y["baseAsset"] = "A";
        y["quoteAsset"] = "BC";
        const auto ambiguous =
            a.catalog(http("common/symbols", Json{{"code", 0}, {"data", {{"list", Json::array({x, y})}}}}));
        verify(!ambiguous.complete && ambiguous.markets.empty());
        auto invalid = r;
        invalid["filters"][1]["minNotional"] = "-1";
        verify(cat(a, invalid).markets.empty());
        invalid = r;
        invalid["type"] = 4294967297ULL;
        verify(cat(a, invalid).markets.empty());
    }
    r["type"] = 3;
    const auto &toko = find("tokocrypto");
    auto next = cat(toko, r).markets.at(0);
    verify(!next.details.contains("liquidity_source") && next.details.at("tape_kind") == "aggregate");
    const auto trade = toko.trades(http("cloudme-toko.2meta.app/api/v1/aggTrades?symbol=BTCIDR",
                                        Json::array({{{"a", 2},
                                                      {"p", "2"},
                                                      {"q", "3"},
                                                      {"T", 1000000000000},
                                                      {"m", false},
                                                      {"f", 1},
                                                      {"l", 3}}})),
                                   next, 1)
                           .at(0);
    verify(trade.at("side") == "buy" && trade.at("last_trade_id") == "3" &&
           trade.at("tape_kind") == "aggregate");
    const auto &indo = find("indodax");
    auto info = Json{{"id", "bnxnewidr"},
                     {"symbol", "FORMIDR"},
                     {"traded_currency_unit", "FORM"},
                     {"base_currency", "idr"},
                     {"traded_currency", "bnxnew"},
                     {"is_market_suspended", 0},
                     {"is_maintenance", 0},
                     {"trade_min_base_currency", 10000},
                     {"quantity_increment", "0.00000001"}};
    const auto i = indo.catalog(http("api/pairs", Json::array({info}))).markets.at(0);
    verify(i.id == "bnxnewidr" && i.base == "FORM" && i.quote == "IDR" && i.tradable &&
           i.details.at("size_step") == "0.00000001");
    auto it = indo.trades(
        http("api.indodax.com/api/v2/trades?symbol=BNXNEWIDR", Json::array({{{"id", "72057594152464072"},
                                                                             {"price", "1"},
                                                                             {"qty", "2"},
                                                                             {"time", 1000000000000},
                                                                             {"isBestMatch", true}}})),
        i, 1);
    verify(it.at(0).at("side").is_null() && it.at(0).at("id") == "72057594152464072");
    info.erase("is_market_suspended");
    verify(!indo.catalog(http("api/pairs", Json::array({info}))).markets.at(0).tradable);
    info["traded_currency"] = "eth";
    verify(indo.catalog(http("api/pairs", Json::array({info}))).markets.empty());
}
