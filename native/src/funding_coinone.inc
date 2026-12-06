void read_coinone_currency(Json &result, const Json &body, const string &asset) {
    require(field(body, "result") == "success" && field(body, "error_code") == "0",
            "Coinone currency request failed");
    if (body.contains("server_time"))
        result["currency_server_time_ms"] = body.at("server_time");
    const auto *row = matching(body.at("currencies"), "symbol", asset, true);
    if (!row)
        return;
    require(field(*row, "symbol") == asset, "Coinone currency mismatch");
    // Currency status and terms apply at asset scope.
    asset_flags(result, *row, "deposit_status", "withdraw_status", "normal", "suspended");
    result["withdrawal_minimum"] = minimum(field(*row, "withdrawal_min_amount"));
    result["deposit_fee"] = minimum(field(*row, "deposit_fee"));
    result["withdrawal_fee"] = minimum(field(*row, "withdrawal_fee"));
    if (!field(*row, "max_precision").is_null())
        precision(result, field(*row, "max_precision"));
    result["status"] = "reported";
}
