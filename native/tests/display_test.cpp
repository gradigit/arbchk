#include "arb/display.hpp"
#include <sstream>
#include <stdexcept>
#include <string>

void test_display() {
    using arb::Json;
    Json report = Json::parse(R"({
      "asset":"BTC","size":"0.5","quote_filter":"USD","as_of_ms":10000,"max_age_ms":2000,
      "spot_comparison_coverage":{"evaluated":0,"positive_gross":0,"positive_after_assumed_fees":0,
        "book_quality_counts":{"restricted":1},"skipped_clock_skew":2},
      "spot_spreads":[],"book_quality":[{"venue":"example","market_id":"B","quality":"derivative_or_other"}],
      "venues":[{"venue":"example","listed":true,"markets_omitted":0,"listings":[],
        "markets":[{"id":"B","symbol":"BTC/USD","base":"BTC","quote":"USD","type":"future",
          "details":{"amount_unit":"contracts","contract_size":"1","contract_size_unit":"USD"},
          "book":{"bids":[["100","3"]],"asks":[["101","9"]],"requested_at_ms":9990,
            "received_at_ms":9995,"http_time_ms":6000,"exchange_time_ms":null},
          "tape":[{"time_ms":5000,"price":"100.5","amount":"4","side":null}],"errors":[]}],
        "funding":{"status":"component_health","deposit":null,"withdrawal":null,"networks":[
          {"network":"sample","deposit":false,"withdrawal":true,"component_status":"operational"}]},"errors":[]}],
      "premium":{"local_quote":"KRW","reference_quote":"USDT","routes":[{"direction":"buy_foreign_sell_local",
        "local_venue":"local","local_market":"BTC_KRW","foreign_venue":"foreign","foreign_market":"BTC_USDT",
        "fx_venue":"local","fx_market":"USDT_KRW","gross_local":"99","gross_bps":"12",
        "fee_adjusted_local":null,"fee_adjusted_status":"missing_fee"}],
        "coverage":{"evaluated":1,"fee_adjusted_evaluated":0,"local_books_without_usable_fx":0,"skipped":{}}}
    })");
    std::ostringstream out;
    arb::show_scan(report, out);
    auto s = out.str();
    for (const char *expected : {"1970-01-01 00:00:10.000 UTC", "0 directions evaluated", "clock skew 2",
                                 "buy USDT", "local/USDT_KRW", "99 KRW", "missing fee",
                                 "price in USD, size in contracts", "observation age 4000 ms (stale)",
                                 "side unknown 4 contracts", "asset deposit unknown / withdrawal unknown",
                                 "deposit disabled / withdrawal enabled", "component operational"})
        if (s.find(expected) == std::string::npos)
            throw std::runtime_error(std::string("display missing ") + expected + " in " + s);
    if (s.find("\x1b") != std::string::npos || s.find("{\"") != std::string::npos)
        throw std::runtime_error("unexpected terminal escape or raw object in report");

    report["venues"][0]["markets"][0]["symbol"] = "계약\x1b\n\xc2\x9b\x9d";
    report["spot_comparison_coverage"]["book_quality_counts"]["label\x1b\xc2\x9b"] = 1;
    std::ostringstream safe;
    arb::show_scan(report, safe);
    s = safe.str();
    if (s.find("계약????") == std::string::npos || s.find("label?? 1") == std::string::npos)
        throw std::runtime_error("scan terminal labels were not rendered safely");
}
