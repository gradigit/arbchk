const string okx_root = "https://www.okx.com/api/v5/";

const Json &okx_data(const Response &response) {
    const auto &body = response.body;
    const auto code = required_text(body, "code");
    if (code != "0")
        throw std::runtime_error("OKX response code " + code);
    const auto &rows = body.at("data");
    if (!rows.is_array())
        throw std::runtime_error("invalid OKX data envelope");
    return rows;
}

Market okx_market(const Json &row, const string &surface, Millis observed) {
    if (required_text(row, "instType") != surface)
        throw std::runtime_error("unexpected OKX instrument type");
    const auto state = required_text(row, "state");
    const auto rule = required_text(row, "ruleType");
    Market m;
    m.id = required_text(row, "instId");
    m.tradable = state == "live" && (rule == "normal" || (rule == "xperp" && surface == "FUTURES"));
    m.details = {{"state", state}, {"rule_type", rule}};
    for (const auto &[api_name, detail] : {std::pair{"minSz", "min_size"}, std::pair{"lotSz", "size_step"},
                                           std::pair{"tickSz", "tick_size"}}) {
        if (row.contains(api_name))
            m.details[detail] = required_text(row, api_name);
    }
    const string continuous = row.value("contTdSwTime", string{});
    if (!continuous.empty()) {
        const auto start = positive_ms(continuous);
        m.details["continuous_from_ms"] = start;
        if (start > observed)
            m.tradable = false;
    }
    // OKX also uses expTime for an announced delisting on spot/perpetual books.
    if (surface == "FUTURES" || !row.value("expTime", string{}).empty()) {
        const auto end = positive_ms(row.at("expTime"));
        m.details[surface == "FUTURES" ? "expiry_ms" : "delisting_ms"] = end;
        if (end <= observed)
            m.tradable = false;
    }
    if (surface == "SPOT") {
        m.type = "spot";
        m.base = required_text(row, "baseCcy");
        m.quote = required_text(row, "quoteCcy");
        if (m.id != m.base + "-" + m.quote)
            throw std::runtime_error("OKX spot instrument ID mismatch");
        m.details["amount_unit"] = "base";
        // OKX denominates spot maxMktSz in USDT, irrespective of the book quote.
        if (m.quote == "USDT" && row.contains("maxMktSz"))
            m.details["max_notional"] = required_text(row, "maxMktSz");
        const auto &allowed = row.at("tradeQuoteCcyList");
        if (!allowed.is_array() || std::any_of(allowed.begin(), allowed.end(), [](const Json &v) {
                return !v.is_string() || v.get_ref<const string &>().empty();
            }))
            throw std::runtime_error("invalid OKX trading quote list");
        m.details["available_trade_quotes"] = allowed;
        // A unified fiat/stablecoin book has account-specific settlement eligibility.
        // Keep it visible, but don't rank it as a dedicated same-currency book.
        if (allowed.size() != 1 || allowed.front() != m.quote) {
            m.tradable = false;
            m.details["quote_restriction"] = "single settlement currency unconfirmed";
        }
    } else {
        m.type = surface == "SWAP" ? "swap" : "future";
        const auto underlying = required_text(row, "uly");
        const auto dash = underlying.find('-');
        if (dash == string::npos || !dash || dash + 1 == underlying.size() ||
            underlying.find('-', dash + 1) != string::npos)
            throw std::runtime_error("ambiguous OKX underlying");
        m.base = underlying.substr(0, dash);
        m.quote = underlying.substr(dash + 1);
        const auto kind = required_text(row, "ctType");
        if (kind != "linear" && kind != "inverse")
            throw std::runtime_error("unknown OKX contract type");
        m.details["underlying"] = underlying;
        m.details["amount_unit"] = "contracts";
        if (row.contains("maxMktSz"))
            m.details["max_size"] = required_text(row, "maxMktSz");
        m.details["contract_size"] = required_text(row, "ctVal");
        m.details["contract_value_currency"] = required_text(row, "ctValCcy");
        m.details["contract_multiplier"] = required_text(row, "ctMult");
        m.details["settle"] = required_text(row, "settleCcy");
        m.details["linear"] = kind == "linear";
        m.details["inverse"] = kind == "inverse";
    }
    return m;
}

Catalog okx_catalog(const Get &get, const string &surface) {
    const auto response = get(okx_root + "public/instruments?instType=" + surface);
    Catalog out;
    parse_catalog_rows(out, okx_data(response),
                       [&](const Json &row) { return okx_market(row, surface, response.received_ms); });
    return out;
}

Book okx_book(const Get &get, const Market &m) {
    auto response = get(okx_root + "market/books?instId=" + escape(m.id) + "&sz=50");
    const auto &rows = okx_data(response);
    if (rows.size() != 1)
        throw std::runtime_error("expected one OKX book");
    const auto &book = rows.front();
    auto bids = pair_levels(book.at("bids"));
    auto asks = pair_levels(book.at("asks"));
    const auto time = positive_ms(book.at("ts"));
    return make_book(std::move(response), std::move(bids), std::move(asks), time);
}

Json okx_trades(const Get &get, const Market &m, int count) {
    if (count <= 0)
        return Json::array();
    const int limit = std::min(count, 500);
    const auto response =
        get(okx_root + "market/trades?instId=" + escape(m.id) + "&limit=" + std::to_string(limit));
    Json trades = Json::array();
    for (const auto &row : okx_data(response)) {
        if (required_text(row, "instId") != m.id)
            throw std::runtime_error("wrong OKX trade instrument");
        const auto side = required_text(row, "side");
        if (side != "buy" && side != "sell")
            throw std::runtime_error("unknown OKX taker side");
        trades.push_back({{"id", required_text(row, "tradeId")},
                          {"side", side},
                          {"time_ms", positive_ms(row.at("ts"))},
                          {"price", required_text(row, "px")},
                          {"amount", required_text(row, "sz")}});
    }
    return sorted_trades(std::move(trades), limit);
}

std::vector<Adapter> okx_adapters() {
    std::vector<Adapter> out;
    for (const auto &[id, surface] :
         {std::pair{"okx", "SPOT"}, std::pair{"okxswap", "SWAP"}, std::pair{"okxfutures", "FUTURES"}}) {
        out.push_back({id, "okx", "https://www.okx.com/docs-v5/en/#public-data-rest-api-get-instruments",
                       [kind = string(surface)](const Get &get) { return okx_catalog(get, kind); }, okx_book,
                       okx_trades});
    }
    return out;
}
