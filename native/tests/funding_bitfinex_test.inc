void bitfinex_cases() {
    using namespace arb;
    const Json response = Json::parse(R"([
        [["UST","USDt"],["TESTBTC","BTC"],["WBT","WBTC"],["WHBT","WBT"]],
        [["BITCOIN",["BTC"]],["TETHERUSE",["UST"]],["TETHERUSX",["UST"]],
         ["TETHERUSL",["UST"]],["WBT",["WBT"]],["WHITEBIT",["WHBT"]],
         ["WIRE",["USD","EUR"]]],
        [["BITCOIN",1,1],["TETHERUSE",1,0],["TETHERUSX","1",true],["WBT",0,1]]
    ])");
    auto scan = [](const string &asset, const Json &payload) {
        return funding(Get([&](const string &url) {
                           if (url != "https://api-pub.bitfinex.com/v2/conf/pub:map:currency:sym,"
                                      "pub:map:tx:method,pub:info:tx:status")
                               throw std::runtime_error("unexpected Bitfinex funding URL");
                           return Response{payload, 1000, 1002, 1001};
                       }),
                       "bitfinex", asset);
    };
    const auto usdt = scan("USDT", response);
    const auto &routes = usdt.at("networks");
    if (usdt.at("currency_id") != "UST" || usdt.at("status") != "reported" || !usdt.at("deposit").is_null() ||
        !usdt.at("withdrawal").is_null() || routes.size() != 3 || routes[0].at("network") != "TETHERUSE" ||
        routes[0].at("deposit") != true || routes[0].at("withdrawal") != false ||
        !routes[1].at("deposit").is_null() || !routes[1].at("withdrawal").is_null() ||
        !routes[2].at("deposit").is_null() || !routes[2].at("withdrawal").is_null())
        throw std::runtime_error("Bitfinex failed method-level alias, direction or unknown flag test");
    if (scan("WBT", response).at("currency_id") != "WHBT" ||
        scan("WBTC", response).at("currency_id") != "WBT" ||
        scan("EUR", response).at("networks").at(0).at("network") != "WIRE" ||
        scan("UST", response).at("status") != "no_matching_record")
        throw std::runtime_error("Bitfinex matched a native code to the wrong public asset");

    Json conflicting = response;
    conflicting[1].push_back(Json::parse(R"(["ANOTHER_NETWORK",["TESTBTC"]])"));
    // A second native currency now shares the BTC display symbol. The report must
    // signal ambiguity before it publishes any of the otherwise valid directions.
    bool rejected = false;
    try {
        const auto report = scan("BTC", conflicting);
        rejected = report.value("status", "") != "reported" && report.at("networks").empty();
    } catch (const std::exception &) {
        rejected = true;
    }
    if (!rejected)
        throw std::runtime_error("Bitfinex ambiguous alias accepted");
}
