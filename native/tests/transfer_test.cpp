#include "arb/transfer.hpp"

namespace {
using namespace arb;

void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

Json route(const char *chain, const char *identity) {
    return {{"network", chain}, {"chain_id", chain}, {"asset_identity", identity},
            {"withdrawal", true}, {"deposit", true}, {"withdrawal_fee", "0.002"},
            {"withdrawal_fee_type", "fixed"}, {"deposit_fee", "0.001"},
            {"withdrawal_minimum", "0.003"}, {"deposit_minimum", "0.007"}};
}

Json observation(const Json &row) {
    return {{"status", "reported"}, {"source", "https://example.org/source"},
            {"checked_at_ms", 100000}, {"source_response_at_ms", 99800}, {"networks", Json::array({row})}};
}

Json assess(const Json &withdrawal, const Json &deposit, const char *amount = "0.010",
            TransferAmount basis = TransferAmount::debit) {
    return transfer_proof("BTC", "source", "destination", withdrawal, deposit, parse_decimal(amount),
                          100500, 2000, basis);
}
} // namespace

void test_transfer() {
    const auto btc = route("bitcoin", "bitcoin/native:BTC");
    const auto source = observation(btc), dest = observation(btc);
    const auto confirmed = assess(source, dest);
    check(confirmed.at("status") == "confirmed" && confirmed.at("directional_evidence") == "confirmed" &&
              confirmed.at("selected").at("debited_amount") == "0.01" &&
              confirmed.at("selected").at("delivered_amount") == "0.007" &&
              confirmed.at("account_eligibility") == "unverified",
          "fixed fee accounting debits before withdrawal and credits after deposit fee");
    const auto deliver = assess(source, dest, "0.01", TransferAmount::delivery);
    check(deliver.at("selected").at("debited_amount") == "0.013" &&
              deliver.at("selected").at("delivered_amount") == "0.01",
          "gross up exact target delivery for both fees");
    check(assess(source, dest, "0.009").at("status") == "amount_below_minimum", "minimum after withdrawal fee");
    auto deposit_floor = dest;
    deposit_floor["networks"][0]["deposit_minimum"] = "0.008";
    check(assess(source, deposit_floor).at("status") == "amount_below_minimum", "minimum uses credit after fees");

    auto threshold = dest;
    threshold["networks"][0].erase("deposit_minimum");
    threshold["networks"][0].erase("deposit_fee");
    threshold["networks"][0]["deposit_fee_threshold"] = "0.008";
    threshold["networks"][0]["deposit_fee_below_threshold"] = "0.003";
    threshold["networks"][0]["fee_schedule"] = {{"checked_at_ms", 100100}, {"source_response_at_ms", 100000}};
    const auto no_charge = assess(source, threshold);
    check(no_charge.at("status") == "confirmed" && no_charge.at("selected").at("deposit_fee") == "0" &&
              no_charge.at("selected").at("delivered_amount") == "0.008" &&
              no_charge.at("selected").at("deposit_minimum").is_null(),
          "a fee-free threshold prices at its boundary without reporting a hard minimum");
    const auto below_threshold = assess(source, threshold, "0.009");
    check(below_threshold.at("status") == "unknown" && below_threshold.at("directional_evidence") == "confirmed" &&
              below_threshold.at("reasons").at(0) == "deposit_below_fee_threshold",
          "a below-threshold deposit is left unpriced");
    check(assess(source, threshold, "0.008", TransferAmount::delivery).at("selected").at("debited_amount") == "0.01",
          "fee-free deposits allow exact target delivery at the threshold");
    threshold["networks"][0]["fee_schedule"]["source_response_at_ms"] = 98000;
    const auto stale_schedule = assess(source, threshold);
    check(stale_schedule.at("status") == "unknown" && stale_schedule.at("directional_evidence") == "confirmed" &&
              stale_schedule.at("reasons").at(0) == "fee_schedule_stale_or_future",
          "fresh network status cannot qualify an older fee schedule");

    auto bithumb_token = observation(Json{{"network", "ETH"}, {"deposit", true}});
    annotate_transfer_networks(bithumb_token, "bithumb", "USDT");
    check(bithumb_token["networks"][0]["asset_identity"] == "eip155:1/token:0xdac17f958d2ee523a2206206994597c13d831ec7" &&
              bithumb_token["networks"][0]["identity_issuer_source"] == "https://tether.to/en/supported-protocols/",
          "the Bithumb USDT identity uses the reviewed issuer's contract on the exact network");
    bithumb_token["networks"][0]["contract_address"] = "0x1111111111111111111111111111111111111111";
    annotate_transfer_networks(bithumb_token, "bithumb", "USDT");
    check(bithumb_token["networks"][0]["asset_identity"].is_null() &&
              bithumb_token["networks"][0]["identity_basis"] == "reviewed_token_contract_conflict",
          "conflicting contract evidence invalidates the reviewed identity");

    auto suspended = dest;
    suspended["networks"][0]["deposit"] = false;
    check(assess(source, suspended).at("status") == "suspended" &&
              assess(suspended, source).at("status") == "confirmed", "directions stay independent");
    suspended["networks"][0]["deposit"] = nullptr;
    suspended["deposit"] = true;
    check(assess(source, suspended).at("status") == "unknown", "asset flag cannot fill a chain flag");

    auto stale = source;
    stale["source_response_at_ms"] = 97000;
    check(assess(stale, dest).at("status") == "stale", "cached source cannot look new after receipt");
    stale["source_response_at_ms"] = 101000;
    check(assess(stale, dest).at("status") == "stale", "future clock cannot qualify");
    stale["source_response_at_ms"] = nullptr;
    stale["checked_at_ms"] = nullptr;
    check(assess(stale, dest).at("status") == "unknown", "missing receipt time is unknown");
    check(assess(Json{{"status", "private"}}, dest).at("status") == "private", "private source");
    check(assess(Json{{"status", "component_health"}}, dest).at("status") == "unknown", "service health");

    const auto mismatch = observation(route("bitcoin", "bitcoin/native:OTHER"));
    check(assess(source, mismatch).at("status") == "identity_mismatch", "matching chain is insufficient");
    auto raw_dst = observation(route("other-chain", "other-chain/native:BTC"));
    raw_dst["networks"][0]["network"] = "bitcoin";
    check(assess(source, raw_dst).at("status") == "cross_chain_required", "canonical chain wins over raw label");
    raw_dst["networks"][0]["chain_id"] = nullptr;
    check(assess(source, raw_dst).at("status") == "unknown", "same raw name is not evidence of a common chain");

    auto no_fee = dest;
    no_fee["networks"][0]["deposit_fee"] = nullptr;
    const auto unverifiable_fee = assess(source, no_fee);
    check(unverifiable_fee.at("status") == "unknown" && unverifiable_fee.at("selected").is_null() &&
              unverifiable_fee.at("directional_evidence") == "confirmed", "enabled route with unknown fees");
    auto fee_opts = source;
    fee_opts["networks"][0]["withdrawal_fee_type"] = "ratio";
    check(assess(fee_opts, dest).at("status") == "unknown", "ratio treated as unpriced");
    fee_opts = source;
    fee_opts["networks"][0]["withdrawal_maximum"] = "0.009";
    check(assess(fee_opts, dest).at("status") == "amount_above_maximum", "conservative maximum uses wallet debit");
    fee_opts = source;
    fee_opts["networks"][0]["withdrawal_precision_step"] = "0.01";
    check(assess(fee_opts, dest).at("status") == "invalid_amount_increment", "respect withdrawal precision");

    auto cheaper = btc;
    cheaper["withdrawal_fee"] = "0.0001";
    cheaper["network"] = "cheaper";
    auto multiple = source;
    multiple["networks"].push_back(cheaper);
    check(assess(multiple, dest).at("selected").at("withdrawal_network") == "cheaper", "lowest known fees");
    const auto fiat = transfer_proof("USD", "source", "dest", source, dest, parse_decimal("200"),
                                     100500, 2000);
    check(fiat.at("status") == "no_public_onchain_route", "fiat quote is not a network rail");

    auto usdt_a = observation(Json{{"network", "ETH"}, {"contract_address", "0x0000000000000000000000000000000000000AbC"}});
    auto usdt_b = observation(Json{{"network", "ERC20"}, {"contract_address", "0x0000000000000000000000000000000000000abc"}});
    annotate_transfer_networks(usdt_a, "gate", "USDT");
    annotate_transfer_networks(usdt_b, "bitget", "USDT");
    check(usdt_a["networks"][0]["chain_id"] == "eip155:1" &&
              usdt_a["networks"][0]["asset_identity"] == usdt_b["networks"][0]["asset_identity"],
          "reviewed labels share a chain and hexadecimal contract identity");
    annotate_transfer_networks(usdt_a, "unknown_venue", "USDT");
    check(usdt_a["networks"][0]["chain_id"].is_null() && usdt_a["networks"][0]["asset_identity"].is_null(),
          "unknown venue label does not map even with contract text");
    auto wrapped = observation(Json{{"network", "BSC"}, {"contract_address", "0xbroken"}});
    annotate_transfer_networks(wrapped, "gate", "BTC");
    check(wrapped["networks"][0]["chain_id"] == "eip155:56" && wrapped["networks"][0]["asset_identity"].is_null(),
          "invalid contract never falls back to native BTC");

    auto ritual_gate = observation(Json{{"network", "RITUAL"}, {"withdrawal", true}});
    auto ritual_bithumb = observation(Json{{"network", "RITUAL"}, {"deposit", true}});
    auto ritual_kucoin = observation(Json{{"network", "ritual"}, {"display_name", "Ritual Chain"}, {"deposit", true}});
    annotate_transfer_networks(ritual_gate, "gate", "RITUAL");
    annotate_transfer_networks(ritual_bithumb, "bithumb", "RITUAL");
    annotate_transfer_networks(ritual_kucoin, "kucoin", "RITUAL");
    for (const auto &[venue, peer] : {std::pair{"bithumb", ritual_bithumb}, std::pair{"kucoin", ritual_kucoin}}) {
        const auto proof = transfer_proof("RITUAL", "gate", venue, ritual_gate, peer, parse_decimal("10000"),
                                          100500, 2000);
        const auto &row = proof.at("candidates").at(0);
        check(proof.at("directional_evidence") == "confirmed" && proof.at("status") == "unknown" &&
                  row.at("chain_id") == "eip155:784" && row.at("deposit_asset_identity") == "eip155:784/native:RITUAL" &&
                  row.at("withdrawal_identity_source").is_string() && row.at("deposit_identity_source").is_string(),
              "native Ritual proof requires exact reviewed venue network IDs and keeps costs unknown");
    }

    constexpr auto bridged_address = "0x0000000000000000000000000000000000000DeF";
    auto ritual_bsc = observation(Json{{"network", "BSC"}, {"contract_address", bridged_address}});
    auto ritual_base = observation(Json{{"network", "BASEEVM"}, {"contract_address", bridged_address}});
    annotate_transfer_networks(ritual_bsc, "gate", "RITUAL");
    annotate_transfer_networks(ritual_base, "gate", "RITUAL");
    check(ritual_bsc["networks"][0]["asset_identity"] == "eip155:56/token:0x0000000000000000000000000000000000000def" &&
              ritual_base["networks"][0]["asset_identity"] == "eip155:8453/token:0x0000000000000000000000000000000000000def",
          "bridged Ritual representations with identical contract text still have distinct chain identities");
    ritual_gate["networks"][0]["contract_address"] = bridged_address;
    annotate_transfer_networks(ritual_gate, "gate", "RITUAL");
    check(ritual_gate["networks"][0]["asset_identity"].is_null() &&
              ritual_gate["networks"][0]["identity_basis"] == "native_route_contract_conflict",
          "contract on a pinned native Ritual route holds identity for review");
}
