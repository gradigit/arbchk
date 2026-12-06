#include "arb/api.hpp"
#include "arb/transfer.hpp"
#include <stdexcept>

namespace {
using namespace arb;

void check(bool valid, const char *message) {
    if (!valid)
        throw std::runtime_error(message);
}

Json replay(const string &venue, const char *payload, const string &asset = "BTC") {
    return funding(
        [&](const string &url) {
            check(url.starts_with("https://"), "funding URL");
            return Response{Json::parse(payload), 2000, 2050, 1000};
        },
        venue, asset);
}

void invalid(const string &venue, const char *payload) {
    try {
        replay(venue, payload);
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("accepted malformed funding for " + venue);
}

#include "funding_bitfinex_test.inc"
#include "funding_coinone_test.inc"
#include "funding_extra_public_test.inc"
} // namespace

void test_funding() {
    using namespace arb;
    bitfinex_cases();
    coinone_currency_cases();
    extra_public_funding_cases();
    const auto unknown = funding(
        [](const string &) -> Response { throw std::runtime_error("unsupported venue fetched a URL"); },
        "krakenfutures", "BTC");
    check(unknown.at("status") == "unsupported" && unknown.at("source").is_null(), "unsupported funding");
    const auto private_status = funding(
        [](const string &) -> Response { throw std::runtime_error("private venue fetched a URL"); },
        "upbit", "BTC");
    check(private_status.at("status") == "private" && private_status.at("source").is_null() &&
              private_status.at("documentation") == "https://docs.upbit.com/kr/reference/get-service-status",
          "private funding is described without an HTTP request");

    const auto kraken = replay("kraken", R"({"components":[
        {"id":"x","group_id":"other","name":"Bitcoin (BTC) - Rewards","status":"operational"},
        {"id":"y","group_id":"8nh7rvvs6mjh","name":"X (BTCX) - X","status":"operational"},
        {"id":"z","group_id":"8nh7rvvs6mjh","name":"Bitcoin (BTC) - Lightning","status":"operational"}]})");
    check(kraken.at("status") == "component_health" && kraken.at("networks").size() == 1, "Kraken group");
    check(kraken.at("networks").at(0).at("network") == "Lightning" &&
              kraken.at("networks").at(0).at("deposit").is_null(),
          "health is not enabled");
    check(kraken.at("checked_at_ms") == 2050 && kraken.at("source_response_at_ms") == 1000,
          "funding timestamps");
    invalid(
        "kraken",
        R"json({"components":[{"id":"a","group_id":"8nh7rvvs6mjh","name":"BTC (BTC)"},{"id":"a","group_id":"8nh7rvvs6mjh","name":"BTC (BTC)"}]})json");

    const auto bitstamp = replay(
        "bitstamp",
        R"([{"currency":"BTC","deposit":"Enabled","withdrawal":"Disabled","networks":[{"network":"BTC","deposit":"enabled","withdrawal":"Enabled","withdrawal_minimum_amount":"0.00000100000000000001"}]}])");
    check(bitstamp.at("deposit") == true && bitstamp.at("withdrawal") == false, "Bitstamp overall");
    const auto &bs = bitstamp.at("networks").at(0);
    check(bs.at("deposit").is_null() && bs.at("withdrawal") == true &&
              bs.at("withdrawal_minimum") == "0.00000100000000000001",
          "Bitstamp enums and precision");

    const auto htx = replay(
        "htx",
        R"({"code":200,"data":[{"currency":"btc","chains":[{"chain":"basecbbtc","displayName":"BASE","withdrawStatus":"prohibited","depositStatus":"allowed"}]}]})");
    check(htx.at("networks").at(0).at("network") == "basecbbtc" &&
              htx.at("networks").at(0).at("withdrawal") == false && htx.at("deposit").is_null(),
          "HTX raw chain");
    invalid("htx", R"({"code":500,"data":[]})");

    const auto gate = replay(
        "gate",
        R"({"currency":"BTC","deposit_disabled":true,"chains":[{"name":"BSC","withdraw_disabled":false,"deposit_disabled":true,"withdraw_delayed":true,"addr":"0xAbC"}]})");
    const auto &g = gate.at("networks").at(0);
    check(g.at("deposit") == false && g.at("withdrawal") == true && g.at("withdrawal_delayed") == true &&
              g.at("contract_address") == "0xAbC" && gate.at("deposit").is_null(),
          "Gate chain flags");
    invalid("gate", R"({"currency":"BTC","chains":[{"name":"BTC"},{"name":"BTC"}]})");

    const auto kucoin = replay(
        "kucoin",
        R"({"code":"200000","data":{"currency":"BTC","chains":[{"chainId":"btc","chainName":"Bitcoin","isDepositEnabled":"true","isWithdrawEnabled":false,"contractAddress":""}]}})");
    check(kucoin.at("networks").at(0).at("deposit").is_null() &&
              kucoin.at("networks").at(0).at("contract_address").is_null(),
          "KuCoin malformed/empty metadata");
    invalid("kucoin", R"({"code":"200000","data":{"currency":"ETH","chains":[]}})");

    const auto bitget = replay(
        "bitget",
        R"({"code":"00000","data":[{"coin":"BTC","transfer":"true","chains":[{"chain":"BTC","withdrawable":"false","rechargeable":"true","minWithdrawAmount":"-0.1"}]}]})");
    const auto &bg = bitget.at("networks").at(0);
    check(bg.at("deposit") == true && bg.at("withdrawal") == false && bg.at("withdrawal_minimum").is_null() &&
              bitget.at("deposit").is_null(),
          "Bitget transfer and minima");
    const auto coinex = replay(
        "coinex",
        R"({"code":0,"data":{"asset":{"ccy":"BTC","deposit_enabled":true,"withdraw_enabled":false},"chains":[{"chain":"BTC","deposit_enabled":false,"withdraw_enabled":false}]}})");
    check(coinex.at("deposit") == true && coinex.at("networks").at(0).at("deposit") == false,
          "CoinEx scopes");

    const auto bithumb = replay(
        "bithumb",
        R"({"status":"0000","data":[{"currency":"BTC","net_type":"BTC","deposit_status":1,"withdrawal_status":0},{"currency":"BTC","net_type":"BSC","deposit_status":true,"withdrawal_status":"1"}]})");
    check(bithumb.at("networks").at(0).at("deposit") == true &&
              bithumb.at("networks").at(0).at("withdrawal") == false &&
              bithumb.at("networks").at(1).at("deposit").is_null() &&
              bithumb.at("networks").at(1).at("withdrawal").is_null(),
          "Bithumb exact flag types");
    invalid("bithumb",
            R"({"status":"0000","data":[{"currency":"BAD","net_type":"BTC","deposit_status":1}]})");
    const auto bithumb_with_fees = [](const char *fee_payload) {
        return funding([&](const string &url) -> Response {
            if (url == "https://api.bithumb.com/public/assetsstatus/multichain/USDT")
                return {Json::parse(R"({"status":"0000","data":[
                  {"currency":"USDT","net_type":"ETH","deposit_status":1,"withdrawal_status":1},
                  {"currency":"USDT","net_type":"TRX","deposit_status":1,"withdrawal_status":0},
                  {"currency":"USDT","net_type":"KAIA","deposit_status":1,"withdrawal_status":1},
                  {"currency":"USDT","net_type":"APT","deposit_status":1,"withdrawal_status":1}]})"),
                        2000, 2100, 2000};
            check(url == "https://api.bithumb.com/v2/fee/inout/USDT", "Bithumb fee URL");
            if (!fee_payload)
                throw std::runtime_error("fixture timeout");
            return {Json::parse(fee_payload), 2100, 2200, 2000};
        }, "bithumb", "USDT");
    };
    const auto usdt = bithumb_with_fees(R"([{"currency":"USDT","networks":[
        {"net_name":"Kaia","deposit_fee_quantity":"0","deposit_minimum_quantity":"0",
         "withdraw_fee_quantity":null,"withdraw_rate":"0.01","withdraw_fee_min":"0.2","withdraw_fee_max":"10"},
        {"net_name":"Tron","deposit_fee_quantity":"0.1","deposit_minimum_quantity":"2",
         "withdraw_fee_quantity":"0","withdraw_rate":null,"withdraw_minimum_quantity":"0.1"},
        {"net_name":"Ethereum","deposit_fee_quantity":"0","deposit_minimum_quantity":"0",
         "withdraw_fee_quantity":"4","withdraw_rate":null,"withdraw_minimum_quantity":"4"},
        {"net_name":"Unmapped","withdraw_fee_quantity":"999"}]}])");
    const auto &eth_fee = usdt.at("networks").at(0);
    const auto &trx_fee = usdt.at("networks").at(1);
    const auto &kaia_fee = usdt.at("networks").at(2);
    check(usdt.at("fee_schedule").at("status") == "reported" && eth_fee.at("withdrawal_fee") == "4" &&
              eth_fee.at("withdrawal_fee_type") == "fixed" && eth_fee.at("fee_schedule").at("checked_at_ms") == 2200 &&
              trx_fee.at("withdrawal") == false && trx_fee.at("deposit_fee_threshold") == "2" &&
              trx_fee.at("deposit_fee_below_threshold") == "0.1" && !trx_fee.contains("deposit_minimum") &&
              trx_fee.at("asset_identity") == "tron/token:TR7NHqjeKQxGTCi8q8ZY4pL8otSzgjLj6t" &&
              kaia_fee.at("withdrawal_fee_type") == "rate_or_unverified" && !kaia_fee.contains("withdrawal_fee") &&
              kaia_fee.at("withdrawal_fee_maximum") == "10" && !usdt.at("networks").at(3).contains("withdrawal_fee"),
          "Bithumb joins the exact network's schedule without overriding directions or confusing threshold fees");
    for (const auto payload : {static_cast<const char *>(nullptr),
                              R"([{"currency":"USDT","networks":[{"net_name":"Ethereum"},{"net_name":"Ethereum"}]}])"}) {
        const auto failed = bithumb_with_fees(payload);
        check(failed.at("status") == "reported" && failed.at("fee_schedule").contains("error") &&
                  failed.at("networks").at(0).at("deposit") == true &&
                  !failed.at("networks").at(0).contains("withdrawal_fee"),
              "Bithumb fee failures retain wallet directions without pricing a fee");
    }
    const auto coinone = replay(
        "coinone",
        R"({"result":"success","error_code":"0","currencies":[{"symbol":"BTC","withdraw_status":"normal","deposit_status":"suspended","withdrawal_min_amount":"0.00010","deposit_fee":"0","withdrawal_fee":"0.0004","max_precision":8}]})");
    check(coinone.at("deposit") == false && coinone.at("withdrawal") == true &&
              coinone.at("networks").empty() && coinone.at("withdrawal_fee") == "0.0004" &&
              coinone.at("deposit_fee") == "0" && coinone.at("withdrawal_precision_step") == "1e-8",
          "Coinone aggregate only");
    const auto missing =
        replay("coinone", R"({"result":"success","error_code":"0","currencies":[{"symbol":"ETH"}]})");
    check(missing.at("status") == "no_matching_record" && missing.at("deposit").is_null(),
          "No false disabled");
    invalid("coinone",
            R"({"result":"success","error_code":"0","currencies":[{"symbol":"BTC"},{"symbol":"BTC"}]})");

    const auto digitalx = replay(
        "digitalx",
        R"({"success":true,"data":[{"name":"btc","withdrawalStatus":"launched","withdrawalMaxAmountPerRequest":"10","networkList":[{"name":"BTC","depositStatus":"launched","withdrawalStatus":"stopped"}]}]})");
    const auto &dex_chain = digitalx.at("networks").at(0);
    check(digitalx.at("withdrawal").is_null() && dex_chain.at("withdrawal") == false &&
              dex_chain.at("withdrawal_maximum") == "10" && dex_chain.at("deposit_fee") == "0" &&
              !dex_chain.contains("deposit_minimum"),
          "Digital X deprecated default");
    const auto bitvavo = replay(
        "bitvavo",
        R"({"symbol":"BTC","depositStatus":"OK","withdrawalStatus":"MAINTENANCE","networks":["BTC","BSC"]})");
    check(bitvavo.at("withdrawal") == false && bitvavo.at("networks").at(0).at("withdrawal").is_null(),
          "Bitvavo asset only");
    const auto max = replay(
        "max",
        R"([{"currency":"btc","networks":[{"id":"bscbtc","network_protocol":"bsc-bep20","withdrawal_enabled":true,"deposit_enabled":false,"token_contract_address":"0x00"}]}])");
    check(max.at("networks").at(0).at("deposit") == false &&
              max.at("networks").at(0).at("display_name") == "bsc-bep20",
          "MAX network ID and protocol");
    const auto bitopro = replay(
        "bitopro",
        R"json({"data":[{"currency":"BTC (ERC20)","withdraw":true},{"currency":"BTC","deposit":true},{"currency":"BTCX","withdraw":true}]})json");
    check(bitopro.at("deposit").is_null() && bitopro.at("networks").size() == 2 &&
              bitopro.at("networks").at(0).at("network") == "ERC20" &&
              bitopro.at("networks").at(1).at("network").is_null(),
          "BitoPro unnamed/qualified route separation");
    const auto poloniex = replay(
        "poloniex",
        R"({"coin":"BTC","externalTransferEnabled":true,"networkList":[{"coin":"BTCBASE","blockchain":"ETHBASE","depositEnable":true,"withdrawalEnable":false,"depositAddress":"shared","withdrawMin":"-1"}]})");
    const auto &p = poloniex.at("networks").at(0);
    check(p.at("network") == "BTCBASE" && p.at("blockchain") == "ETHBASE" && p.at("withdrawal") == false &&
              p.at("contract_address").is_null() && p.at("withdrawal_minimum").is_null(),
          "Poloniex route currency and directional flags");

    const auto whitebit = replay("whitebit", R"({
      "BTC":{"can_deposit":true,"can_withdraw":true,"confirmations":{"BTC":2},
      "networks":{"deposits":["BTC","BEP20"],"withdraws":["BTC"]},
      "limits":{"deposit":{"BTC":{"min":"0.0001","max":"0"}},"withdraw":{"BTC":{"min":"0.002"}}}}
    })");
    const auto &btc = whitebit.at("networks").at(1);
    check(whitebit.at("status") == "reported" && btc.at("asset_identity") == "bitcoin/native:BTC" &&
              btc.at("deposit") == true && btc.at("withdrawal") == true && btc.at("deposit_minimum") == "0.0001" &&
              btc.at("withdrawal_minimum") == "0.002" && !btc.contains("deposit_maximum") &&
              whitebit.at("networks").at(0).at("withdrawal").is_null(),
          "WhiteBIT direction and limits use network scope");
    invalid("whitebit", R"({"success":false,"message":"error"})");

    const auto documented_kucoin = replay("kucoin", R"({"code":"200000","data":{"currency":"BTC","chains":[
       {"chainId":"btc","isDepositEnabled":true,"isWithdrawEnabled":true,"depositMinSize":"0.0001",
        "withdrawalMinSize":"0.00018","withdrawalMinFee":"0.00009","withdrawFeeRate":"0",
        "withdrawPrecision":8,"maxWithdraw":null,"maxDeposit":null,"contractAddress":""},
       {"chainId":"bech32","withdrawalMinFee":"0.00009","withdrawFeeRate":"0.01","withdrawPrecision":8},
       {"chainId":"btcln","withdrawPrecision":8}]}})");
    const auto &fixed = documented_kucoin.at("networks").at(0);
    check(fixed.at("deposit_minimum") == "0.0001" && fixed.at("withdrawal_fee") == "0.00009" &&
              fixed.at("withdrawal_precision_step") == "1e-8" &&
              !documented_kucoin.at("networks").at(1).contains("withdrawal_fee") &&
              documented_kucoin.at("networks").at(1).at("requires_address_format") == true &&
              documented_kucoin.at("networks").at(2).at("chain_id") == "bitcoin:lightning",
          "KuCoin fee requires explicit zero rate and separates conditional Bitcoin variants");
}
