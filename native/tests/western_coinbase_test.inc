void test_coinbase_adapter() {
    const auto adapters = western();
    const auto it =
        std::find_if(adapters.begin(), adapters.end(), [](const Adapter &a) { return a.id == "coinbase"; });
    if (it == adapters.end())
        throw std::runtime_error("Coinbase adapter missing");
    const auto &cb = *it;
    auto check = [](bool condition, const char *message) {
        if (!condition)
            throw std::runtime_error(message);
    };
    const Json spot = {{"product_id", "BTC-USD"},
                       {"base_currency_id", "BTC"},
                       {"quote_currency_id", "USD"},
                       {"product_type", "SPOT"},
                       {"product_venue", "CBE"},
                       {"status", "online"},
                       {"alias", ""},
                       {"is_disabled", false},
                       {"trading_disabled", false},
                       {"cancel_only", false},
                       {"limit_only", false},
                       {"post_only", false},
                       {"view_only", false},
                       {"auction_mode", false},
                       {"base_increment", "0.00000001"}};
    auto page = [](const Json &products, const string &cursor = "") {
        return Response{Json{{"products", products},
                             {"pagination", {{"has_next", !cursor.empty()}, {"next_cursor", cursor}}}},
                        100,
                        110,
                        {}};
    };
    auto fixture = [&](const string &url) {
        if (url.find("product_type=SPOT") != string::npos) {
            if (url.find("cursor=") == string::npos)
                return page(Json::array({spot}), "c+/=");
            if (url.find("cursor=c%2B%2F%3D") == string::npos &&
                url.find("cursor=c%2b%2f%3d") == string::npos)
                throw std::runtime_error("cursor was not encoded");
            auto alias = spot, restricted = spot, missing_flag = spot;
            alias.update(
                Json{{"product_id", "BTC-USDC"}, {"quote_currency_id", "USDC"}, {"alias", "BTC-USD"}});
            restricted.update(
                Json{{"product_id", "ETH-USD"}, {"base_currency_id", "ETH"}, {"limit_only", true}});
            missing_flag.update(Json{{"product_id", "ALT-USD"}, {"base_currency_id", "ALT"}});
            missing_flag.erase("trading_disabled");
            auto delisted = spot;
            delisted.update(Json{{"product_id", "OLD-USD"}, {"status", "delisted"}});
            return page(Json::array({alias, restricted, missing_flag, delisted}));
        }
        const bool perpetual = url.find("contract_expiry_type=PERPETUAL") != string::npos;
        if (!perpetual && url.find("contract_expiry_type=EXPIRING") == string::npos)
            throw std::runtime_error("futures expiry family missing");
        auto f = spot;
        f.update(Json{{"product_type", "FUTURE"},
                      {"product_id", perpetual ? "BTC-PERP-INTX" : "BIP-20DEC30-CDE"},
                      {"product_venue", perpetual ? "INTX" : "FCM"},
                      {"status", ""},
                      {"base_currency_id", ""},
                      {"fcm_trading_session_details", {{"is_session_open", true}}},
                      {"future_product_details",
                       {{"contract_size", "0.01"},
                        {"contract_root_unit", "BTC"},
                        {"contract_expiry_type", perpetual ? "PERPETUAL" : "EXPIRING"}}}});
        return page(Json::array({f}));
    };
    const auto cat = cb.catalog(fixture);
    check(cat.complete && cat.markets.size() == 6, "Coinbase collection failed to exhaust product families");
    check(cat.markets[0].tradable && !cat.markets[1].tradable && !cat.markets[2].tradable &&
              !cat.markets[3].tradable,
          "Coinbase taker eligibility failed closed");
    check(cat.markets[1].quote == "USDC", "Coinbase alias lost native quote");
    check(cat.markets[0].details.at("size_step") == "0.00000001", "Coinbase spot base increment was lost");
    check(cat.markets[4].tradable && cat.markets[4].base == "BTC" && cat.markets[4].type == "future" &&
              cat.markets[5].type == "swap" && cat.markets[5].details.at("amount_unit") == "contracts",
          "Coinbase futures were classified incorrectly");
    auto repeated = cb.catalog([&](const string &url) {
        if (url.find("product_type=SPOT") != string::npos)
            return page(Json::array({spot}), "repeat");
        if (url.find("contract_expiry_type=EXPIRING") != string::npos)
            return page(Json::array());
        return fixture(url);
    });
    check(!repeated.complete && repeated.markets.size() == 1 && repeated.markets.at(0).type == "swap",
          "Coinbase ambiguous product remained in the catalog or healthy product was lost");
    auto incomplete = cb.catalog([&](const string &url) {
        if (url.find("product_type=SPOT") != string::npos)
            return page(Json::array({nullptr, spot}));
        throw std::runtime_error("other market family offline");
    });
    check(!incomplete.complete && incomplete.markets.size() == 1,
          "Coinbase corrupt catalog discarded a valid product");
    const auto m = cat.markets.front();
    int direct_requests = 0;
    Json focused_row = spot;
    auto focused = [&](const string &url) {
        ++direct_requests;
        check(url == "https://api.coinbase.com/api/v3/brokerage/market/products/BTC-USD",
              "unexpected focused request");
        return Response{focused_row, 100, 110, {}};
    };
    check(cb.spot_catalog(focused, "BTC", "USD").markets.at(0).tradable && direct_requests == 1,
          "Coinbase focused lookup did not resolve one spot product in one request");
    focused_row["alias"] = "BTC-USDC";
    check(!cb.spot_catalog(focused, "BTC", "USD").markets.at(0).tradable,
          "direct lookup ignored the alias gate");
    focused_row["alias"] = "";
    focused_row.erase("view_only");
    check(!cb.spot_catalog(focused, "BTC", "USD").markets.at(0).tradable,
          "direct lookup failed open on missing restriction");
    focused_row["status"] = "delisted";
    check(cb.spot_catalog(focused, "BTC", "USD").markets.empty(), "direct lookup exposed delisted product");
    for (const auto *key :
         {"product_id", "product_type", "product_venue", "base_currency_id", "quote_currency_id"}) {
        focused_row = spot;
        focused_row[key] = "unexpected";
        bool mismatch = false;
        try {
            (void)cb.spot_catalog(focused, "BTC", "USD");
        } catch (const std::exception &) {
            mismatch = true;
        }
        check(mismatch, "direct Coinbase quote lookup accepted mismatched product metadata");
    }
    Json pb = {
        {"product_id", m.id},
        {"time", "2023-11-14T22:14:29.243956Z"},
        {"bids", Json::array({Json{{"price", "100.00000000000000001"}, {"size", "2"}}})},
        {"asks", Json::array({Json{{"price", "100.00000000000000002"}, {"size", "1.2345678999999999"}}})}};
    auto book = [&] {
        return cb.book([&](const string &) { return Response{Json{{"pricebook", pb}}, 5, 6, 4}; }, m);
    };
    const auto snapshot = book();
    check(snapshot.bids[0][0] == "100.00000000000000001" && snapshot.asks[0][0] == "100.00000000000000002" &&
              snapshot.exchange_ms == 1700000069243 && snapshot.transport.http_ms == 4,
          "Coinbase book lost exact price or timestamps");
    pb["product_id"] = "ALT-USD";
    bool rejected = false;
    try {
        (void)book();
    } catch (const std::exception &) {
        rejected = true;
    }
    check(rejected, "Coinbase accepted mismatched pricebook product ID");
    const Json trade = {{"trade_id", "5"},
                        {"product_id", m.id},
                        {"time", "2023-11-14T22:14:28Z"},
                        {"price", "12.001000000000001"},
                        {"size", "5"},
                        {"side", "BUY"}};
    Json newer = trade;
    newer.update(Json{{"trade_id", "6"}, {"side", "SELL"}, {"time", "2023-11-14T22:14:29Z"}});
    auto tape = cb.trades(
        [&](const string &) { return Response{Json{{"trades", Json::array({trade, newer})}}, 5, 6, {}}; }, m,
        1);
    check(tape.size() == 1 && tape[0].at("id") == "6" && tape[0].at("side") == "buy",
          "Coinbase tape lost newest trade or maker-to-taker side");
}
