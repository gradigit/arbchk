Json coinone_replay(const string &asset, const Json &currency) {
    const string endpoint = "https://api.coinone.co.kr/public/v2/currencies/" + asset;
    int requests = 0;
    const auto result = funding(
        [&](const string &url) {
            ++requests;
            check(url == endpoint, "Coinone currency API URL");
            return Response{
                {{"result", "success"}, {"error_code", "0"}, {"server_time", 1940},
                 {"currencies", Json::array({currency})}},
                2000, 2050, 1990};
        },
        "coinone", asset);
    check(requests == 1, "Coinone funding requests only the official currency endpoint");
    return result;
}

void coinone_currency_cases() {
    const auto bitcoin = coinone_replay("BTC", {{"symbol", "BTC"}, {"deposit_status", "normal"},
                                                {"withdraw_status", "normal"}, {"deposit_fee", "0"},
                                                {"withdrawal_fee", "0.0008"}, {"withdrawal_min_amount", "0.0001"},
                                                {"max_precision", 8}});
    check(bitcoin.at("status") == "reported" && bitcoin.at("deposit") == true &&
              bitcoin.at("withdrawal") == true && bitcoin.at("deposit_fee") == "0" &&
              bitcoin.at("withdrawal_fee") == "0.0008" && bitcoin.at("withdrawal_minimum") == "0.0001" &&
              bitcoin.at("withdrawal_precision_step") == "1e-8",
          "Coinone reports asset-level directions and terms");
    check(bitcoin.at("checked_at_ms") == 2050 && bitcoin.at("source_response_at_ms") == 1990 &&
              bitcoin.at("currency_server_time_ms") == 1940 && bitcoin.at("networks").empty() &&
              !bitcoin.contains("network_observation"),
          "Coinone retains currency observation clocks and leaves chains unavailable");

    const Json peer = {{"venue", "gate"}, {"asset", "BTC"}, {"status", "reported"}, {"checked_at_ms", 2050},
                       {"networks", Json::array({{{"network", "BTC"}, {"chain_id", "bitcoin"},
                                                 {"asset_identity", "bitcoin/native:BTC"},
                                                 {"deposit", true}, {"withdrawal", true},
                                                 {"deposit_fee", "0"}, {"withdrawal_fee", "0.0001"}}})}};
    const auto amount = parse_decimal("0.01");
    const auto outbound =
        transfer_proof("BTC", "coinone", "gate", bitcoin, peer, amount, 2150, 300, TransferAmount::debit);
    check(outbound.at("status") == "unknown" && outbound.at("directional_evidence") == "unknown" &&
              outbound.at("selected").is_null() && outbound.at("candidates").empty() &&
              outbound.at("reasons") == Json::array({"withdrawal_no_chain_specific_observation"}) &&
              outbound.at("withdrawal_evidence").at("reported_withdrawal") == true,
          "Coinone asset-wide withdrawal status cannot support a chain-specific transfer");
    const auto inbound =
        transfer_proof("BTC", "gate", "coinone", peer, bitcoin, amount, 2150, 300, TransferAmount::delivery);
    check(inbound.at("status") == "unknown" && inbound.at("directional_evidence") == "unknown" &&
              inbound.at("selected").is_null() && inbound.at("candidates").empty() &&
              inbound.at("reasons") == Json::array({"deposit_no_chain_specific_observation"}) &&
              inbound.at("deposit_evidence").at("reported_deposit") == true,
          "Coinone asset-wide deposit status cannot support a chain-specific transfer");

    const auto tether = coinone_replay("USDT", {{"symbol", "USDT"}, {"deposit_status", "suspended"},
                                                {"withdraw_status", "unrecognized"}, {"max_precision", 6}});
    check(tether.at("deposit") == false && tether.at("withdrawal").is_null() && tether.at("networks").empty(),
          "Coinone independently preserves suspended and unknown currency directions");

    const auto won = coinone_replay("KRW", {{"symbol", "KRW"}, {"deposit_status", "normal"},
                                            {"withdraw_status", "normal"}, {"max_precision", 0}});
    check(won.at("deposit") == true && won.at("withdrawal") == true && won.at("networks").empty(),
          "Coinone fiat observations remain asset-level");
}
