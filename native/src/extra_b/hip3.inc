// HIP-3 deployers define their own oracle and contract specifications. The
// collateral token is observable, but its symbol does not establish quote units.
Catalog hip3_catalog(const Get &get) {
    auto metas = get.post(hl_url, {{"type", "allPerpMetas"}}).body;
    if (!metas.is_array() || metas.empty())
        throw std::runtime_error("unavailable Hyperliquid perpetual DEX catalogs");
    // The first slot is the validator-operated DEX; its products have no namespace.
    for (const auto &row : hl_list(metas.at(0), "universe"))
        if (hl_text(row, "name").find(':') != string::npos)
            throw std::runtime_error("unexpected Hyperliquid default perpetual DEX");

    Catalog catalog;
    std::map<Millis, string> collateral;
    try {
        const auto spot = get.post(hl_url, {{"type", "spotMeta"}}).body;
        for (const auto &token : hl_list(spot, "tokens")) {
            if (!collateral.emplace(hl_int(token.at("index")), hl_text(token, "name")).second)
                throw std::invalid_argument("duplicate token index");
        }
    } catch (const std::exception &) {
        collateral.clear();
        catalog.issues.push_back("could not resolve HIP-3 collateral tokens");
    }
    std::map<string, std::size_t> seen;
    for (std::size_t i = 1; i < metas.size(); ++i) {
        try {
            const auto &dex = metas.at(i);
            const auto token = hl_int(dex.at("collateralToken"));
            const auto &rows = dex.at("universe");
            if (!rows.is_array())
                throw std::invalid_argument("invalid builder universe");
            const auto currency = collateral.find(token);
            auto settle = currency == collateral.end() ? Json(nullptr) : Json(currency->second);
            std::size_t malformed = 0;
            string prefix;
            for (const auto &row : rows) {
                try {
                    const auto &id = hl_text(row, "name");
                    const auto sep = id.find(':');
                    if (sep == string::npos || sep == 0 || sep + 1 == id.size() ||
                        id.find(':', sep + 1) != string::npos)
                        throw std::invalid_argument("invalid builder product identifier");
                    const auto dex_name = id.substr(0, sep);
                    if (prefix.empty())
                        prefix = dex_name;
                    if (dex_name != prefix)
                        throw std::invalid_argument("inconsistent builder namespace");
                    auto size_decimals = hl_int(row.at("szDecimals"));
                    if (size_decimals > 8)
                        throw std::invalid_argument("invalid builder size decimals");
                    Market m{id, upper(id.substr(sep + 1)), "UNKNOWN", "swap",
                             !row.value("isDelisted", false)};
                    m.details = {{"builder_dex", dex_name},
                                 {"collateral_token_index", token},
                                 {"settle", settle},
                                 {"size_decimals", size_decimals},
                                 {"amount_unit", "native_contract_units"},
                                 {"oracle_price_currency", nullptr},
                                 {"underlying", id},
                                 {"size_step", "1e-" + std::to_string(size_decimals)}};
                    auto [prior, added] = seen.emplace(id, catalog.markets.size());
                    if (!added) {
                        catalog.markets.at(prior->second).tradable = false;
                        throw std::invalid_argument("duplicate builder instrument");
                    }
                    catalog.markets.push_back(std::move(m));
                } catch (const std::exception &) {
                    ++malformed;
                }
            }
            if (malformed) {
                catalog.complete = false;
                catalog.issues.push_back("malformed HIP-3 products in DEX slot " + std::to_string(i) + ": " +
                                         std::to_string(malformed));
            }
        } catch (const std::exception &) {
            catalog.complete = false;
            catalog.issues.push_back("malformed HIP-3 catalog in DEX slot " + std::to_string(i));
        }
    }
    if (catalog.markets.empty()) {
        catalog.complete = false;
        catalog.issues.push_back("empty HIP-3 product catalog");
    }
    return catalog;
}

Adapter hip3() {
    return {"hyperliquidbuilders",
            "hyperliquid",
            "https://hyperliquid.gitbook.io/hyperliquid-docs/hyperliquid-improvement-proposals-hips/"
            "hip-3-builder-deployed-perpetuals",
            hip3_catalog,
            hl_book,
            hl_trades};
}
