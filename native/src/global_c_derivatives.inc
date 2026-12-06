// Included inside namespace arb. Each adapter describes one public product surface.
namespace {
enum class ContractFeed {
    mexc,
    htx_linear,
    htx_inverse,
    htx_delivery,
    bingx,
    bingx_inverse,
    xt_linear,
    xt_inverse
};

struct ContractAPI {
    ContractFeed feed;
    string id, exchange, docs, host, catalog_path, market_path;
};

bool is_htx(ContractFeed f) {
    return f == ContractFeed::htx_linear || f == ContractFeed::htx_inverse || f == ContractFeed::htx_delivery;
}

bool is_xt(ContractFeed f) {
    return f == ContractFeed::xt_linear || f == ContractFeed::xt_inverse;
}

void contract_require(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

const Json &contract_data(const Json &j, ContractFeed f, const char *htx_key = "data") {
    if (is_htx(f)) {
        contract_require(j.at("status") == "ok", "HTX derivatives API error");
        return j.at(htx_key);
    }
    if (is_xt(f)) {
        contract_require(j.at("returnCode") == 0, "XT futures API error");
        return j.at("result");
    }
    if (f == ContractFeed::mexc) {
        contract_require(j.at("success") == true && j.at("code") == 0, "MEXC futures API error");
    } else {
        contract_require(j.at("code") == 0, "BingX swap API error");
    }
    return j.at("data");
}

string contract_text(const Json &j, const char *key) {
    const auto value = j.at(key).get<string>();
    contract_require(!value.empty(), "empty contract identifier");
    return value;
}

bool contract_field_is(const Json &j, const char *key, const Json &value) {
    return j.contains(key) && j.at(key) == value;
}

void contract_detail(Json &details, const Json &row, const char *destination, const char *source) {
    if (row.contains(source) && !row.at(source).is_null())
        details[destination] = row.at(source);
}

std::optional<Millis> contract_schedule(const Json &row, const char *key) {
    const auto time = row.find(key);
    if (time == row.end() || time->is_null() || *time == 0 || *time == "0")
        return {};
    return spot_timestamp(*time);
}

Market parse_contract(const Json &row, ContractFeed f, Millis observed) {
    Market m;
    Json &d = m.details;
    d["amount_unit"] = "contracts";
    m.type = "swap";
    if (f == ContractFeed::mexc) {
        m.id = contract_text(row, "symbol");
        m.base = contract_text(row, "baseCoin");
        m.quote = contract_text(row, "quoteCoin");
        const auto type = row.at("futureType");
        contract_require(type == 1 || type == 2, "unknown MEXC contract type");
        if (type == 2)
            m.type = "future";
        d["settle"] = contract_text(row, "settleCoin");
        d["contract_size"] = positive_trade_value(row.at("contractSize"));
        m.tradable = contract_field_is(row, "state", 0) && contract_field_is(row, "apiAllowed", true) &&
                     !contract_field_is(row, "preMarket", true);
        if (const auto start = contract_schedule(row, "openingTime")) {
            d["opening_ms"] = *start;
            if (*start > observed)
                m.tradable = false;
        }
        contract_detail(d, row, "price_increment", "priceUnit");
        contract_detail(d, row, "quantity_increment", "volUnit");
        contract_detail(d, row, "min_quantity", "minVol");
        contract_detail(d, row, "contract_id", "id");
        contract_detail(d, row, "state", "state");
    } else if (is_htx(f)) {
        m.id = contract_text(row, "contract_code");
        m.base = contract_text(row, "symbol");
        m.quote = "USD";
        if (f == ContractFeed::htx_linear) {
            m.quote = contract_text(row, "trade_partition");
            const auto type = contract_text(row, "business_type");
            contract_require(type == "futures" || type == "swap", "unknown HTX linear contract type");
            if (type == "futures")
                m.type = "future";
            contract_require(contract_text(row, "pair") == m.base + "-" + m.quote,
                             "HTX contract pair mismatch");
        } else if (f == ContractFeed::htx_delivery) {
            m.type = "future";
        }
        if (m.type == "future") {
            const auto date = contract_text(row, "delivery_date");
            contract_require(date.size() == 8 && date.find_first_not_of("0123456789") == string::npos,
                             "invalid HTX delivery date");
            const string prefix = f == ContractFeed::htx_linear ? m.base + "-" + m.quote + "-" : m.base;
            contract_require(m.id == prefix + date.substr(2), "HTX dated contract identity mismatch");
        } else {
            contract_require(m.id == m.base + "-" + m.quote, "HTX swap identity mismatch");
        }
        d["settle"] = f == ContractFeed::htx_linear ? m.quote : m.base;
        d["contract_size"] = positive_trade_value(row.at("contract_size"));
        m.tradable = contract_field_is(row, "contract_status", 1);
        contract_detail(d, row, "price_increment", "price_tick");
        contract_detail(d, row, "state", "contract_status");
        if (m.type == "future")
            d["expiry_ms"] = spot_timestamp(row.at("delivery_time"));
    } else if (f == ContractFeed::bingx) {
        m.id = contract_text(row, "symbol");
        m.base = contract_text(row, "asset");
        m.quote = contract_text(row, "currency");
        contract_require(m.id == m.base + "-" + m.quote, "BingX contract symbol mismatch");
        d["settle"] = m.quote;
        d["amount_unit"] = "base";
        // The venue documents size as value per contract without a currency.
        d["native_size"] = positive_trade_value(row.at("size"));
        m.tradable = contract_field_is(row, "status", 1) && contract_field_is(row, "apiStateOpen", "true") &&
                     contract_field_is(row, "apiStateClose", "true");
        if (const auto start = contract_schedule(row, "launchTime")) {
            d["opening_ms"] = *start;
            if (*start > observed)
                m.tradable = false;
        }
        if (const auto stop = contract_schedule(row, "offTime")) {
            d["offline_ms"] = *stop;
            if (*stop <= observed)
                m.tradable = false;
        }
        contract_detail(d, row, "min_quantity", "tradeMinQuantity");
        contract_detail(d, row, "contract_id", "contractId");
        contract_detail(d, row, "state", "status");
    } else if (f == ContractFeed::bingx_inverse) {
        m.id = contract_text(row, "symbol");
        const auto separator = m.id.rfind('-');
        contract_require(separator != string::npos && separator > 0 && m.id.substr(separator + 1) == "USD",
                         "invalid BingX coin-margined contract symbol");
        m.base = m.id.substr(0, separator);
        m.quote = "USD";
        d["settle"] = m.base;
        d["amount_unit"] = "venue_native_unknown";
        d["min_quantity_unit"] = "contracts";
        d["public_rest_recent_trades"] = false;
        d["trade_stream_docs"] =
            "https://github.com/BingX-API/api-ai-skills/blob/main/skills/cswap-ws-market/api-reference.md";
        m.tradable = contract_field_is(row, "status", 1);
        if (const auto start = contract_schedule(row, "timeOnline")) {
            d["opening_ms"] = *start;
            if (*start > observed)
                m.tradable = false;
        }
        contract_detail(d, row, "min_contract_value_usd", "minTickSize");
        contract_detail(d, row, "min_notional_usd", "minTradeValue");
        contract_detail(d, row, "min_quantity", "minQty");
        contract_detail(d, row, "display_name", "displayName");
        contract_detail(d, row, "state", "status");
    } else {
        m.id = contract_text(row, "symbol");
        m.base = upper(contract_text(row, "baseCoin"));
        m.quote = upper(contract_text(row, "quoteCoin"));
        const auto type = contract_text(row, "productType");
        contract_require(type == "perpetual" || type == "futures", "unknown XT product type");
        if (type == "futures") {
            m.type = "future";
            d["expiry_ms"] = spot_timestamp(row.at("deliveryDate"));
        }
        const bool linear = f == ContractFeed::xt_linear;
        contract_require(row.at("underlyingType") == (linear ? "U_BASED" : "COIN_BASED"),
                         "XT product surface mismatch");
        d["settle"] = linear ? m.quote : m.base;
        d["contract_size"] = positive_trade_value(row.at("contractSize"));
        const string supported = "," + row.value("supportOrderType", string{}) + ",";
        m.tradable = contract_field_is(row, "state", 0) && contract_field_is(row, "tradeSwitch", true) &&
                     contract_field_is(row, "openSwitch", true) &&
                     contract_field_is(row, "isOpenApi", true) &&
                     contract_field_is(row, "deliveryCompletion", false) &&
                     !contract_field_is(row, "inPreMarketNoMarketOrder", true) &&
                     supported.find(",MARKET,") != string::npos;
        contract_detail(d, row, "contract_id", "id");
        contract_detail(d, row, "min_quantity", "minQty");
        contract_detail(d, row, "price_increment", "minStepPrice");
        contract_detail(d, row, "spot_coin", "spotCoin");
        contract_detail(d, row, "delivery_complete", "deliveryCompletion");
    }
    if (d["settle"] == m.base || d["settle"] == m.quote) {
        bool linear = d["settle"] == m.quote;
        d["linear"] = linear;
        d["inverse"] = !linear;
        if (d.contains("contract_size"))
            d["contract_size_currency"] = linear ? m.base : m.quote;
    }
    return m;
}

Catalog contract_catalog(const Get &get, const ContractAPI &a) {
    auto url = a.host + a.catalog_path;
    if (a.feed == ContractFeed::bingx_inverse)
        url += "?timestamp=" + std::to_string(now_ms());
    const auto r = get(url);
    const auto &rows = contract_data(r.body, a.feed);
    auto catalog =
        spot_catalog(rows, [&](const Json &row) { return parse_contract(row, a.feed, r.received_ms); });
    if (is_xt(a.feed)) {
        // Both XT product lists include years of completed deliveries.
        std::erase_if(catalog.markets, [&](const Market &m) {
            return contract_field_is(m.details, "delivery_complete", true) ||
                   (m.type == "future" && m.details.at("expiry_ms").get<Millis>() <= r.received_ms);
        });
    }
    return catalog;
}

string contract_request(const ContractAPI &a, const Market &m, bool trades, int count = 0) {
    const string symbol = escape(m.id);
    const auto prefix = a.host + a.market_path;
    if (a.feed == ContractFeed::mexc) {
        return prefix + (trades ? "/deals/" + symbol + "?limit=" + std::to_string(std::min(count, 100))
                                : "/depth/" + symbol + "?limit=50");
    }
    if (is_htx(a.feed)) {
        const string parameter = a.feed == ContractFeed::htx_delivery ? "symbol=" : "contract_code=";
        return prefix + (trades ? "/history/trade?" : "/depth?") + parameter + symbol +
               (trades ? "&size=" + std::to_string(std::min(count, 2000)) : "&type=step0");
    }
    if (a.feed == ContractFeed::bingx || a.feed == ContractFeed::bingx_inverse)
        return prefix + (trades ? "/trades?" : "/depth?") + "symbol=" + symbol +
               (trades ? "&limit=" + std::to_string(std::min(count, 1000)) : "&limit=50");
    return prefix + (trades ? "/deal?" : "/depth?") + "symbol=" + symbol +
           (trades ? "&num=" + std::to_string(std::min(count, 50)) : "&level=50");
}

Book contract_book(const Get &get, const Market &m, const ContractAPI &a) {
    auto r = get(contract_request(a, m, false));
    const Json &data = contract_data(r.body, a.feed, "tick");
    if (is_htx(a.feed))
        contract_require(r.body.at("ch") == "market." + m.id + ".depth.step0", "HTX depth channel mismatch");
    if (is_xt(a.feed))
        contract_require(data.at("s") == m.id, "XT depth symbol mismatch");
    const char *time = a.feed == ContractFeed::mexc ? "timestamp"
                       : is_htx(a.feed)             ? "ts"
                       : is_xt(a.feed)              ? "t"
                                                    : "T";
    // CSwap's documented ts is returned as T on the production depth endpoint.
    if (a.feed == ContractFeed::bingx_inverse && data.contains("ts")) {
        if (data.contains("T"))
            contract_require(spot_timestamp(data.at("ts")) == spot_timestamp(data.at("T")),
                             "conflicting BingX depth clocks");
        time = "ts";
    }
    auto t = spot_timestamp(data.at(time));
    auto bids = pair_levels(data.at(is_xt(a.feed) ? "b" : "bids"));
    auto asks = pair_levels(data.at(is_xt(a.feed) ? "a" : "asks"));
    return make_book(std::move(r), std::move(bids), std::move(asks), t);
}

Json contract_trade(const Json &row, const Market &m, ContractFeed f) {
    const char *time, *price, *amount, *id;
    Json side = nullptr;
    if (f == ContractFeed::mexc) {
        time = "t";
        price = "p";
        amount = "v";
        id = "i";
        if (contract_field_is(row, "T", 1))
            side = "buy";
        if (contract_field_is(row, "T", 2))
            side = "sell";
    } else if (is_htx(f)) {
        time = "ts";
        price = "price";
        amount = "amount";
        id = "id";
        if (contract_field_is(row, "direction", "buy") || contract_field_is(row, "direction", "sell"))
            side = row.at("direction");
    } else if (f == ContractFeed::bingx) {
        time = "time";
        price = "price";
        amount = "qty";
        id = "fillId";
        if (row.contains("isBuyerMaker") && row.at("isBuyerMaker").is_boolean())
            side = row.at("isBuyerMaker") == true ? "sell" : "buy";
    } else {
        time = "t";
        price = "p";
        amount = "a";
        id = nullptr;
        contract_require(row.at("s") == m.id, "XT trade symbol mismatch");
        // XT labels the order side without identifying whether it is the aggressor.
    }
    Json trade = {{"time_ms", spot_timestamp(row.at(time))},
                  {"price", positive_trade_value(row.at(price))},
                  {"amount", positive_trade_value(row.at(amount))},
                  {"side", side},
                  {"id", nullptr}};
    if (id && row.contains(id) && !row.at(id).is_null())
        trade["id"] = scalar(row.at(id));
    if (is_xt(f))
        contract_detail(trade, row, "exchange_side", "m");
    return trade;
}

Json contract_trades(const Get &get, const Market &m, int count, const ContractAPI &a) {
    Json out = Json::array();
    if (count <= 0)
        return out;
    if (a.feed == ContractFeed::bingx_inverse)
        throw std::runtime_error("BingX Coin-M public REST API has no documented recent-trades endpoint; "
                                 "prospective tape uses its WebSocket trade channel");
    const auto r = get(contract_request(a, m, true, count));
    const auto &data = contract_data(r.body, a.feed);
    contract_require(data.is_array(), "invalid derivative trade list");
    if (is_htx(a.feed)) {
        contract_require(r.body.at("ch") == "market." + m.id + ".trade.detail", "HTX trade channel mismatch");
        for (const auto &group : data) {
            const auto &fills = group.at("data");
            contract_require(fills.is_array(), "invalid HTX derivative fill batch");
            for (const auto &fill : fills)
                out.push_back(contract_trade(fill, m, a.feed));
        }
    } else {
        for (const auto &row : data)
            out.push_back(contract_trade(row, m, a.feed));
    }
    newest_first(out, count);
    return out;
}

static std::vector<Adapter> global_c_derivatives() {
    const string htx = "https://api.hbdm.com";
    const string xt = "/future/market/v1/public";
    const std::vector<ContractAPI> apis = {
        {ContractFeed::mexc, "mexcfutures", "mexc",
         "https://www.mexc.com/api-docs/futures/market-endpoints/get-contract-info", "https://api.mexc.com",
         "/api/v1/contract/detail/country", "/api/v1/contract"},
        {ContractFeed::htx_linear, "htxlinear", "htx", "https://huobiapi.github.io/docs/usdt_swap/v1/en/",
         htx, "/linear-swap-api/v1/swap_contract_info?business_type=all", "/linear-swap-ex/market"},
        {ContractFeed::htx_inverse, "htxinverse", "htx",
         "https://huobiapi.github.io/docs/coin_margined_swap/v1/en/", htx, "/swap-api/v1/swap_contract_info",
         "/swap-ex/market"},
        {ContractFeed::htx_delivery, "htxdelivery", "htx", "https://huobiapi.github.io/docs/dm/v1/en/", htx,
         "/api/v1/contract_contract_info", "/market"},
        {ContractFeed::bingx, "bingxswap", "bingx",
         "https://github.com/BingX-API/api-ai-skills/blob/main/skills/swap-market/api-reference.md",
         "https://open-api.bingx.com", "/openApi/swap/v2/quote/contracts", "/openApi/swap/v2/quote"},
        {ContractFeed::bingx_inverse, "bingxinverse", "bingx",
         "https://github.com/BingX-API/api-ai-skills/blob/main/skills/cswap-market/api-reference.md",
         "https://open-api.bingx.com", "/openApi/cswap/v1/market/contracts", "/openApi/cswap/v1/market"},
        {ContractFeed::xt_linear, "xtlinear", "xt", "https://doc.xt.com/futures", "https://fapi.xt.com",
         xt + "/symbol/list", xt + "/q"},
        {ContractFeed::xt_inverse, "xtinverse", "xt", "https://doc.xt.com/futures", "https://dapi.xt.com",
         xt + "/symbol/list", xt + "/q"}};
    std::vector<Adapter> out;
    for (const auto &api : apis) {
        out.push_back(
            {api.id, api.exchange, api.docs, [api](const Get &g) { return contract_catalog(g, api); },
             [api](const Get &g, const Market &m) { return contract_book(g, m, api); },
             [api](const Get &g, const Market &m, int n) { return contract_trades(g, m, n, api); }});
    }
    return out;
}
} // namespace
