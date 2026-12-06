// Included in regional.cpp's anonymous namespace.
Json sea_recent(const Json &rows, int limit, bool buyer_maker, bool aggregate) {
    if (!rows.is_array() || limit < 0)
        throw std::runtime_error("invalid recent trades");
    Json tape = Json::array();
    for (const auto &t : rows) {
        Json side = nullptr;
        if (buyer_maker)
            side = t.at(aggregate ? "m" : "isBuyerMaker").get<bool>() ? "sell" : "buy";
        Json trade = {{"id", scalar(t.at(aggregate ? "a" : "id"))},
                      {"time_ms", millis(t.at(aggregate ? "T" : "time"))},
                      {"price", scalar(t.at(aggregate ? "p" : "price"))},
                      {"amount", scalar(t.at(aggregate ? "q" : "qty"))},
                      {"side", side}};
        if (aggregate) {
            trade["tape_kind"] = "aggregate";
            trade["first_trade_id"] = scalar(t.at("f"));
            trade["last_trade_id"] = scalar(t.at("l"));
        }
        tape.push_back(std::move(trade));
    }
    std::stable_sort(tape.begin(), tape.end(), [](const Json &x, const Json &y) {
        return x.at("time_ms").get<Millis>() > y.at("time_ms").get<Millis>();
    });
    if (tape.size() > static_cast<size_t>(limit))
        tape.erase(tape.begin() + limit, tape.end());
    return tape;
}

Adapter indodax_spot() {
    return {"indodax",
            "indodax",
            "https://github.com/btcid/indodax-official-api-docs",
            [](const Get &get) {
                return map_catalog(get("https://indodax.com/api/pairs").body, "id", [](const Json &row) {
                    // "base_currency" means the price currency in this catalog.
                    Market m{txt(row, "id"), upper(txt(row, "traded_currency_unit")),
                             upper(txt(row, "base_currency")), "spot"};
                    if (m.id != lower(txt(row, "traded_currency") + txt(row, "base_currency")) ||
                        txt(row, "symbol") != m.base + m.quote)
                        throw std::runtime_error("Indodax native and display identities disagree");
                    m.tradable = row.value("is_maintenance", Json(nullptr)) == 0 &&
                                 row.value("is_market_suspended", Json(nullptr)) == 0;
                    m.details = {{"native_asset_id", txt(row, "traded_currency")},
                                 {"native_quote_id", txt(row, "base_currency")},
                                 {"display_symbol", txt(row, "symbol")},
                                 {"amount_unit", "base"}};
                    for (const auto &[key, dest] : {std::pair{"quantity_increment", "size_step"},
                                                    {"trade_min_base_currency", "min_notional"},
                                                    {"trade_min_traded_currency", "min_size"}})
                        if (row.contains(key))
                            m.details[dest] = scalar(row.at(key));
                    return m;
                });
            },
            [](const Get &get, const Market &m) {
                auto r =
                    get("https://api.indodax.com/api/v2/depth?symbol=" + escape(upper(m.id)) + "&limit=50");
                auto bids = pair_levels(r.body.at("bids")), asks = pair_levels(r.body.at("asks"));
                return make_book(std::move(r), std::move(bids), std::move(asks));
            },
            [](const Get &get, const Market &m, int n) {
                auto r = get("https://api.indodax.com/api/v2/trades?symbol=" + escape(upper(m.id)) +
                             "&limit=" + std::to_string(n));
                // INDODAX v2 exposes isBestMatch rather than a maker/taker side.
                return sea_recent(r.body, n, false, false);
            }};
}

struct CloudRegion {
    string id, host, mbx, next;
};

