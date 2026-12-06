namespace extra_wallets {

void read_xt(Json &result, const Json &body, const string &asset) {
    require(field(body, "rc") == 0, "XT wallet request failed");
    const auto &rows = body.at("result");
    const auto *row = matching(rows, "currency", asset, true);
    if (!row)
        return;
    const auto &list = row->at("supportChains");
    chains(result, list, {"chain", "depositEnabled", "withdrawEnabled", true, false, "withdrawMinAmount"});
    for (std::size_t i = 0; i < list.size(); ++i) {
        const auto &detail = list[i];
        auto &entry = result["networks"][i];
        entry["deposit_minimum"] = minimum(field(detail, "depositMinAmount"));
        entry["deposit_fee_rate"] = minimum(field(detail, "depositFeeRate"));
        if (is_zero(entry["deposit_fee_rate"]))
            entry["deposit_fee"] = "0";
        entry["withdrawal_fee_asset"] = text(field(detail, "withdrawFeeCurrency"));
        entry["withdrawal_fee_amount"] = minimum(field(detail, "withdrawFeeAmount"));
        if (entry["withdrawal_fee_asset"].is_string() &&
            upper(entry["withdrawal_fee_asset"].get<string>()) == asset)
            fixed_fee(entry, entry["withdrawal_fee_amount"]);
        // XT describes this field as a future address. Keep it separate from verified token identity.
        entry["source_contract"] = text(field(detail, "contract"));
        precision(entry, field(detail, "withdrawPrecision"));
    }
    result["status"] = "reported";
}

void read_lbank(Json &result, const Json &body, const string &asset) {
    const auto &success = field(body, "result");
    const auto &code = field(body, "error_code");
    if ((success != "true" && success != true) || (body.contains("error_code") && code != 0)) {
        string error = "LBank V2 asset configuration request failed";
        if (code.is_number_integer() && code != 0)
            error += " (error_code " + scalar(code) + ")";
        throw std::runtime_error(error);
    }
    const auto &list = body.at("data");
    require(list.is_array(), "invalid LBank asset configuration list");
    std::set<string> seen;
    for (const auto &row : list) {
        const auto &code = field(row, "assetCode");
        require(row.is_object() && (code.is_null() || code.is_string()), "invalid LBank asset code");
        if (!code.is_string() || upper(code.get<string>()) != asset)
            continue;
        const auto id = text(field(row, "chainName"));
        require(!id.is_null() && seen.insert(id.get<string>()).second, "missing or duplicate LBank chain name");
        auto entry = network(id, enum_flag(field(row, "canDeposit"), true, false),
                             enum_flag(field(row, "canDraw"), true, false));
        entry["memo_required"] = enum_flag(field(row, "hasMemo"), true, false);
        entry["contract_address"] = text(field(row, "contractInfo"));
        const auto &fee = field(row, "assetFee");
        entry["withdrawal_minimum"] = minimum(field(fee, "minAmt"));
        entry["deposit_minimum"] = minimum(field(fee, "minDepositAmt"));
        entry["withdrawal_fee_asset"] = text(field(fee, "feeCode"));
        entry["withdrawal_fee_amount"] = minimum(field(fee, "feeAmt"));
        entry["withdrawal_fee_rate"] = minimum(field(fee, "feeRate"));
        const auto &fee_asset = entry["withdrawal_fee_asset"];
        const bool same_fee_asset = fee_asset.is_string() && upper(fee_asset.get<string>()) == asset;
        if (field(fee, "type") == 1 && same_fee_asset)
            fixed_fee(entry, entry["withdrawal_fee_amount"]);
        else if (field(fee, "type") == 2 || field(fee, "type") == 3)
            entry["withdrawal_fee_type"] = "rate_or_unverified";
        const auto deposit_fee = minimum(field(fee, "depositFee"));
        if (is_zero(deposit_fee) || same_fee_asset)
            entry["deposit_fee"] = deposit_fee;
        precision(entry, field(fee, "scale"));
        result["networks"].push_back(std::move(entry));
    }
    if (!result["networks"].empty())
        result["status"] = "reported";
}

void read_bitrue(Json &result, const Json &body, const string &asset) {
    const auto *row = matching(body.at("coins"), "coin", asset, true);
    if (!row)
        return;
    const auto &list = row->at("chainDetail");
    chains(result, list, {"chain", "enableDeposit", "enableWithdraw", true, false, "minWithdraw"});
    for (std::size_t i = 0; i < list.size(); ++i) {
        const auto &detail = list[i];
        auto &entry = result["networks"][i];
        entry["currency_id"] = text(field(detail, "originCoin"));
        entry["memo_type"] = text(field(detail, "tagType"));
        entry["withdrawal_fee_amount"] = minimum(field(detail, "withdrawFee"));
        constraint(entry, "withdrawal_maximum", field(detail, "maxWithdraw"));
    }
    result["status"] = "reported";
}

void read_valr(Json &result, const Json &body, const string &asset) {
    const auto *row = matching(body, "symbol", asset);
    if (!row)
        return;
    const auto &list = field(*row, "supportedNetworks");
    if (!row->contains("supportedNetworks") || (list.is_array() && list.empty())) {
        result["deposit"] = false;
        result["withdrawal"] = false;
    } else {
        chains(result, list, {"networkType", "deposit", "withdraw", true, false, "minimumWithdrawAmount",
                              nullptr, "networkLongName"});
        for (std::size_t i = 0; i < list.size(); ++i) {
            auto &entry = result["networks"][i];
            entry["withdrawal_fee_estimate"] = minimum(field(list[i], "estimatedSendCost"));
            entry["withdrawal_fee_access"] = "private";
            precision(entry, field(list[i], "withdrawalDecimalPlaces"));
        }
    }
    result["status"] = "reported";
}

struct Source {
    const char *venue;
    const char *url;
    const char *documentation;
    void (*read)(Json &, const Json &, const string &);
};

constexpr Source sources[] = {
    {"xt", "https://sapi.xt.com/v4/public/wallet/support/currency",
     "https://doc.xt.com/docs/spot/Deposit&Withdrawal/GetSupportedCurrencies", read_xt},
    {"lbank", "https://api.lbank.info/v2/assetConfigs.do?assetCode=",
     "https://www.lbank.info/docs/#coin-information", read_lbank},
    {"bitrue", "https://openapi.bitrue.com/api/v1/exchangeInfo",
     "https://www.bitrue.com/api_docs_includes_file/spot/index.html#exchange-information", read_bitrue},
    {"valr", "https://api.valr.com/v1/public/currencies",
     "https://github.com/valrdotcom/valr-agent-skills/blob/main/references/currencies.md#supported-currencies", read_valr},
};

const Source *find_source(const string &venue) {
    const auto found = std::ranges::find(sources, venue, &Source::venue);
    return found == std::end(sources) ? nullptr : found;
}

} // namespace extra_wallets

string extra_public_funding_url(const string &venue, const string &asset) {
    const auto *source = extra_wallets::find_source(venue);
    if (!source)
        return {};
    const string url = source->url;
    return venue == "lbank" ? url + escape(lower(asset)) : url;
}

string extra_public_funding_docs(const string &venue) {
    const auto *source = extra_wallets::find_source(venue);
    return source ? source->documentation : string{};
}

bool read_extra_public_funding(Json &result, const string &venue, const string &asset, const Json &body) {
    const auto *source = extra_wallets::find_source(venue);
    if (!source)
        return false;
    source->read(result, body, asset);
    return true;
}
