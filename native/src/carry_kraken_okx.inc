Raw kraken_carry(const Get &get, const Market &m) {
    if (m.type != "swap" || !m.id.starts_with("PF_") || m.quote != "USD" ||
        m.details.value("contract_type", string{}) != "flexible_futures" ||
        m.details.value("inverse", true)) {
        throw std::runtime_error("expected Kraken flexible USD perpetual");
    }
    const string url = "https://futures.kraken.com/derivatives/api/v3/tickers/" + escape(m.id);
    const Response r = get(url);
    if (r.body.at("result") != "success")
        throw std::runtime_error("Kraken ticker error");
    const auto &ticker = r.body.at("ticker");
    // The native ticker endpoint still uses XBT; the instrument catalog may return BTC.
    const string pair = ticker.at("pair").get<string>();
    const bool same_pair = pair == m.base + ":" + m.quote || (m.base == "BTC" && pair == "XBT:USD");
    if (ticker.at("symbol") != m.id || ticker.at("tag") != "perpetual" || !same_pair ||
        ticker.at("suspended") != false || ticker.value("isUnderlyingMarketClosed", false) ||
        (m.details.value("tradfi", false) && !ticker.contains("isUnderlyingMarketClosed")))
        throw std::runtime_error("restricted or mismatched Kraken perpetual ticker");
    const Millis generated = iso_ms(r.body.at("serverTime").get<string>());
    Raw out;
    out.settlement = "USD";
    out.mark = point(r, url, ticker.at("markPrice"), generated, "response_server_time");
    out.index = point(r, url, ticker.at("indexPrice"), generated, "response_server_time");
    // Absolute fundingRate is a cash amount per contract per hour. Kraken supplies
    // the normalized relative rate independently for the current and following period.
    constexpr Millis hour = 60 * 60 * 1000;
    const auto hour_start = generated - generated % hour;
    if (hour_start <= 0 || hour_start > std::numeric_limits<Millis>::max() - hour)
        throw std::runtime_error("invalid Kraken funding clock");
    const auto rollover = hour_start + hour;
    for (auto [field, kind] : {std::pair{"relativeFundingRate", "current_accruing"},
                               std::pair{"relativeFundingRatePrediction", "next_period_prediction"}}) {
        enrich(out, field, [&] {
            const auto effective = string(kind) == "current_accruing" ? hour_start : rollover;
            auto record = rate(url, kind, ticker.at(field), r, generated, effective, 60);
            record["valid_until_ms"] = rollover;
            record["schedule_source"] =
                "https://support.kraken.com/articles/"
                "4844359082772-linear-multi-collateral-derivatives-contract-specifications";
            out.funding.push_back(std::move(record));
        });
    }
    return out;
}

const Json &okx_carry_row(const Response &r, const string &id, bool swap) {
    if (r.body.at("code") != "0")
        throw std::runtime_error("OKX carry request failed");
    const auto &rows = r.body.at("data");
    if (!rows.is_array() || rows.size() != 1 || rows.at(0).at("instId") != id ||
        (swap && rows.at(0).at("instType") != "SWAP"))
        throw std::runtime_error("mismatched or ambiguous OKX carry instrument");
    return rows.at(0);
}

Raw okx_carry(const Get &get, const Market &m) {
    const string root = "https://www.okx.com/api/v5/";
    const auto underlying = m.details.at("underlying").get<string>();
    const auto settlement = m.details.at("settle").get<string>();
    if (m.type != "swap" || m.details.value("linear", false) != true || m.details.value("inverse", true) ||
        underlying != m.base + "-" + m.quote || settlement.empty())
        throw std::runtime_error("expected identified linear OKX perpetual");
    const string mark_url = root + "public/mark-price?instType=SWAP&instId=" + escape(m.id);
    const string index_url = root + "market/index-tickers?instId=" + escape(underlying);
    const string funding_url = root + "public/funding-rate?instId=" + escape(m.id);
    const auto mark_response = get(mark_url);
    const auto &mark = okx_carry_row(mark_response, m.id, true);
    const auto index_response = get(index_url);
    const auto &index = okx_carry_row(index_response, underlying, false);
    Raw out;
    out.settlement = settlement;
    out.mark = point(mark_response, mark_url, mark.at("markPx"), timestamp(mark.at("ts")), "mark_data_time");
    out.index =
        point(index_response, index_url, index.at("idxPx"), timestamp(index.at("ts")), "index_data_time");
    try {
        const auto funding_response = get(funding_url);
        const auto &f = okx_carry_row(funding_response, m.id, true);
        const auto t = timestamp(f.at("ts"));
        enrich(out, "upcoming_funding", [&] {
            const auto upcoming = timestamp(f.at("fundingTime"));
            const auto next = timestamp(f.at("nextFundingTime"));
            if (f.at("method") != "current_period" || next <= upcoming || upcoming < t)
                throw std::runtime_error("unrecognized OKX funding schedule");
            Json minutes = nullptr;
            if (f.contains("prevFundingTime") && !f.at("prevFundingTime").is_null() &&
                f.at("prevFundingTime") != "") {
                const auto previous = timestamp(f.at("prevFundingTime"));
                if (previous > t || previous >= upcoming)
                    throw std::runtime_error("invalid OKX funding boundaries");
                if ((upcoming - previous) % 60000 == 0)
                    minutes = (upcoming - previous) / 60000;
            }
            auto record = rate(funding_url, "indicative_next", f.at("fundingRate"), funding_response, t,
                               upcoming, minutes);
            record["valid_until_ms"] = upcoming;
            record["following_settlement_ms"] = next;
            out.funding.push_back(std::move(record));
        });
        // Settled rate may have a different interval. Avoid inference about its period.
        if (f.value("settState", string{}) == "settled")
            enrich(out, "settled_funding", [&] {
                Json prior = nullptr;
                if (f.contains("prevFundingTime") && !f.at("prevFundingTime").is_null() &&
                    f.at("prevFundingTime") != "") {
                    const auto prev = timestamp(f.at("prevFundingTime"));
                    if (prev > t)
                        throw std::runtime_error("invalid OKX prior funding time");
                    prior = prev;
                }
                out.funding.push_back(rate(funding_url, "settled", f.at("settFundingRate"), funding_response,
                                           t, prior, nullptr));
            });
    } catch (const std::bad_alloc &) {
        throw;
    } catch (const std::exception &e) {
        out.issues.push_back({{"field", "funding"}, {"message", e.what()}});
    }
    return out;
}
