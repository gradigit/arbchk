// Included inside namespace arb. Both spot APIs express trade side as buyer-is-maker.
enum class BxSpot { bingx, xt };

static string bx_name(BxSpot venue) {
    return venue == BxSpot::bingx ? "bingx" : "xt";
}

static const Json &bx_payload(BxSpot venue, const Json &body) {
    const bool bing = venue == BxSpot::bingx;
    if (body.at(bing ? "code" : "rc") != 0) {
        throw std::runtime_error(bx_name(venue) + " returned an exchange error");
    }
    return body.at(bing ? "data" : "result");
}

static bool bx_true(const Json &row, const char *key) {
    const auto it = row.find(key);
    return it != row.end() && *it == true;
}

static void bx_bound(Json &details, const char *name, const Json &row, const char *field) {
    const auto it = row.find(field);
    if (it != row.end() && !it->is_null())
        details[name] = scalar(*it);
}

static void xt_lot_rules(Market &market, const Json &row) {
    auto &d = market.details;
    string precision_step_text;
    if (row.contains("quantityPrecision")) {
        const auto &precision = row.at("quantityPrecision");
        if (!precision.is_number_integer() || precision < 0 || precision > 64)
            throw std::runtime_error("invalid XT quantity precision");
        precision_step_text = "1e-" + scalar(precision);
        d["size_step"] = precision_step_text;
    }
    if (!row.contains("filters"))
        return;
    const auto &filters = row.at("filters");
    if (!filters.is_array())
        throw std::runtime_error("invalid XT filters");
    bool seen_quantity = false, seen_quote = false;
    for (const auto &filter : filters) {
        const auto &type = filter.at("filter");
        if (type == "PROTECTION_MARKET" || type == "PROTECTION_ONLINE") {
            // Depends on a venue reference price or launch window outside this L2 snapshot.
            d["price_protection_unchecked"] = true;
        } else if (type == "QUOTE_QTY") {
            if (seen_quote)
                throw std::runtime_error("duplicate XT notional filter");
            seen_quote = true;
            // This minimum applies to market buys. Enforce it conservatively for both legs.
            bx_bound(d, "min_notional", filter, "min");
        } else if (type == "QUANTITY") {
            if (seen_quantity)
                throw std::runtime_error("duplicate XT quantity filter");
            seen_quantity = true;
            bx_bound(d, "min_size", filter, "min");
            bx_bound(d, "max_size", filter, "max");
            if (filter.contains("tickSize") && !filter.at("tickSize").is_null()) {
                const string step_text = scalar(filter.at("tickSize"));
                const auto step = parse_decimal(step_text);
                if (step < 0)
                    throw std::runtime_error("negative XT quantity step");
                if (step == 0)
                    continue;
                const auto origin = parse_decimal(d.value("min_size", string("0")));
                const Rational offset = origin / step;
                // The pricing engine models a zero-origin size lattice.
                if (denominator(offset) != 1)
                    market.tradable = false;
                if (!precision_step_text.empty()) {
                    const Rational steps = step / parse_decimal(precision_step_text);
                    if (denominator(steps) != 1)
                        market.tradable = false;
                }
                d["size_step"] = step_text;
            }
        }
    }
}

static Market bx_market(BxSpot venue, const Json &row) {
    const string id = symbol_text(row, "symbol");
    Market market{id, "", "", "spot"};
    if (venue == BxSpot::bingx) {
        // Older base names such as QUICK-OLD contain an embedded delimiter.
        const auto sep = id.rfind('-');
        if (sep == string::npos || sep == 0 || sep + 1 == id.size()) {
            throw std::runtime_error("invalid BingX spot symbol");
        }
        market.base = upper(id.substr(0, sep));
        market.quote = upper(id.substr(sep + 1));
        market.tradable = row.value("status", Json(nullptr)) == 1 && bx_true(row, "apiStateBuy") &&
                          bx_true(row, "apiStateSell");
        market.details = named_fields(row, {"status", "apiStateBuy", "apiStateSell", "tickSize", "stepSize",
                                            "minQty", "maxQty", "minNotional", "maxMarketNotional"});
        market.details["base_id"] = id.substr(0, sep);
        market.details["quote_id"] = id.substr(sep + 1);
        bx_bound(market.details, "min_size", row, "minQty");
        bx_bound(market.details, "max_size", row, "maxQty");
        bx_bound(market.details, "size_step", row, "stepSize");
        bx_bound(market.details, "min_notional", row, "minNotional");
        bx_bound(market.details, "max_notional", row, "maxNotional");
        if (row.contains("maxMarketNotional") && !row.at("maxMarketNotional").is_null()) {
            const string text = scalar(row.at("maxMarketNotional"));
            const auto max_market = parse_decimal(text);
            const auto general = parse_decimal(market.details.value("max_notional", string("0")));
            if (max_market > 0 && (general <= 0 || max_market < general))
                market.details["max_notional"] = text;
        }
    } else {
        const string base = symbol_text(row, "baseCurrency");
        const string quote = symbol_text(row, "quoteCurrency");
        if (lower(id) != lower(base) + "_" + lower(quote)) {
            throw std::runtime_error("inconsistent XT market identifiers");
        }
        market.base = upper(base);
        market.quote = upper(quote);
        const auto types = row.find("orderTypes");
        market.tradable = row.value("state", Json(nullptr)) == "ONLINE" && bx_true(row, "tradingEnabled") &&
                          bx_true(row, "openapiEnabled") && types != row.end() && types->is_array() &&
                          std::find(types->begin(), types->end(), "MARKET") != types->end();
        market.details = named_fields(row, {"baseCurrencyId", "quoteCurrencyId", "state", "tradingEnabled",
                                            "openapiEnabled", "orderTypes", "chainRelation", "filters",
                                            "pricePrecision", "quantityPrecision"});
        market.details["base_id"] = base;
        market.details["quote_id"] = quote;
        xt_lot_rules(market, row);
    }
    return market;
}

