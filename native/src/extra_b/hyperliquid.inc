// The mainnet HyperCore info API is read-only. Spot market indexes differ
// from token indexes, and UI aliases such as BTC for UBTC change identity.
// https://hyperliquid.gitbook.io/hyperliquid-docs/for-developers/api/info-endpoint
const string hl_url = "https://api.hyperliquid.xyz/info";

const string &hl_text(const Json &row, const char *key) {
    const auto &value = row.at(key).get_ref<const string &>();
    if (value.empty())
        throw std::invalid_argument("empty Hyperliquid text field");
    return value;
}

Millis hl_int(const Json &value) {
    if (!value.is_number_integer() || value < 0 ||
        (value.is_number_unsigned() &&
         value.get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<Millis>::max())))
        throw std::invalid_argument("invalid Hyperliquid integer");
    return value.get<Millis>();
}

Millis hl_time(const Json &value) {
    const auto time = hl_int(value);
    if (!time)
        throw std::invalid_argument("invalid Hyperliquid event time");
    return time;
}

const Json &hl_list(const Json &doc, const char *name) {
    const auto &value = doc.at(name);
    if (!value.is_array() || value.empty())
        throw std::invalid_argument("empty or invalid Hyperliquid catalog");
    return value;
}

Catalog hl_catalog(const Get &get, bool spot) {
    const auto response = get.post(hl_url, {{"type", spot ? "spotMeta" : "meta"}});
    const auto &doc = response.body;
    std::map<Millis, const Json *> tokens;
    if (spot) {
        for (const auto &token : hl_list(doc, "tokens")) {
            auto index = hl_int(token.at("index"));
            if (!tokens.emplace(index, &token).second)
                throw std::invalid_argument("duplicate Hyperliquid token index");
        }
    } else if (hl_int(doc.at("collateralToken")) != 0) {
        throw std::invalid_argument("unexpected Hyperliquid default DEX collateral");
    }
    Catalog result;
    std::map<string, size_t> ids;
    size_t invalid_rows = 0;
    for (const auto &row : hl_list(doc, "universe")) {
        try {
            Market m;
            m.id = hl_text(row, "name");
            if (spot) {
                const auto &pair = row.at("tokens");
                if (!pair.is_array() || pair.size() != 2 || pair[0] == pair[1])
                    throw std::invalid_argument("invalid Hyperliquid token pair");
                const auto index = hl_int(row.at("index"));
                const auto &base = *tokens.at(hl_int(pair[0]));
                const auto &quote = *tokens.at(hl_int(pair[1]));
                m.base = upper(hl_text(base, "name"));
                m.quote = upper(hl_text(quote, "name"));
                const string expected_id = index == 0 ? "PURR/USDC" : "@" + std::to_string(index);
                if (m.id != expected_id || (index == 0 && (m.base != "PURR" || m.quote != "USDC")))
                    throw std::invalid_argument("unexpected Hyperliquid spot pair id");
                m.type = "spot";
                m.details = {{"base_token_id", hl_text(base, "tokenId")},
                             {"quote_token_id", hl_text(quote, "tokenId")},
                             {"token_indices", pair},
                             {"market_index", index},
                             {"amount_unit", "base"},
                             {"size_decimals", hl_int(base.at("szDecimals"))}};
                m.details["size_step"] = quantity_step(base.at("szDecimals"));
            } else {
                // https://hyperliquid.gitbook.io/hyperliquid-docs/trading/contract-specifications
                m.base = upper(m.id);
                m.quote = (m.id == "HYPE" || m.id == "PURR") ? "USDC" : "USDT";
                m.type = "swap";
                m.details = {{"settle", "USDC"},
                             {"amount_unit", "base"},
                             {"contract_size", "1"},
                             {"contract_size_currency", m.base},
                             {"linear", true},
                             {"inverse", false},
                             {"quanto", m.quote != "USDC"},
                             {"size_decimals", hl_int(row.at("szDecimals"))}};
            }
            m.tradable = !row.value("isDelisted", false);
            const auto [prior, unique] = ids.emplace(m.id, result.markets.size());
            if (!unique) {
                result.markets.at(prior->second).tradable = false;
                ++invalid_rows;
                continue;
            }
            result.markets.push_back(std::move(m));
        } catch (const Json::exception &) {
            ++invalid_rows;
        } catch (const std::logic_error &) {
            ++invalid_rows;
        }
    }
    if (invalid_rows) {
        result.complete = false;
        result.issues.push_back("invalid or duplicate Hyperliquid products: " + std::to_string(invalid_rows));
    }
    return result;
}

const string &hl_decimal(const Json &row, const char *key) {
    const auto &value = hl_text(row, key);
    const auto dot = value.find('.');
    if (dot == 0 || dot == value.size() - 1 || value.find_first_not_of("0123456789.") != string::npos ||
        value.find_first_of("123456789") == string::npos ||
        (dot != string::npos && value.find('.', dot + 1) != string::npos))
        throw std::invalid_argument("invalid Hyperliquid price or size");
    return value;
}

Book hl_book(const Get &get, const Market &market) {
    auto response = get.post(hl_url, {{"type", "l2Book"}, {"coin", market.id}});
    const auto &doc = response.body;
    const auto &sides = doc.at("levels");
    if (doc.at("coin") != market.id || !sides.is_array() || sides.size() != 2)
        throw std::invalid_argument("invalid Hyperliquid book");
    const auto levels = [](const Json &side) {
        if (!side.is_array())
            throw std::invalid_argument("invalid Hyperliquid book side");
        auto out = Json::array();
        for (const auto &row : side)
            out.push_back({hl_decimal(row, "px"), hl_decimal(row, "sz")});
        return out;
    };
    auto bids = levels(sides.at(0));
    auto asks = levels(sides.at(1));
    const auto time = hl_time(doc.at("time"));
    return make_book(std::move(response), std::move(bids), std::move(asks), time);
}

Json hl_trades(const Get &get, const Market &market, int limit) {
    auto out = Json::array();
    if (limit <= 0)
        return out;
    const auto response = get.post(hl_url, {{"type", "recentTrades"}, {"coin", market.id}});
    if (!response.body.is_array())
        throw std::invalid_argument("invalid Hyperliquid tape");
    for (const auto &trade : response.body) {
        if (trade.at("coin") != market.id)
            throw std::invalid_argument("Hyperliquid trade product mismatch");
        const auto &side = hl_text(trade, "side");
        if (side != "A" && side != "B")
            throw std::invalid_argument("unknown Hyperliquid trade side");
        const auto time = hl_time(trade.at("time"));
        const auto tid = hl_int(trade.at("tid"));
        out.push_back({{"id", std::to_string(time) + ":" + market.id + ":" + std::to_string(tid)},
                       {"time_ms", time},
                       {"price", hl_decimal(trade, "px")},
                       {"amount", hl_decimal(trade, "sz")},
                       {"side", side == "A" ? "sell" : "buy"}});
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const Json &a, const Json &b) { return a.at("time_ms") > b.at("time_ms"); });
    while (out.size() > static_cast<size_t>(limit))
        out.erase(out.end() - 1);
    return out;
}

std::vector<Adapter> hyperliquid() {
    const string docs = "https://hyperliquid.gitbook.io/hyperliquid-docs/for-developers/api/info-endpoint/";
    return {{"hyperliquidcore", "hyperliquid", docs + "perpetuals",
             [](const Get &g) { return hl_catalog(g, false); }, hl_book, hl_trades},
            {"hyperliquidspot", "hyperliquid", docs + "spot",
             [](const Get &g) { return hl_catalog(g, true); }, hl_book, hl_trades}};
}
