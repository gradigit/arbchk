// These public endpoints expose spot markets in their native quote currencies.
const Json &latam_array(const Json &rows) {
    if (!rows.is_array())
        throw std::runtime_error("invalid market data array");
    return rows;
}

const Json &bitso_payload(const Json &body) {
    if (body.at("success") != true)
        throw std::runtime_error("Bitso returned an API error");
    return body.at("payload");
}

Millis bitso_time(string stamp) {
    // Both ISO offset styles occur on the production tape.
    if (stamp.size() >= 24 && (stamp[stamp.size() - 5] == '+' || stamp[stamp.size() - 5] == '-'))
        stamp.insert(stamp.size() - 2, ":");
    return iso_ms(stamp);
}

Adapter bitso_spot() {
    const string root = "https://api.bitso.com/v3/";
    return {"bitso",
            "bitso",
            "https://docs.bitso.com/bitso-api/docs/list-available-books",
            [root](const Get &get) {
                const auto response = get(root + "available_books/");
                return map_catalog(bitso_payload(response.body), "book", [](const Json &row) {
                    auto id = txt(row, "book");
                    const auto split = id.find('_');
                    if (split == string::npos || split == 0 || split + 1 == id.size() ||
                        id.find('_', split + 1) != string::npos)
                        throw std::runtime_error("invalid Bitso product name");
                    Json rules = {{"min_size", scalar(row.at("minimum_amount"))},
                                  {"max_size", scalar(row.at("maximum_amount"))},
                                  {"min_notional", scalar(row.at("minimum_value"))},
                                  {"max_notional", scalar(row.at("maximum_value"))},
                                  {"price_tick", scalar(row.at("tick_size"))},
                                  {"eligibility_basis", "no per-market taker status"}};
                    return Market{id,
                                  upper(id.substr(0, split)),
                                  upper(id.substr(split + 1)),
                                  "spot",
                                  false,
                                  std::move(rules)};
                });
            },
            [root](const Get &get, const Market &market) {
                auto response = get(root + "order_book/?book=" + escape(market.id) + "&aggregate=true");
                const auto &body = bitso_payload(response.body);
                for (auto side : {"asks", "bids"})
                    for (const auto &level : latam_array(body.at(side)))
                        if (txt(level, "book") != market.id)
                            throw std::runtime_error("Bitso book mismatch");
                auto bids = object_levels(body.at("bids"), "price", "amount");
                auto asks = object_levels(body.at("asks"), "price", "amount");
                auto stamp = bitso_time(txt(body, "updated_at"));
                return make_book(std::move(response), std::move(bids), std::move(asks), stamp);
            },
            [root](const Get &get, const Market &market, int n) {
                auto response =
                    get(root + "trades/?book=" + escape(market.id) + "&limit=" + std::to_string(n));
                Json rows = Json::array();
                for (const auto &trade : latam_array(bitso_payload(response.body))) {
                    if (txt(trade, "book") != market.id)
                        throw std::runtime_error("Bitso trade product mismatch");
                    auto side = txt(trade, "maker_side");
                    if (side != "buy" && side != "sell")
                        throw std::runtime_error("invalid Bitso maker side");
                    rows.push_back({{"id", scalar(trade.at("tid"))},
                                    {"time_ms", bitso_time(txt(trade, "created_at"))},
                                    {"price", scalar(trade.at("price"))},
                                    {"amount", scalar(trade.at("amount"))},
                                    {"side", side == "buy" ? "sell" : "buy"}});
                }
                return recent(std::move(rows), n);
            }};
}

