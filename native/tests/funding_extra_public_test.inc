void extra_public_funding_cases() {
    const auto xt = funding(
        [](const string &url) {
            check(url == "https://sapi.xt.com/v4/public/wallet/support/currency", "XT documented endpoint");
            return Response{parse_wire(R"({"rc":0,"result":[{"currency":"btc","supportChains":[
              {"chain":"Bitcoin","depositEnabled":true,"withdrawEnabled":false,"depositFeeRate":0.0,
                "depositMinAmount":0.00000100000000000001,"withdrawMinAmount":0.0007,
                "withdrawPrecision":8,"withdrawFeeAmount":0.0005,"withdrawFeeCurrency":"btc"},
              {"chain":"Ethereum","depositEnabled":"true","withdrawEnabled":true,"depositFeeRate":0.1,
                "contract":"futureAddress","withdrawFeeAmount":1,"withdrawFeeCurrency":"eth"}]}]})"),
                            2000, 2050, 1000};
        },
        "xt", "BTC");
    const auto &xt_btc = xt.at("networks").at(0);
    const auto &xt_eth = xt.at("networks").at(1);
    check(xt.at("status") == "reported" && xt.at("deposit").is_null() && xt.at("withdrawal").is_null() &&
              xt_btc.at("network") == "Bitcoin" && xt_btc.at("deposit") == true &&
              xt_btc.at("withdrawal") == false && xt_btc.at("deposit_fee") == "0" &&
              xt_btc.at("deposit_minimum") == "0.00000100000000000001" &&
              xt_btc.at("withdrawal_fee") == "0.0005" && xt_btc.at("withdrawal_precision_step") == "1e-8" &&
              xt_eth.at("deposit").is_null() && !xt_eth.contains("deposit_fee") &&
              !xt_eth.contains("withdrawal_fee") && xt_eth.at("asset_identity").is_null(),
          "XT directions and exact fee evidence stay scoped to the reported network and asset");
    invalid("xt", R"({"rc":1,"result":[]})");
    invalid("xt", R"({"rc":0,"result":[{"currency":"BTC"},{"currency":"btc"}]})");

    const auto lbank = funding(
        [](const string &url) {
            check(url == "https://api.lbank.info/v2/assetConfigs.do?assetCode=usdt", "LBank V2 endpoint");
            return Response{parse_wire(R"({"result":"true","data":[
              {"assetCode":"eth","chainName":"trc20","canDeposit":true,"canDraw":true},
              {"assetCode":"usdt","chainName":"trc20","canDraw":false,"canStationDraw":true,"canDeposit":true,
                "hasMemo":true,"contractInfo":"T111111111111111111111111111111111",
                "assetFee":{"type":1,"feeCode":"usdt","scale":8,"minAmt":"1.01","minDepositAmt":"0.1",
                            "feeAmt":"0.01","feeRate":"0","depositFee":"0"}},
              {"assetCode":"USDT","chainName":"erc20","canDraw":true,"assetFee":{"type":3,"feeCode":"ETH",
                "feeAmt":"1","feeRate":"0.1"}}]})"), 2000, 2050, 1000};
        },
        "lbank", "USDT");
    const auto &tron = lbank.at("networks").at(0);
    const auto &eth = lbank.at("networks").at(1);
    check(lbank.at("status") == "reported" && lbank.at("networks").size() == 2 &&
              lbank.at("source") == "https://api.lbank.info/v2/assetConfigs.do?assetCode=usdt" &&
              lbank.at("documentation") == "https://www.lbank.info/docs/#coin-information" &&
              lbank.at("deposit").is_null() && tron.at("deposit") == true && tron.at("withdrawal") == false &&
              tron.at("memo_required") == true && tron.at("withdrawal_fee") == "0.01" &&
              tron.at("withdrawal_minimum") == "1.01" && tron.at("deposit_fee") == "0" &&
              eth.at("deposit").is_null() && eth.at("withdrawal_fee_type") == "rate_or_unverified" &&
              !eth.contains("withdrawal_fee"),
          "LBank distinguishes internal transfer and on-chain withdrawal and validates fee type and currency");
    string lbank_error;
    try {
        replay("lbank", R"({"result":"false","error_code":10601,"data":null})");
    } catch (const std::exception &error) {
        lbank_error = error.what();
    }
    check(lbank_error == "LBank V2 asset configuration request failed (error_code 10601)",
          "LBank application failure retains the provider error code");
    invalid("lbank", R"({"result":"true","error_code":10007,"data":[]})");
    invalid("lbank", R"({"code":0,"data":{"list":[]}})");
    invalid("lbank", R"({"result":"true","data":[{"assetCode":"btc","chainName":"btc"},
        {"assetCode":"btc","chainName":"btc"}]})");
    const auto lbank_empty = replay("lbank", R"({"result":true,"error_code":0,"data":[]})");
    check(lbank_empty.at("status") == "no_matching_record" && lbank_empty.at("networks").empty() &&
              lbank_empty.at("deposit").is_null() && lbank_empty.at("withdrawal").is_null(),
          "LBank empty response has no accessible network record");
    int lbank_attempts = 0;
    string transport_error;
    try {
        funding([&](const string &) -> Response {
            ++lbank_attempts;
            throw std::runtime_error("fixture transport failure");
        }, "lbank", "BTC");
    } catch (const std::exception &error) {
        transport_error = error.what();
    }
    check(lbank_attempts == 1 && transport_error == "fixture transport failure",
          "LBank uses one documented endpoint and preserves its transport error");

    const auto bitrue = replay("bitrue", R"({"symbols":[],"coins":[{"coin":"btr","chainDetail":[
      {"originCoin":"btr","tagType":"","chain":"ETH","enableWithdraw":false,"enableDeposit":true,
        "withdrawFee":"42.00000000","minWithdraw":"84.00000000","maxWithdraw":"10000000.00000000"},
      {"originCoin":"btr_bep20","tagType":"","chain":"BSC","enableWithdraw":true,"enableDeposit":false}]}]})",
                              "BTR");
    const auto &btr = bitrue.at("networks").at(0);
    check(bitrue.at("source") == "https://openapi.bitrue.com/api/v1/exchangeInfo" &&
              bitrue.at("status") == "reported" && bitrue.at("withdrawal").is_null() &&
              btr.at("currency_id") == "btr" && btr.at("deposit") == true && btr.at("withdrawal") == false &&
              btr.at("withdrawal_maximum") == "10000000.00000000" && !btr.contains("withdrawal_fee") &&
              btr.at("withdrawal_fee_amount") == "42.00000000" && btr.at("asset_identity").is_null(),
          "Bitrue chain statuses preserve reported limits and fee amount without assuming denomination");
    invalid("bitrue", R"({"symbols":[],"coins":{}})");

    const auto valr = replay("valr", R"([{"symbol":"BTC","shortName":"BTC","supportedNetworks":[
      {"networkType":"Bitcoin","networkLongName":"Bitcoin","minimumWithdrawAmount":"0.0002",
        "estimatedSendCost":"0.000012","deposit":true,"withdraw":false,"withdrawalDecimalPlaces":"8"}]}])");
    const auto &valr_btc = valr.at("networks").at(0);
    check(valr.at("source") == "https://api.valr.com/v1/public/currencies" &&
              valr.at("status") == "reported" && valr.at("deposit").is_null() &&
              valr_btc.at("withdrawal") == false && valr_btc.at("deposit") == true &&
              valr_btc.at("withdrawal_precision_step") == "1e-8" &&
              valr_btc.at("withdrawal_fee_estimate") == "0.000012" && !valr_btc.contains("withdrawal_fee"),
          "VALR cached withdrawal cost is only indicative");
    const auto no_networks = replay("valr", R"([{"symbol":"BTC","shortName":"BTC"}])");
    check(no_networks.at("status") == "reported" && no_networks.at("networks").empty() &&
              no_networks.at("deposit") == false && no_networks.at("withdrawal") == false,
          "VALR documents both directions unavailable when no networks are exposed");
    invalid("valr", R"([{"symbol":"BTC","supportedNetworks":"Bitcoin"}])");
}
