#include "arb/transfer.hpp"
#include "arb/keys.hpp"
#include "arb/signing.hpp"

#include <algorithm>
#include <array>
#include <set>
#include <stdexcept>
#include <string_view>

namespace arb {
namespace {

#include "funding_bitfinex.inc"

void require(bool valid, const char *message) {
    if (!valid)
        throw std::runtime_error(message);
}

const Json &field(const Json &object, const char *key) {
    static const Json missing = nullptr;
    const auto it = object.find(key);
    return it == object.end() ? missing : *it;
}

Json text(const Json &value) {
    return value.is_string() && !value.get_ref<const string &>().empty() ? value : Json(nullptr);
}

Json minimum(const Json &value) {
    if (!value.is_string() && !value.is_number_integer())
        return nullptr;
    const string amount = scalar(value);
    // Transfer schemas publish plain positive decimals or zero. Leave changed formats unknown.
    if (amount.empty() || amount.front() == '.' || amount.back() == '.' ||
        amount.find_first_not_of("0123456789.") != string::npos ||
        std::count(amount.begin(), amount.end(), '.') > 1)
        return nullptr;
    return amount;
}

Json enum_flag(const Json &value, const Json &yes, const Json &no) {
    if (value == yes)
        return true;
    if (value == no)
        return false;
    return nullptr;
}

bool is_zero(const Json &value) {
    return value.is_string() && value.get_ref<const string &>().find_first_not_of("0.") == string::npos;
}

void fixed_fee(Json &entry, const Json &value) {
    const auto fee = minimum(value);
    if (fee.is_null())
        return;
    entry["withdrawal_fee"] = fee;
    entry["withdrawal_fee_type"] = "fixed";
}

void constraint(Json &entry, const string &key, const Json &value, bool zero_unspecified = false) {
    const auto amount = minimum(value);
    if (zero_unspecified && is_zero(amount))
        return;
    entry[key] = amount;
    if (!value.is_null() && amount.is_null())
        entry[key + "_invalid"] = true;
}

void precision(Json &entry, const Json &value) {
    const auto raw = minimum(value);
    if (raw.is_string() && raw.get_ref<const string &>().size() <= 2 &&
        raw.get_ref<const string &>().find('.') == string::npos) {
        const auto places = std::stoi(raw.get<string>());
        if (places <= 64) {
            entry["withdrawal_precision_step"] = places == 0 ? "1" : "1e-" + std::to_string(places);
            return;
        }
    }
    entry["withdrawal_precision_required"] = true;
}

const Json *matching(const Json &rows, const char *key, const string &asset, bool case_insensitive = false) {
    require(rows.is_array(), "invalid currency list");
    const Json *match = nullptr;
    const auto compared_asset = case_insensitive ? upper(asset) : asset;
    for (const auto &row : rows) {
        require(row.is_object() && field(row, key).is_string(), "invalid currency row");
        const auto &id = field(row, key).get_ref<const string &>();
        if ((case_insensitive ? upper(id) : id) == compared_asset) {
            require(!match, "duplicate currency record");
            match = &row;
        }
    }
    return match;
}

Json network(Json id, Json deposit = nullptr, Json withdrawal = nullptr) {
    return {
        {"network", std::move(id)}, {"deposit", std::move(deposit)}, {"withdrawal", std::move(withdrawal)}};
}

void asset_flags(Json &result, const Json &row, const char *dep, const char *wd, const Json &yes,
                 const Json &no) {
    result["deposit"] = enum_flag(field(row, dep), yes, no);
    result["withdrawal"] = enum_flag(field(row, wd), yes, no);
}

struct ChainFields {
    const char *key;
    const char *deposit;
    const char *withdrawal;
    Json yes;
    Json no;
    const char *withdraw_min = nullptr;
    const char *address = nullptr;
    const char *name = nullptr;
};

void chains(Json &result, const Json &list, const ChainFields &keys) {
    require(list.is_array(), "invalid transfer network list");
    std::set<string> seen;
    for (const auto &row : list) {
        const auto id = text(field(row, keys.key));
        require(!id.is_null() && seen.insert(id.get<string>()).second, "missing or duplicate network ID");
        auto entry = network(id, enum_flag(field(row, keys.deposit), keys.yes, keys.no),
                             enum_flag(field(row, keys.withdrawal), keys.yes, keys.no));
        if (keys.withdraw_min)
            entry["withdrawal_minimum"] = minimum(field(row, keys.withdraw_min));
        if (keys.address) {
            const auto &address = field(row, keys.address);
            entry["contract_address"] = text(address);
            if (!address.is_null() && !address.is_string())
                entry["contract_address_invalid"] = true;
        }
        if (keys.name)
            entry["display_name"] = text(field(row, keys.name));
        result["networks"].push_back(std::move(entry));
    }
}

#include "funding_extra_public.inc"
#include "funding_coinone.inc"

void kraken(Json &result, const Json &body, const string &asset) {
    const auto &rows = body.at("components");
    require(rows.is_array(), "invalid Kraken funding components");
    const string ticker = " (" + asset + ")";
    std::set<string> component_ids;
    for (const auto &row : rows) {
        if (field(row, "group_id") != "8nh7rvvs6mjh")
            continue;
        const auto name = row.at("name").get<string>();
        const auto pos = name.rfind(ticker);
        if (pos == string::npos || !pos)
            continue;
        const auto suffix = name.substr(pos + ticker.size());
        if (!suffix.empty() && !suffix.starts_with(" - "))
            continue;
        const auto id = text(field(row, "id"));
        require(!id.is_null() && component_ids.insert(id.get<string>()).second,
                "missing or duplicate Kraken component ID");
        auto entry = network(suffix.size() > 3 ? Json(suffix.substr(3)) : Json(nullptr));
        entry["component_status"] = text(field(row, "status"));
        entry["component_id"] = id;
        entry["component_name"] = name;
        result["networks"].push_back(std::move(entry));
    }
    if (!result["networks"].empty())
        result["status"] = "component_health";
}

void read_bitopro(Json &result, const Json &body, const string &asset) {
    const auto &list = body.at("data");
    require(list.is_array(), "invalid BitoPro currency list");
    const string prefix = asset + " (";
    std::set<string> seen;
    for (const auto &row : list) {
        const auto id = row.at("currency").get<string>();
        const bool qualified = id.starts_with(prefix) && id.ends_with(')') && id.size() > prefix.size() + 1;
        if (id != asset && !qualified)
            continue;
        require(seen.insert(id).second, "duplicate BitoPro currency route");
        const Json name =
            qualified ? Json(id.substr(prefix.size(), id.size() - prefix.size() - 1)) : Json(nullptr);
        auto entry = network(name);
        asset_flags(entry, row, "deposit", "withdraw", true, false);
        entry["currency_id"] = id;
        entry["withdrawal_minimum"] = minimum(field(row, "minWithdraw"));
        constraint(entry, "withdrawal_maximum", field(row, "maxWithdraw"));
        fixed_fee(entry, field(row, "withdrawFee"));
        result["networks"].push_back(std::move(entry));
    }
    if (!result["networks"].empty())
        result["status"] = "reported";
}

constexpr auto bithumb_fee_doc = "https://apidocs.bithumb.com/reference/입출금-수수료-조회";

void read_bithumb_fees(Json &result, const Get &get, const string &asset) {
    // The wallet API names routes by code and the fee API names them by network.
    static constexpr std::pair<std::string_view, std::string_view> network_names[] = {
        {"BTC", "Bitcoin"}, {"ETH", "Ethereum"}, {"TRX", "Tron"}, {"KAIA", "Kaia"}, {"APT", "Aptos"},
    };
    const auto network_name = [&](const Json &entry) -> std::string_view {
        const auto &code = entry.at("network").get_ref<const string &>();
        const auto alias = std::ranges::find_if(network_names, [&](const auto &name) { return name.first == code; });
        return alias != std::end(network_names) ? alias->second : std::string_view{};
    };
    auto &networks = result.at("networks");
    if (std::ranges::all_of(networks, [&](const auto &row) { return network_name(row).empty(); }))
        return;
    const string url = "https://api.bithumb.com/v2/fee/inout/" + escape(asset);
    auto &schedule = result["fee_schedule"];
    schedule = {{"source", url}, {"documentation", bithumb_fee_doc}, {"status", "request_failed"}};
    try {
        const auto response = get(url);
        schedule["status"] = "invalid_response";
        schedule["checked_at_ms"] = response.received_ms;
        if (response.http_ms)
            schedule["source_response_at_ms"] = *response.http_ms;
        const auto *currency = matching(response.body, "currency", asset);
        if (!currency) {
            schedule["status"] = "no_matching_record";
            return;
        }
        const auto &fees = currency->at("networks");
        require(fees.is_array(), "invalid Bithumb fee networks");
        std::set<string> names;
        for (const auto &fee : fees) {
            const auto name = text(field(fee, "net_name"));
            require(!name.is_null() && names.insert(name.get<string>()).second, "missing or duplicate Bithumb fee network");
        }
        bool matched = false;
        for (auto &entry : networks) {
            const auto name = network_name(entry);
            if (name.empty())
                continue;
            const auto fee = std::ranges::find_if(fees, [&](const auto &row) { return field(row, "net_name") == name; });
            if (fee == fees.end())
                continue;
            matched = true;
            entry["fee_schedule"] = {{"source", url}, {"documentation", bithumb_fee_doc},
                                     {"checked_at_ms", response.received_ms}};
            if (response.http_ms)
                entry["fee_schedule"]["source_response_at_ms"] = *response.http_ms;
            entry["deposit_fee_threshold"] = minimum(field(*fee, "deposit_minimum_quantity"));
            entry["deposit_fee_below_threshold"] = minimum(field(*fee, "deposit_fee_quantity"));
            entry["deposit_fee_source"] = bithumb_fee_doc;
            entry["withdrawal_minimum"] = minimum(field(*fee, "withdraw_minimum_quantity"));
            entry["withdrawal_fee_rate"] = minimum(field(*fee, "withdraw_rate"));
            entry["withdrawal_fee_minimum"] = minimum(field(*fee, "withdraw_fee_min"));
            entry["withdrawal_fee_maximum"] = minimum(field(*fee, "withdraw_fee_max"));
            if (field(*fee, "withdraw_rate").is_null() && field(*fee, "withdraw_fee_min").is_null() &&
                field(*fee, "withdraw_fee_max").is_null())
                fixed_fee(entry, field(*fee, "withdraw_fee_quantity"));
            else
                entry["withdrawal_fee_type"] = "rate_or_unverified";
        }
        schedule["status"] = matched ? "reported" : "no_matching_network";
    } catch (const std::runtime_error &error) {
        schedule["error"] = error.what();
    } catch (const Json::exception &error) {
        schedule["error"] = error.what();
    }
}

string endpoint(const string &venue, const string &asset) {
    const auto id = escape(asset);
    if (venue == "bitstamp")
        return "https://www.bitstamp.net/api/v2/currencies/";
    if (venue == "kraken")
        return "https://status.kraken.com/api/v2/components.json";
    if (venue == "htx")
        return "https://api.huobi.pro/v2/reference/currencies?currency=" + escape(lower(asset));
    if (venue == "gate")
        return "https://api.gateio.ws/api/v4/spot/currencies/" + id;
    if (venue == "kucoin")
        return "https://api.kucoin.com/api/v3/currencies/" + id;
    if (venue == "bitget")
        return "https://api.bitget.com/api/v2/spot/public/coins?coin=" + id;
    if (venue == "coinex")
        return "https://api.coinex.com/v2/assets/deposit-withdraw-config?ccy=" + id;
    if (venue == "bithumb")
        return "https://api.bithumb.com/public/assetsstatus/multichain/" + id;
    if (venue == "coinone")
        return "https://api.coinone.co.kr/public/v2/currencies/" + id;
    if (venue == "digitalx")
        return "https://api.digitalx.miraeasset.com/v2/currencies";
    if (venue == "bitvavo")
        return "https://api.bitvavo.com/v2/assets?symbol=" + id;
    if (venue == "bitfinex")
        return bitfinex_url();
    if (venue == "bitopro")
        return "https://api.bitopro.com/v3/provisioning/currencies";
    if (venue == "max")
        return "https://max-api.maicoin.com/api/v3/currencies";
    if (venue == "poloniex")
        return "https://api.poloniex.com/v2/currencies/" + id;
    if (venue == "whitebit")
        return "https://whitebit.com/api/v4/public/assets";
    if (venue == "coinbase")
        return "https://api.exchange.coinbase.com/currencies";
    if (venue == "bybit")
        return "https://api.bybit.com/v5/asset/coin-info";
    if (venue == "okx")
        return "https://www.okx.com/api/v5/asset/currencies";
    if (venue == "mexc")
        return "https://api.mexc.com/api/v3/capital/config/getall";
    if (venue == "upbit")
        return "https://api.upbit.com/v1/status/wallet";
    if (venue == "cryptocom")
        return "https://api.crypto.com/exchange/v1/private/get-currency-networks";
    if (venue == "phemex")
        return "https://api.phemex.com/exchange/public/cfg/chain-settings";
    if (venue == "binance")
        return "https://www.binance.com/bapi/capital/v1/public/capital/getNetworkCoinAll";
    return extra_public_funding_url(venue, asset);
}

const std::map<string, string> &public_docs() {
    static const std::map<string, string> docs = {
        {"bitstamp", "https://www.bitstamp.net/api/#tag/Currencies"},
        {"kraken", "https://status.kraken.com/api"},
        {"htx", "https://huobiapi.github.io/docs/spot/v1/en/#apiv2-currency-amp-chains"},
        {"gate", "https://www.gate.com/docs/developers/apiv4/en/spot/"},
        {"kucoin", "https://www.kucoin.com/docs-new/rest/spot-trading/market-data/get-currency"},
        {"bitget", "https://www.bitget.com/legacy-docs/classic/spot/market/Get-Coin-List"},
        {"coinex", "https://docs.coinex.com/api/v2/assets/deposit-withdrawal/http/get-deposit-withdrawal-config"},
        {"bithumb", "https://apidocs.bithumb.com/v1.2.0/reference/입출금-지원-현황"},
        {"coinone", "https://docs.coinone.co.kr/reference/currency"},
        {"digitalx", "https://docs.digitalx.miraeasset.com/llms/en/rest_api/other.md.html"},
        {"bitvavo", "https://docs.bitvavo.com/docs/rest-api/get-asset-data/"},
        {"bitfinex", "https://docs.bitfinex.com/reference/rest-public-conf"},
        {"bitopro", "https://github.com/bitoex/bitopro-official-api-docs/blob/master/api/v3/public/get_currency_info.md"},
        {"max", "https://github.com/maicoin/max-exchange-api-node/blob/master/src/rest/types.ts"},
        {"poloniex", "https://api-docs.poloniex.com/spot/api/public/reference-data#currencyv2-information"},
        {"whitebit", "https://docs.whitebit.com/api-reference/market-data/asset-status-list"},
    };
    return docs;
}

const std::map<string, string> &private_docs() {
    static const std::map<string, string> docs = {
        {"binance", "https://developers.binance.com/docs/wallet/capital/all-coins-info"},
        {"bingx", "https://raw.githubusercontent.com/BingX-API/api-ai-skills/main/skills/spot-wallet/api-reference.md"},
        {"bybit", "https://bybit-exchange.github.io/docs/v5/asset/coin-info"},
        {"cryptocom", "https://exchange-developer.crypto.com/exchange/v1/docs/api/rest/private-get-currency-networks"},
        {"mexc", "https://www.mexc.com/api-docs/spot-v3/wallet-endpoints"},
        {"okx", "https://www.okx.com/docs-v5/en/#funding-account-rest-api-get-currencies"},
        {"phemex", "https://phemex-docs.github.io/#deposit-and-withdraw-rest-api"},
        {"upbit", "https://docs.upbit.com/kr/reference/get-service-status"},
    };
    return docs;
}

void whitebit(Json &result, const Json &body, const string &asset) {
    require(body.is_object() && !body.contains("success") && !body.contains("message"),
            "WhiteBIT assets request failed");
    const auto asset_row = body.find(asset);
    if (asset_row == body.end())
        return;
    const auto &row = *asset_row;
    asset_flags(result, row, "can_deposit", "can_withdraw", true, false);
    result["status"] = "reported";
    if (!field(row, "confirmations").is_object())
        return; // The catalog distinguishes crypto, fiat, and fiat payment methods by shape.
    const auto &lists = row.at("networks");
    const auto &limits = field(row, "limits");
    std::map<string, Json> routes;
    for (const auto &[list_key, direction, limit_key] :
         {std::array{"deposits", "deposit", "deposit"}, std::array{"withdraws", "withdrawal", "withdraw"}}) {
        const auto &list = lists.at(list_key);
        require(list.is_array(), "invalid WhiteBIT directional network list");
        std::set<string> seen;
        for (const auto &id : list) {
            require(!text(id).is_null() && seen.insert(id.get<string>()).second,
                    "missing or duplicate WhiteBIT network ID");
            const auto raw = id.get<string>();
            auto &entry = routes.try_emplace(raw, network(id)).first->second;
            // A missing row in a support list is left unknown. An explicit asset restriction wins.
            if (result[direction] == true)
                entry[direction] = true;
            const auto &bounds = field(field(limits, limit_key), raw.c_str());
            entry[string(direction) + "_minimum"] = minimum(field(bounds, "min"));
            constraint(entry, string(direction) + "_maximum", field(bounds, "max"), true);
        }
    }
    for (auto &[id, entry] : routes)
        result["networks"].push_back(std::move(entry));
}

void read_flags(Json &result, const string &venue, const string &asset, const Json &body) {
    const Json *row = nullptr;
    if (venue == "bitstamp") {
        row = matching(body, "currency", asset);
        if (!row)
            return;
        asset_flags(result, *row, "deposit", "withdrawal", "Enabled", "Disabled");
        if (row->contains("networks")) {
            chains(result, row->at("networks"),
                   {"network", "deposit", "withdrawal", "Enabled", "Disabled", "withdrawal_minimum_amount"});
            for (std::size_t i = 0; i < result["networks"].size(); ++i) {
                auto &entry = result["networks"][i];
                const auto &chain = row->at("networks")[i];
                entry["withdrawal_fee_access"] = "private";
                precision(entry, field(chain, "withdrawal_decimals"));
            }
        }
    } else if (venue == "htx") {
        require(field(body, "code") == 200, "HTX currency request failed");
        row = matching(body.at("data"), "currency", lower(asset));
        if (!row)
            return;
        chains(result, row->at("chains"),
               {"chain", "depositStatus", "withdrawStatus", "allowed", "prohibited", "minWithdrawAmt",
                nullptr, "displayName"});
        for (std::size_t i = 0; i < result["networks"].size(); ++i) {
            auto &entry = result["networks"][i];
            const auto &chain = row->at("chains")[i];
            entry["base_chain"] = text(field(chain, "baseChain"));
            entry["base_chain_protocol"] = text(field(chain, "baseChainProtocol"));
            entry["deposit_minimum"] = minimum(field(chain, "minDepositAmt"));
            constraint(entry, "withdrawal_maximum", field(chain, "maxWithdrawAmt"));
            entry["withdrawal_fee_type"] = text(field(chain, "withdrawFeeType"));
            entry["withdrawal_fee_rate"] = minimum(field(chain, "transactFeeRateWithdraw"));
            entry["withdrawal_fee_minimum"] = minimum(field(chain, "minTransactFeeWithdraw"));
            entry["withdrawal_fee_maximum"] = minimum(field(chain, "maxTransactFeeWithdraw"));
            if (entry["withdrawal_fee_type"] == "fixed" && field(chain, "isDynamic") == false)
                fixed_fee(entry, field(chain, "transactFeeWithdraw"));
            else if (entry["withdrawal_fee_type"] == "fixed")
                entry["withdrawal_fee_type"] = "dynamic_or_unverified";
            precision(entry, field(chain, "withdrawPrecision"));
        }
    } else if (venue == "gate") {
        require(field(body, "currency") == asset, "Gate currency mismatch");
        chains(result, body.at("chains"),
               {"name", "deposit_disabled", "withdraw_disabled", false, true, nullptr, "addr"});
        for (std::size_t i = 0; i < result["networks"].size(); ++i) {
            result["networks"][i]["withdrawal_delayed"] =
                enum_flag(field(body["chains"][i], "withdraw_delayed"), true, false);
            result["networks"][i]["withdrawal_fee_access"] = "private";
        }
    } else if (venue == "kucoin") {
        require(field(body, "code") == "200000", "KuCoin currency request failed");
        row = &body.at("data");
        require(field(*row, "currency") == asset, "KuCoin currency mismatch");
        chains(result, row->at("chains"),
               {"chainId", "isDepositEnabled", "isWithdrawEnabled", true, false, "withdrawalMinSize",
                "contractAddress", "chainName"});
        for (std::size_t i = 0; i < result["networks"].size(); ++i) {
            auto &entry = result["networks"][i];
            const auto &chain = row->at("chains")[i];
            entry["deposit_minimum"] = minimum(field(chain, "depositMinSize"));
            constraint(entry, "withdrawal_maximum", field(chain, "maxWithdraw"));
            constraint(entry, "deposit_maximum", field(chain, "maxDeposit"));
            entry["memo_required"] = enum_flag(field(chain, "needTag"), true, false);
            entry["withdrawal_fee_rate"] = minimum(field(chain, "withdrawFeeRate"));
            entry["withdrawal_fee_minimum"] = minimum(field(chain, "withdrawalMinFee"));
            if (is_zero(entry["withdrawal_fee_rate"]))
                fixed_fee(entry, field(chain, "withdrawalMinFee"));
            else
                entry["withdrawal_fee_type"] = "rate_or_unverified";
            precision(entry, field(chain, "withdrawPrecision"));
        }
    } else if (venue == "bitget") {
        require(field(body, "code") == "00000", "Bitget currency request failed");
        row = matching(body.at("data"), "coin", asset);
        if (!row)
            return;
        chains(result, row->at("chains"),
               {"chain", "rechargeable", "withdrawable", "true", "false", "minWithdrawAmount",
                "contractAddress"});
        for (std::size_t i = 0; i < result["networks"].size(); ++i) {
            auto &entry = result["networks"][i];
            const auto &chain = row->at("chains")[i];
            entry["deposit_minimum"] = minimum(field(chain, "minDepositAmount"));
            entry["deposit_fee"] = "0";
            entry["deposit_fee_source"] = "https://www.bitget.com/support/articles/12560603811798";
            entry["memo_required"] = enum_flag(field(chain, "needTag"), "true", "false");
            entry["withdrawal_fee_extra_rate"] = minimum(field(chain, "extraWithdrawFee"));
            constraint(entry, "withdrawal_step", field(chain, "withdrawStep"));
            if (entry["withdrawal_step"].is_null())
                entry["withdrawal_step_invalid"] = true;
            precision(entry, field(chain, "withdrawMinScale"));
            if (is_zero(entry["withdrawal_fee_extra_rate"]))
                fixed_fee(entry, field(chain, "withdrawFee"));
            else
                entry["withdrawal_fee_type"] = "rate_or_unverified";
        }
    } else if (venue == "binance") {
        require(field(body, "code") == "000000", "Binance currency request failed");
        const auto &rows = body.at("data");
        require(rows.is_array(), "invalid Binance coin list");
        row = matching(rows, "coin", asset);
        if (!row)
            return;
        result["status"] = "reported";
        result["deposit"] = field(*row, "depositAllEnable");
        result["withdrawal"] = field(*row, "withdrawAllEnable");
        for (const auto &network : field(*row, "networkList")) {
            Json entry{{"network", text(field(network, "network"))},
                       {"deposit", field(network, "depositEnable")},
                       {"withdrawal", field(network, "withdrawEnable")}};
            const auto &address = field(network, "contractAddress");
            if (address.is_string() && !address.get_ref<const string &>().empty())
                entry["contract_address"] = address;
            fixed_fee(entry, field(network, "withdrawFee"));
            entry["withdrawal_minimum"] = minimum(field(network, "minWithdrawAmount"));
            result["networks"].push_back(std::move(entry));
        }
    } else if (venue == "bybit") {
        require(field(body, "retCode") == 0, "Bybit currency request failed");
        const auto &rows = body.at("result").at("rows");
        require(rows.is_array(), "invalid Bybit currency list");
        row = matching(rows, "coin", asset);
        if (!row)
            return;
        result["status"] = "reported";
        for (const auto &network : field(*row, "chains")) {
            Json entry{{"network", text(field(network, "chain"))},
                       {"deposit", enum_flag(field(network, "chainDeposit"), "1", "0")},
                       {"withdrawal", enum_flag(field(network, "chainWithdraw"), "1", "0")}};
            const auto &address = field(network, "contractAddress");
            if (address.is_string() && !address.get_ref<const string &>().empty())
                entry["contract_address"] = address;
            fixed_fee(entry, field(network, "withdrawFee"));
            result["networks"].push_back(std::move(entry));
        }
    } else if (venue == "okx") {
        require(field(body, "code") == "0", "OKX currency request failed");
        const auto &rows = body.at("data");
        require(rows.is_array(), "invalid OKX currency list");
        result["status"] = "reported";
        for (const auto &network : rows) {
            if (field(network, "ccy") != asset)
                continue;
            Json entry{{"network", text(field(network, "chain"))},
                       {"deposit", field(network, "canDep")},
                       {"withdrawal", field(network, "canWd")},
                       {"memo_required", field(network, "needTag")}};
            const auto &address = field(network, "contractAddr");
            if (address.is_string() && !address.get_ref<const string &>().empty())
                entry["contract_address"] = address;
            fixed_fee(entry, field(network, "wdFee"));
            entry["withdrawal_minimum"] = minimum(field(network, "minWd"));
            result["networks"].push_back(std::move(entry));
        }
    } else if (venue == "mexc") {
        require(field(body, "code") == 0, "MEXC currency request failed");
        row = matching(body.at("data"), "coin", asset);
        if (!row)
            return;
        result["status"] = "reported";
        for (const auto &network : field(*row, "networkList")) {
            Json entry{{"network", text(field(network, "network"))},
                       {"deposit", field(network, "depositEnable")},
                       {"withdrawal", field(network, "withdrawEnable")}};
            const auto &address = field(network, "contractAddress");
            if (address.is_string() && !address.get_ref<const string &>().empty())
                entry["contract_address"] = address;
            fixed_fee(entry, field(network, "withdrawFee"));
            entry["withdrawal_minimum"] = minimum(field(network, "withdrawMin"));
            result["networks"].push_back(std::move(entry));
        }
    } else if (venue == "phemex") {
        require(field(body, "code") == 0, "Phemex chain request failed");
        const auto &data = field(body, "data");
        const auto chains = data.find(asset);
        if (chains == data.end())
            return;
        require(chains->is_array(), "invalid Phemex chain list");
        result["status"] = "reported";
        for (const auto &chain : *chains) {
            const auto closed = field(chain, "permanentlyClosed");
            const bool blocked = closed.is_number() && closed.get<int>() != 0;
            const auto active = field(chain, "inUse") != false;
            Json entry{{"network", text(field(chain, "displayNetwork"))},
                       {"deposit", blocked ? Json(false) : Json(nullptr)},
                       {"withdrawal", blocked ? Json(false) : Json(nullptr)},
                       {"component_status", blocked ? Json("permanently_closed")
                                                     : active ? Json("listed") : Json("not_in_use")}};
            if (entry["network"].is_null())
                entry["network"] = text(field(chain, "chainName"));
            result["networks"].push_back(std::move(entry));
        }
    } else if (venue == "cryptocom") {
        require(field(body, "code") == 0, "Crypto.com currency request failed");
        const auto &map = field(body, "result").at("currency_map");
        const auto found = map.find(asset);
        if (found == map.end())
            return;
        result["status"] = "reported";
        for (const auto &network : field(*found, "network_list")) {
            Json entry{{"network", text(field(network, "network_id"))},
                       {"deposit", field(network, "deposit_enabled")},
                       {"withdrawal", field(network, "withdraw_enabled")},
                       {"confirmations", field(network, "confirmation_required")}};
            fixed_fee(entry, field(network, "withdrawal_fee"));
            entry["withdrawal_minimum"] = minimum(field(network, "min_withdrawal_amount"));
            result["networks"].push_back(std::move(entry));
        }
    } else if (venue == "upbit") {
        require(body.is_array(), "invalid Upbit wallet status list");
        row = matching(body, "currency", asset);
        if (!row)
            return;
        result["status"] = "reported";
        result["component_status"] = text(field(*row, "wallet_state"));
        result["blockchain_status"] = text(field(*row, "block_state"));
    } else if (venue == "coinbase") {
        require(body.is_array(), "invalid Coinbase currency list");
        row = matching(body, "id", asset);
        if (!row)
            return;
        result["status"] = "reported";
        const auto &networks = field(*row, "supported_networks");
        require(networks.is_array(), "invalid Coinbase network list");
        for (const auto &network : networks) {
            result["networks"].push_back(
                {{"network", text(field(network, "name"))},
                 {"network_id", text(field(network, "id"))},
                 {"component_status", text(field(network, "status"))},
                 {"deposit", nullptr},
                 {"withdrawal", nullptr},
                 {"withdrawal_minimum", minimum(field(network, "min_withdrawal_amount"))},
                 {"withdrawal_maximum", minimum(field(network, "max_withdrawal_amount"))}});
            const auto &address = field(network, "contract_address");
            if (address.is_string() && !address.get_ref<const string &>().empty())
                result["networks"].back()["contract_address"] = address;
        }
    } else if (venue == "coinex") {
        require(field(body, "code") == 0, "CoinEx currency request failed");
        row = &body.at("data").at("asset");
        require(field(*row, "ccy") == asset, "CoinEx currency mismatch");
        asset_flags(result, *row, "deposit_enabled", "withdraw_enabled", true, false);
        chains(result, body.at("data").at("chains"),
               {"chain", "deposit_enabled", "withdraw_enabled", true, false, "min_withdraw_amount"});
        for (std::size_t i = 0; i < result["networks"].size(); ++i) {
            auto &entry = result["networks"][i];
            const auto &chain = body.at("data").at("chains")[i];
            entry["deposit_minimum"] = minimum(field(chain, "min_deposit_amount"));
            entry["withdrawal_fee_extra_rate"] = minimum(field(chain, "deflation_rate"));
            if (is_zero(entry["withdrawal_fee_extra_rate"]))
                fixed_fee(entry, field(chain, "withdrawal_fee"));
            else
                entry["withdrawal_fee_type"] = "rate_or_unverified";
            precision(entry, field(chain, "withdrawal_precision"));
        }
    } else if (venue == "bithumb") {
        require(field(body, "status") == "0000", "Bithumb currency request failed");
        const auto &list = body.at("data");
        require(list.is_array(), "invalid Bithumb network list");
        if (list.empty())
            return;
        for (const auto &chain : list)
            require(field(chain, "currency") == asset, "Bithumb currency mismatch");
        chains(result, list, {"net_type", "deposit_status", "withdrawal_status", 1, 0});
    } else if (venue == "digitalx") {
        require(field(body, "success") == true, "Digital X currency request failed");
        row = matching(body.at("data"), "name", lower(asset));
        if (!row)
            return;
        // Top-level crypto status fields describe the default network and are deprecated.
        if (field(*row, "networkList").is_null()) {
            result["status"] = "reported";
            return;
        }
        chains(result, row->at("networkList"),
               {"name", "depositStatus", "withdrawalStatus", "launched", "stopped", "withdrawalMinAmount",
                "contractAddress", "fullName"});
        for (std::size_t i = 0; i < result["networks"].size(); ++i) {
            auto &entry = result["networks"][i];
            const auto &chain = row->at("networkList")[i];
            fixed_fee(entry, field(chain, "withdrawalTxFee"));
            entry["memo_required"] = enum_flag(field(chain, "hasSecondaryAddr"), true, false);
            precision(entry, field(chain, "withdrawalPrecision"));
            if (!field(*row, "withdrawalMaxAmountPerRequest").is_null())
                constraint(entry, "withdrawal_maximum", field(*row, "withdrawalMaxAmountPerRequest"));
            const auto &id = entry.at("network");
            if ((asset == "BTC" && id == "BTC") || (asset == "USDT" && (id == "ETH" || id == "TRX"))) {
                entry["deposit_fee"] = "0";
                entry["deposit_fee_source"] = "https://digitalx.miraeasset.com/faq/list/?article=5SrSC3yggkWhcSL0O1KSz4&category=3zucid8CZBwHlajexgn6KX";
            }
        }
    } else if (venue == "poloniex") {
        require(field(body, "coin") == asset, "Poloniex currency mismatch");
        // Two variants on the same underlying chain may have different contract addresses.
        const auto &list = body.at("networkList");
        chains(result, list,
               {"coin", "depositEnable", "withdrawalEnable", true, false, "withdrawMin", "contractAddress",
                "name"});
        for (std::size_t i = 0; i < list.size(); ++i) {
            auto &entry = result["networks"][i];
            entry["blockchain"] = text(field(list[i], "blockchain"));
            fixed_fee(entry, field(list[i], "withdrawFee"));
            entry["memo_required"] = enum_flag(field(list[i], "currencyType"), "address-payment-id", "address");
            auto &limit = entry["withdrawal_minimum"];
            if (is_zero(limit))
                limit = nullptr; // This endpoint uses non-positive values for an unspecified minimum.
        }
    } else if (venue == "max") {
        row = matching(body, "currency", lower(asset));
        if (!row)
            return;
        chains(result, row->at("networks"),
               {"id", "deposit_enabled", "withdrawal_enabled", true, false, "min_withdrawal_amount",
                "token_contract_address", "network_protocol"});
    } else if (venue == "bitvavo") {
        require(field(body, "symbol") == asset, "Bitvavo currency mismatch");
        const auto status = [](const Json &value) -> Json {
            if (value == "OK")
                return true;
            if (value == "DELISTED" || value == "MAINTENANCE")
                return false;
            return nullptr;
        };
        result["deposit"] = status(field(body, "depositStatus"));
        result["withdrawal"] = status(field(body, "withdrawalStatus"));
        result["withdrawal_minimum"] = minimum(field(body, "withdrawalMinAmount"));
        require(body.at("networks").is_array(), "invalid Bitvavo network list");
        std::set<string> seen;
        for (const auto &id : body.at("networks")) {
            require(!text(id).is_null() && seen.insert(id.get<string>()).second,
                    "missing or duplicate Bitvavo network");
            result["networks"].push_back(network(id));
        }
    }
    result["status"] = "reported";
}

} // namespace

Json funding(const Get &get, const string &venue, const string &asset) {
    Json result = {{"status", "unsupported"},  {"asset", asset}, {"venue", venue}, {"deposit", nullptr},
                   {"withdrawal", nullptr},    {"networks", Json::array()},
                   {"checked_at_ms", nullptr}, {"source_response_at_ms", nullptr},
                   {"source", nullptr},       {"documentation", nullptr}};
    const string url = endpoint(venue, asset);
    if (url.empty()) {
        const auto doc = private_docs().find(venue);
        if (doc != private_docs().end()) {
            result["status"] = "private";
            result["documentation"] = doc->second;
        }
        return result;
    }
    Response response;
    if (venue == "bybit" || venue == "okx" || venue == "mexc" || venue == "upbit" ||
        venue == "cryptocom") {
        const auto keys = load_api_keys();
        const auto found = keys.find(venue);
        if (found == keys.end()) {
            result["status"] = "private";
            const auto doc = private_docs().find(venue);
            if (doc != private_docs().end())
                result["documentation"] = doc->second;
            return result;
        }
        if (!get.headers)
            throw std::runtime_error("transport cannot send signed headers");
        if (venue == "bybit") {
            response = get.headers(url, bybit_headers(found->second, "", now_ms()));
        } else if (venue == "okx") {
            response = get.headers(url, okx_headers(found->second, now_ms(), "/api/v5/asset/currencies"));
        } else if (venue == "mexc") {
            response = get.headers(url + "?" + mexc_signed_query(found->second, "", now_ms()),
                                   mexc_headers(found->second));
        } else if (venue == "upbit") {
            response = get.headers(url, upbit_headers(found->second, uuid()));
        } else {
            if (!get.post)
                throw std::runtime_error("transport cannot send a signed request body");
            response = get.post(url, cryptocom_request(found->second, "private/get-currency-networks", 1,
                                                       Json::object(), now_ms()));
        }
    } else {
        response = get(url);
    }
    result["source"] = url;
    const auto doc = public_docs().find(venue);
    result["documentation"] = doc == public_docs().end() ? extra_public_funding_docs(venue) : doc->second;
    result["checked_at_ms"] = response.received_ms;
    if (response.http_ms)
        result["source_response_at_ms"] = *response.http_ms;
    result["status"] = "no_matching_record";
    if (venue == "bitfinex")
        read_bitfinex(result, response.body, asset);
    else if (venue == "bitopro")
        read_bitopro(result, response.body, asset);
    else if (venue == "coinone")
        read_coinone_currency(result, response.body, asset);
    else if (venue == "kraken")
        kraken(result, response.body, asset);
    else if (venue == "whitebit")
        whitebit(result, response.body, asset);
    else if (!read_extra_public_funding(result, venue, asset, response.body))
        read_flags(result, venue, asset, response.body);
    if (venue == "bithumb" && !result["networks"].empty())
        read_bithumb_fees(result, get, asset);
    annotate_transfer_networks(result, venue, asset);
    return result;
}
} // namespace arb