Market cloud_spot_market(const Json &r) {
    Market m{txt(r, "symbol"), txt(r, "baseAsset"), txt(r, "quoteAsset"), "spot"};
    if (m.id != m.base + "_" + m.quote)
        throw std::runtime_error("cloud symbol and currency IDs disagree");
    const auto &engine = r.at("type");
    if (!engine.is_number_integer() || (engine != 1 && engine != 3))
        throw std::runtime_error("unsupported cloud matching engine");
    const auto market_type = engine.get<int>();
    m.details = {{"engine_type", market_type},
                 {"amount_unit", "base"},
                 {"tape_kind", market_type == 3 ? "aggregate" : "trade"}};
    if (market_type == 1)
        m.details["liquidity_source"] = "binance";
    auto permits = [&](const char *field, const char *required) {
        const auto it = r.find(field);
        return it != r.end() && it->is_array() && std::find(it->begin(), it->end(), required) != it->end();
    };
    m.tradable = r.value("spotTradingEnable", Json(nullptr)) == 1 && permits("orderTypes", "MARKET") &&
                 permits("permissions", "SPOT");
    const auto &filters = r.at("filters");
    if (!filters.is_array())
        throw std::runtime_error("invalid cloud order filters");
    Json lots = Json::array();
    mpq_class min_value = 0, max_value = 0;
    for (const auto &f : filters) {
        auto type = txt(f, "filterType");
        if (type == "LOT_SIZE" || type == "MARKET_LOT_SIZE")
            lots.push_back(f);
        if (type == "NOTIONAL" || type == "MIN_NOTIONAL" || type == "MAX_NOTIONAL") {
            // These regional catalogs omit Binance's applyMinToMarket fields.
            // Conservatively enforce disclosed notional bounds for both legs.
            if ((type != "MAX_NOTIONAL" && !f.contains("minNotional")) ||
                (type == "MAX_NOTIONAL" && !f.contains("maxNotional")))
                throw std::runtime_error("missing cloud notional filter");
            if (f.contains("minNotional")) {
                auto bound = parse_decimal(scalar(f.at("minNotional")));
                if (bound < 0)
                    throw std::runtime_error("negative cloud minimum notional");
                min_value = std::max(min_value, bound);
            }
            if (f.contains("maxNotional")) {
                auto bound = parse_decimal(scalar(f.at("maxNotional")));
                if (bound < 0)
                    throw std::runtime_error("negative cloud maximum notional");
                if (bound > 0 && (max_value == 0 || bound < max_value))
                    max_value = bound;
            }
        }
    }
    binance_constraints(m.details, lots);
    if (min_value > 0)
        m.details["min_notional"] = decimal_text(min_value);
    if (max_value > 0)
        m.details["max_notional"] = decimal_text(max_value);
    m.details["notional_validation"] = "conservative_disclosed_bounds";
    return m;
}

Adapter cloud_spot(CloudRegion region) {
    auto route = [region](const Market &m, bool tape) {
        const bool next = m.details.at("engine_type") == 3;
        const string host = next ? region.next : region.mbx;
        return host + (tape ? (next ? "/aggTrades" : "/trades") : "/depth") +
               "?symbol=" + escape(m.base + m.quote);
    };
    return {region.id,
            region.id,
            region.host + "/apidocs/",
            [region](const Get &get) {
                const auto response = get(region.host + "/open/v1/common/symbols");
                if (response.body.at("code") != 0)
                    throw std::runtime_error("cloud catalog request failed");
                const auto &rows = response.body.at("data").at("list");
                auto catalog = map_catalog(rows, "symbol", cloud_spot_market);
                // Its native catalog uses separators but its matching engine strips
                // them. Reject both sides of any collision on that actual wire ID.
                std::set<string> seen, ambiguous;
                if (rows.is_array())
                    for (const auto &row : rows) {
                        if (!row.is_object() || !row.contains("symbol") || !row.at("symbol").is_string())
                            continue;
                        auto wire = row.at("symbol").get<string>();
                        std::erase(wire, '_');
                        if (!seen.insert(wire).second)
                            ambiguous.insert(wire);
                    }
                if (!ambiguous.empty()) {
                    catalog.complete = false;
                    catalog.issues.emplace_back("ambiguous matching-engine symbol");
                    std::erase_if(catalog.markets,
                                  [&](const Market &m) { return ambiguous.contains(m.base + m.quote); });
                }
                return catalog;
            },
            [route](const Get &get, const Market &m) {
                auto r = get(route(m, false) + "&limit=50");
                if (r.body.contains("symbol") && r.body.at("symbol") != m.base + m.quote)
                    throw std::runtime_error("cloud depth symbol mismatch");
                auto bids = pair_levels(r.body.at("bids")), asks = pair_levels(r.body.at("asks"));
                std::optional<Millis> timestamp;
                if (r.body.contains("T"))
                    timestamp = millis(r.body.at("T"));
                return make_book(std::move(r), std::move(bids), std::move(asks), timestamp);
            },
            [route](const Get &get, const Market &m, int n) {
                auto r = get(route(m, true) + "&limit=" + std::to_string(n));
                return sea_recent(r.body, n, true, m.details.at("engine_type") == 3);
            }};
}
std::vector<Adapter> southeast() {
    return {indodax_spot(),
            cloud_spot({"binancetr", "https://www.binance.tr", "https://api.binance.me/api/v3",
                        "https://cloudme-tr.2meta.app/api/v1"}),
            cloud_spot({"tokocrypto", "https://www.tokocrypto.com", "https://www.tokocrypto.site/api/v3",
                        "https://cloudme-toko.2meta.app/api/v1"})};
}