Adapter foxbit_spot() {
    const string root = "https://api.foxbit.com.br/rest/v3/markets";
    return {"foxbit",
            "foxbit",
            "https://docs.foxbit.com.br/rest/v3/",
            [root](const Get &get) {
                const auto response = get(root);
                return map_catalog(response.body.at("data"), "symbol", [](const Json &row) {
                    const auto &types = latam_array(row.at("order_type"));
                    const auto id = txt(row, "symbol"), base = txt(row.at("base"), "symbol"),
                               quote = txt(row.at("quote"), "symbol");
                    if (id != base + quote)
                        throw std::invalid_argument("inconsistent Foxbit market identity");
                    const bool market_orders =
                        std::find(types.begin(), types.end(), Json("MARKET")) != types.end();
                    Json rules = {{"min_size", scalar(row.at("quantity_min"))},
                                  {"size_step", scalar(row.at("quantity_increment"))},
                                  {"price_tick", scalar(row.at("price_increment"))},
                                  {"order_types", types}};
                    return Market{id, upper(base), upper(quote), "spot", market_orders, std::move(rules)};
                });
            },
            [root](const Get &get, const Market &market) {
                auto response = get(root + "/" + escape(market.id) + "/orderbook?depth=50");
                auto bids = pair_levels(response.body.at("bids"));
                auto asks = pair_levels(response.body.at("asks"));
                auto stamp = millis(response.body.at("timestamp"));
                return make_book(std::move(response), std::move(bids), std::move(asks), stamp);
            },
            [root](const Get &get, const Market &market, int n) {
                auto response =
                    get(root + "/" + escape(market.id) + "/trades/history?page_size=" + std::to_string(n));
                Json rows = Json::array();
                for (const auto &trade : latam_array(response.body.at("data"))) {
                    auto side = lower(txt(trade, "taker_side"));
                    if (side != "buy" && side != "sell")
                        throw std::runtime_error("invalid Foxbit taker side");
                    rows.push_back({{"id", scalar(trade.at("id"))},
                                    {"time_ms", iso_ms(txt(trade, "created_at"))},
                                    {"price", scalar(trade.at("price"))},
                                    {"amount", scalar(trade.at("volume"))},
                                    {"side", side}});
                }
                return recent(std::move(rows), n);
            }};
}

Adapter buda_spot() {
    const string root = "https://www.buda.com/api/v2/markets";
    return {"buda",
            "buda",
            "https://api.buda.com/en/",
            [root](const Get &get) {
                const auto response = get(root);
                return map_catalog(response.body.at("markets"), "id", [](const Json &row) {
                    const string base = txt(row, "base_currency"), quote = txt(row, "quote_currency");
                    const auto &minimum = latam_array(row.at("minimum_order_amount"));
                    if (minimum.size() != 2 || minimum.at(1) != base)
                        throw std::runtime_error("Buda minimum size unit mismatch");
                    Json rules = {{"min_size", scalar(minimum.at(0))},
                                  {"disabled", row.value("disabled", Json(nullptr))},
                                  {"illiquid", row.value("illiquid", Json(nullptr))}};
                    const bool enabled = rules.at("disabled") == false && rules.at("illiquid") == false;
                    const auto id = txt(row, "id");
                    if (id != upper(base) + "-" + upper(quote))
                        throw std::invalid_argument("inconsistent Buda market identity");
                    return Market{id, upper(base), upper(quote), "spot", enabled, std::move(rules)};
                });
            },
            [root](const Get &get, const Market &market) {
                auto response = get(root + "/" + escape(market.id) + "/order_book");
                const auto &body = response.body.at("order_book");
                if (body.contains("market_id") && body.at("market_id") != market.id)
                    throw std::runtime_error("Buda book mismatch");
                auto bids = pair_levels(body.at("bids")), asks = pair_levels(body.at("asks"));
                return make_book(std::move(response), std::move(bids), std::move(asks));
            },
            [root](const Get &get, const Market &market, int n) {
                auto response = get(root + "/" + escape(market.id) + "/trades?limit=" + std::to_string(n));
                const auto &body = response.body.at("trades");
                if (txt(body, "market_id") != market.id)
                    throw std::runtime_error("Buda trade product mismatch");
                Json rows = Json::array();
                for (const auto &trade : latam_array(body.at("entries"))) {
                    if (!trade.is_array() || trade.size() < 4)
                        throw std::runtime_error("invalid Buda trade");
                    // Its public schema calls the fourth field direction without identifying the aggressor.
                    rows.push_back({{"id", nullptr},
                                    {"time_ms", millis(trade.at(0))},
                                    {"amount", scalar(trade.at(1))},
                                    {"price", scalar(trade.at(2))},
                                    {"side", nullptr},
                                    {"native_direction", trade.at(3)}});
                }
                return recent(std::move(rows), n);
            }};
}

std::vector<Adapter> latam() {
    return {bitso_spot(), foxbit_spot(), buda_spot()};
}
