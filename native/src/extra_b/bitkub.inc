const string bitkub_root = "https://api.bitkub.com/api/v3/market/";

const Json &bitkub_result(const Response &response) {
    if (response.body.at("error") != 0)
        throw std::runtime_error("Bitkub API reported an error");
    return response.body.at("result");
}

Catalog bitkub_catalog(const Get &get) {
    auto response = get(bitkub_root + "symbols");
    const auto &rows = bitkub_result(response);
    if (!rows.is_array() || rows.empty())
        throw std::runtime_error("Bitkub symbols unavailable");
    Catalog catalog;
    unsigned invalid = 0;
    for (const auto &row : rows) {
        try {
            if (row.at("market_segment").get<string>() != "SPOT")
                continue;
            Market market{row.at("symbol").get<string>(), row.at("base_asset").get<string>(),
                          row.at("quote_asset").get<string>(), "spot"};
            if (market.base.empty() || market.quote.empty() ||
                market.id != market.base + "_" + market.quote) {
                ++invalid;
                continue;
            }
            // Some symbols route through Bitkub Broker. Keep these visible but
            // exclude them from comparisons of directly observed exchange books.
            market.tradable = row.value("status", string{}) == "active" &&
                              row.value("source", string{}) == "exchange" && row.contains("freeze_buy") &&
                              row.at("freeze_buy") == false && row.contains("freeze_sell") &&
                              row.at("freeze_sell") == false && row.contains("freeze_cancel") &&
                              row.at("freeze_cancel") == false;
            for (const char *key : {"status", "source", "pairing_id", "min_quote_size", "freeze_buy",
                                    "freeze_sell", "freeze_cancel", "price_step", "base_quantity_scale"}) {
                if (row.contains(key))
                    market.details[key] = row.at(key);
            }
            market.details["amount_unit"] = "base";
            if (row.contains("min_quote_size"))
                market.details["min_notional"] = scalar(row.at("min_quote_size"));
            if (row.contains("base_quantity_scale"))
                market.details["size_step"] = quantity_step(row.at("base_quantity_scale"));
            catalog.markets.push_back(std::move(market));
        } catch (const std::exception &) {
            ++invalid;
        }
    }
    if (invalid) {
        catalog.complete = false;
        catalog.issues.push_back(std::to_string(invalid) + " malformed Bitkub symbol records");
    }
    return catalog;
}

// The documented example uses epoch milliseconds. The exchange's BTC_THB
// endpoint also returns epoch seconds; reject any other scale.
Millis bitkub_trade_ms(const Json &value) {
    const string timestamp = scalar(value);
    if ((timestamp.size() != 10 && timestamp.size() != 13) || timestamp.front() == '0' ||
        timestamp.find_first_not_of("0123456789") != string::npos)
        throw std::runtime_error("invalid Bitkub trade timestamp");
    const Millis epoch = std::stoll(timestamp);
    return timestamp.size() == 10 ? epoch * 1000 : epoch;
}

Adapter bitkub() {
    return {"bitkub",
            "bitkub",
            "https://api.bitkub.com/docs",
            bitkub_catalog,
            [](const Get &get, const Market &market) {
                auto response = get(bitkub_root + "depth?sym=" + escape(lower(market.id)) + "&lmt=50");
                const auto &body = bitkub_result(response);
                auto bids = pair_levels(body.at("bids"));
                auto asks = pair_levels(body.at("asks"));
                return make_book(std::move(response), std::move(bids), std::move(asks));
            },
            [](const Get &get, const Market &market, int count) {
                Json out = Json::array();
                if (count < 1)
                    return out;
                auto response = get(bitkub_root + "trades?sym=" + escape(lower(market.id)) +
                                    "&lmt=" + std::to_string(count));
                const auto &rows = bitkub_result(response);
                if (!rows.is_array())
                    throw std::runtime_error("invalid Bitkub trade response");
                for (const auto &row : rows) {
                    if (!row.is_array() || row.size() < 4)
                        throw std::runtime_error("invalid Bitkub trade record");
                    // v3 includes a side but does not document the aggressor convention.
                    out.push_back({{"id", nullptr},
                                   {"time_ms", bitkub_trade_ms(row.at(0))},
                                   {"price", scalar(row.at(1))},
                                   {"amount", scalar(row.at(2))},
                                   {"side", nullptr},
                                   {"reported_side", row.at(3)}});
                }
                std::stable_sort(out.begin(), out.end(), [](const Json &a, const Json &b) {
                    return a.at("time_ms").get<Millis>() > b.at("time_ms").get<Millis>();
                });
                if (out.size() > static_cast<size_t>(count))
                    out.erase(out.begin() + count, out.end());
                return out;
            }};
}
