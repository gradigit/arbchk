namespace {
static void test_global_c_derivatives() {
    const auto adapters = global_c();
    auto at = [&](const string &id) -> const Adapter & {
        const auto it =
            std::find_if(adapters.begin(), adapters.end(), [&](const Adapter &a) { return a.id == id; });
        require_c(it != adapters.end(), "missing derivative adapter");
        return *it;
    };
    const auto &mx = at("mexcfutures");
    auto mxrow = parse_wire(
        R"({"symbol":"BTC_USD","baseCoin":"BTC","quoteCoin":"USD","settleCoin":"BTC","futureType":1,
               "apiAllowed":true,"state":0,"contractSize":100,"preMarket":false})");
    auto mxbody = Json{{"success", true}, {"code", 0}, {"data", Json::array({mxrow, nullptr})}};
    auto mxcat = mx.catalog(fixed_c(mxbody));
    require_c(!mxcat.complete && mxcat.markets.size() == 1, "MEXC partial derivatives catalog");
    const auto &inverse = mxcat.markets.front();
    require_c(inverse.tradable && inverse.type == "swap" && inverse.details.at("inverse") == true &&
                  inverse.details.at("contract_size_currency") == "USD" &&
                  inverse.details.at("amount_unit") == "contracts",
              "MEXC inverse contract units");
    auto preopen = mxbody;
    preopen["data"][0]["openingTime"] = 1700000000020LL;
    require_c(!mx.catalog(fixed_c(preopen)).markets.at(0).tradable, "MEXC pre-open derivative");
    mxbody["data"][0]["state"] = 1;
    require_c(!mx.catalog(fixed_c(mxbody)).markets.at(0).tradable, "MEXC restricted state");
    mxbody["success"] = false;
    expect_c_failure([&] { mx.catalog(fixed_c(mxbody)); });
    auto mxbook = parse_wire(R"({"success":true,"code":0,"data":{"asks":[[100.00000000000000002,2,1]],
                              "bids":[[100.00000000000000001,4,2]],"timestamp":1700000000001}})");
    auto book = mx.book(fixed_c(mxbook), inverse);
    require_c(book.asks.at(0).at(0) == "100.00000000000000002" && book.bids.at(0).at(1) == "4" &&
                  book.exchange_ms == 1700000000001LL,
              "MEXC derivative exact depth");
    auto mxtrades = parse_wire(R"({"code":0,"success":true,"data":[{"p":"1","v":2,"T":2,"t":1700000000000},
                             {"p":"2","v":3,"T":1,"i":"7000","t":1700000000001}]})");
    const auto mxt = mx.trades(fixed_c(mxtrades), inverse, 2);
    require_c(mxt.at(0).at("side") == "buy" && mxt.at(1).at("side") == "sell" && mxt.at(1).at("id").is_null(),
              "MEXC derivative tape ordering and side");

    const auto &linear = at("htxlinear");
    auto row = parse_wire(
        R"({"contract_code":"BTC-USDT-261211","symbol":"BTC","trade_partition":"USDT","pair":"BTC-USDT",
                     "business_type":"futures","delivery_date":"20261211","delivery_time":"1796976000000","contract_size":0.001,"contract_status":1})");
    auto hbody = Json{{"status", "ok"}, {"data", Json::array({row})}};
    auto ht = linear.catalog([&](const string &url) {
        require_c(url.find("business_type=all") != string::npos, "HTX delivery omitted");
        return Response{hbody, 0, 0, {}};
    });
    const auto &dated = ht.markets.at(0);
    require_c(dated.type == "future" && dated.tradable &&
                  dated.details.at("contract_size_currency") == "BTC" &&
                  dated.details.at("expiry_ms") == 1796976000000LL,
              "HTX linear dated contract");
    auto htbook = parse_wire(R"({"status":"ok","ch":"market.BTC-USDT-261211.depth.step0","ts":1700000000020,
                                "tick":{"ts":1700000000000,"asks":[["5","6"]],"bids":[["4","7"]]}})");
    require_c(linear.book(fixed_c(htbook), dated).exchange_ms == 1700000000000LL, "HTX book timestamp");
    htbook["ch"] = "market.ETH-USDT.depth.step0";
    expect_c_failure([&] { linear.book(fixed_c(htbook), dated); });
    auto htrades = parse_wire(R"({"status":"ok","ch":"market.BTC-USDT-261211.trade.detail","data":[{"data":[
                  {"id":1001367866226340000,"ts":1700000000002,"price":"5","amount":"2","quantity":"0.002","direction":"buy"}]}]})");
    const auto htr = linear.trades(fixed_c(htrades), dated, 1).at(0);
    require_c(htr.at("amount") == "2" && htr.at("id") == "1001367866226340000", "HTX volume in contracts");
    require_c(!at("htxdelivery").catalog(fixed_c(hbody)).complete,
              "HTX inverse delivery rejects a linear contract");
    hbody["data"][0]["contract_code"] = "BTC261211";
    auto ih = at("htxdelivery").catalog(fixed_c(hbody)).markets.at(0);
    require_c(ih.type == "future" && ih.quote == "USD" && ih.details.at("settle") == "BTC",
              "HTX inverse delivery");
    auto swaprow =
        parse_wire(R"({"contract_code":"BTC-USD","symbol":"BTC","contract_size":100,"contract_status":3})");
    auto is =
        at("htxinverse").catalog(fixed_c({{"status", "ok"}, {"data", Json::array({swaprow})}})).markets.at(0);
    require_c(!is.tradable && is.type == "swap" && is.details.at("inverse") == true,
              "HTX suspended inverse swap");

    const auto &bx = at("bingxswap");
    auto bxc =
        parse_wire(R"({"code":0,"data":[{"symbol":"BTC-USDT","asset":"BTC","currency":"USDT","size":"0.0001",
                                               "status":1,"apiStateOpen":"true","apiStateClose":"true"}]})");
    const auto bm = bx.catalog(fixed_c(bxc)).markets.at(0);
    require_c(bm.tradable && bm.details.at("amount_unit") == "base", "BingX derivative base units");
    auto offline = bxc;
    offline["data"][0]["offTime"] = 1699999999999LL;
    require_c(!bx.catalog(fixed_c(offline)).markets.at(0).tradable, "BingX offline derivative");
    bxc["data"][0]["apiStateClose"] = "false";
    require_c(!bx.catalog(fixed_c(bxc)).markets.at(0).tradable, "BingX close disabled");
    auto bxt =
        parse_wire(R"({"code":0,"data":[{"time":1700000000001,"qty":"0.031","quoteQty":"999","price":"3000",
                           "isBuyerMaker":true,"fillId":"001"},{"time":1700000000000,"qty":"0.1","price":"2999","isBuyerMaker":false}]})");
    auto bt = bx.trades(fixed_c(bxt), bm, 1);
    require_c(bt.size() == 1 && bt.at(0).at("amount") == "0.031" && bt.at(0).at("side") == "sell" &&
                  bt.at(0).at("id") == "001",
              "BingX trade limit and maker side");

    const auto &coin = at("bingxinverse");
    const auto bc = parse_wire(R"({"code":0,"data":[{"symbol":"BTC-USD","status":1,"timeOnline":1600000000000,
                   "minTickSize":"10","minQty":"1.00000000","minTradeValue":"10"}]})");
    const auto cm = coin.catalog([&](const string &url) {
                            require_c(url.find("/cswap/v1/market/contracts?timestamp=") != string::npos,
                                      "BingX coin-margined discovery path");
                            return Response{bc, 1700000000000, 1700000000010, {}};
                        })
                        .markets.at(0);
    require_c(cm.tradable && cm.type == "swap" && cm.details.at("inverse") == true &&
                  cm.details.at("settle") == "BTC" && cm.details.at("min_contract_value_usd") == "10" &&
                  !cm.details.contains("contract_size") &&
                  cm.details.at("public_rest_recent_trades") == false &&
                  cm.details.at("amount_unit") == "venue_native_unknown" &&
                  cm.details.at("min_quantity_unit") == "contracts",
              "BingX coin-margined market metadata");
    auto cbook = parse_wire(
        R"({"code":0,"data":{"T":1700000000000,"asks":[["102","2"],["101","3"]],"bids":[["99","4"]]}})");
    auto cb = coin.book(fixed_c(cbook), cm);
    require_c(cb.exchange_ms == 1700000000000 && cb.asks.at(0).at(0) == "101", "BingX coin-margined depth");
    cbook["data"]["ts"] = 1700000000001LL;
    expect_c_failure([&] { coin.book(fixed_c(cbook), cm); });
    cbook["data"].erase("T");
    require_c(coin.book(fixed_c(cbook), cm).exchange_ms == 1700000000001LL, "BingX CSwap documented ts");
    bool network_used = false;
    Get no_tape = [&](const string &) {
        network_used = true;
        return Response{};
    };
    expect_c_failure([&] { coin.trades(no_tape, cm, 1); });
    require_c(coin.trades(no_tape, cm, 0).empty() && !network_used,
              "BingX unsupported Coin-M tape must not query another surface");

    const auto &xt = at("xtinverse");
    auto xc = parse_wire(
        R"({"returnCode":0,"result":[{"symbol":"btc_usd","baseCoin":"btc","quoteCoin":"usd","productType":"perpetual",
                        "underlyingType":"COIN_BASED","contractSize":"100","tradeSwitch":true,"openSwitch":true,"isOpenApi":true,
                        "deliveryCompletion":false,"state":0,"supportOrderType":"LIMIT,MARKET"}]})");
    auto xm = xt.catalog(fixed_c(xc)).markets.at(0);
    require_c(xm.tradable && xm.details.at("settle") == "BTC" &&
                  xm.details.at("contract_size_currency") == "USD",
              "XT inverse currency");
    auto with_history = xc;
    for (const bool completion : {false, true}) {
        auto old = with_history.at("result").at(0);
        old["symbol"] = completion ? "btc_usd_230331" : "btc_usd_230630";
        old["productType"] = "futures";
        old["deliveryCompletion"] = completion;
        old["deliveryDate"] = 1688112000000LL;
        with_history["result"].push_back(old);
    }
    const auto current = xt.catalog(fixed_c(with_history));
    require_c(current.complete && current.markets.size() == 1 && current.markets.at(0).id == xm.id,
              "XT historical deliveries excluded");
    xc["result"][0]["supportOrderType"] = "LIMIT,STOP_MARKET";
    require_c(!xt.catalog(fixed_c(xc)).markets.at(0).tradable, "XT market-only order allowlist");
    require_c(!at("xtlinear").catalog(fixed_c(xc)).complete, "XT wrong product surface");
    auto xtb = parse_wire(
        R"({"returnCode":0,"result":{"s":"btc_usd","a":[["101","2"]],"b":[["99","3"]],"t":1700000000001}})");
    require_c(xt.book(fixed_c(xtb), xm).asks.at(0).at(0) == "101", "XT depth side");
    xtb["result"]["s"] = "eth_usd";
    expect_c_failure([&] { xt.book(fixed_c(xtb), xm); });
    auto xtt = parse_wire(
        R"({"returnCode":0,"result":[{"s":"btc_usd","t":1700000000000,"p":"100","a":"2","m":"ASK"}]})");
    const auto raw = xt.trades(fixed_c(xtt), xm, 5).at(0);
    require_c(raw.at("id").is_null() && raw.at("exchange_side") == "ASK" && raw.at("side").is_null(),
              "XT native trade side");
}
} // namespace