static Catalog bx_catalog(BxSpot venue, const Get &get) {
    const Response response =
        get(venue == BxSpot::bingx ? "https://open-api.bingx.com/openApi/spot/v1/common/symbols"
                                   : "https://sapi.xt.com/v4/public/symbol");
    const Json &rows = bx_payload(venue, response.body).at("symbols");
    return spot_catalog(rows, [venue](const Json &row) { return bx_market(venue, row); });
}

static Book bx_book(BxSpot venue, const Get &get, const Market &market) {
    const bool bing = venue == BxSpot::bingx;
    const string path = bing ? "https://open-api.bingx.com/openApi/spot/v1/market/depth?symbol="
                             : "https://sapi.xt.com/v4/public/depth?symbol=";
    Response response = get(path + escape(market.id) + "&limit=100");
    const auto &data = bx_payload(venue, response.body);
    if (data.contains("symbol") && data.at("symbol") != market.id) {
        throw std::runtime_error(bx_name(venue) + " returned the wrong symbol");
    }
    const auto timestamp = spot_timestamp(data.at(bing ? "ts" : "timestamp"));
    auto bids = pair_levels(data.at("bids"));
    auto asks = pair_levels(data.at("asks"));
    // make_book normalizes either wire ordering before the engine samples depth.
    return make_book(std::move(response), std::move(bids), std::move(asks), timestamp);
}

static Json bx_tape(BxSpot venue, const Get &get, const Market &market, int count) {
    if (count <= 0)
        return Json::array();
    const bool bing = venue == BxSpot::bingx;
    const int limit = std::min(count, bing ? 500 : 1000);
    const string path = bing ? "https://open-api.bingx.com/openApi/spot/v1/market/trades?symbol="
                             : "https://sapi.xt.com/v4/public/trade/recent?symbol=";
    const auto response = get(path + escape(market.id) + "&limit=" + std::to_string(limit));
    const auto &data = bx_payload(venue, response.body);
    if (!data.is_array())
        throw std::runtime_error(bx_name(venue) + " returned malformed trades");
    Json trades = Json::array();
    for (const auto &row : data) {
        const auto &maker = row.at(bing ? "buyerMaker" : "b");
        if (!maker.is_boolean())
            throw std::runtime_error("invalid buyer maker flag");
        trades.push_back({{"id", scalar(row.at(bing ? "id" : "i"))},
                          {"time_ms", spot_timestamp(row.at(bing ? "time" : "t"))},
                          {"price", positive_trade_value(row.at(bing ? "price" : "p"))},
                          {"amount", positive_trade_value(row.at(bing ? "qty" : "q"))},
                          {"side", maker.get<bool>() ? "sell" : "buy"}});
    }
    newest_first(trades, limit);
    return trades;
}

static std::vector<Adapter> global_c_bingxt() {
    std::vector<Adapter> result;
    for (const auto venue : {BxSpot::bingx, BxSpot::xt}) {
        result.push_back(
            {bx_name(venue), bx_name(venue),
             venue == BxSpot::bingx
                 ? "https://github.com/BingX-API/api-ai-skills/blob/main/skills/spot-market/api-reference.md"
                 : "https://doc.xt.com/docs/spot/Market/GetSymbolInformation",
             [venue](const Get &get) { return bx_catalog(venue, get); },
             [venue](const Get &get, const Market &m) { return bx_book(venue, get, m); },
             [venue](const Get &get, const Market &m, int count) { return bx_tape(venue, get, m, count); }});
    }
    return result;
}
