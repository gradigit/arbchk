#include "arb/carry.hpp"
#include <sstream>
#include <stdexcept>

namespace {
using namespace arb;
constexpr Millis epoch = 1700000000000LL;
void require(bool condition, const char *reason) {
    if (!condition)
        throw std::runtime_error(reason);
}
Market fixture_market(string id, string quote = "USDT") {
    return {std::move(id),
            "BTC",
            quote,
            "swap",
            true,
            {{"linear", true}, {"inverse", false}, {"settle", quote}, {"contract_type", "PERPETUAL"}}};
}
Response fixture_response(Json body, Millis time = epoch) {
    return {std::move(body), time - 10, time, time};
}
Json fixture_carry(string venue, Market market, const Get &get, Millis as_of = epoch) {
    Adapter adapter{std::move(venue),
                    "operator",
                    "docs",
                    [market](const Get &) {return Catalog{{market},true,{}}; },
                    {},
                    {}};
    ScanOptions o;
    o.asset = "BTC";
    o.pricing.as_of = as_of;
    return carry({adapter}, o, [&](int) { return get; });
}

#include "carry_kraken_okx.inc"

void binance_fixtures() {
    const auto market = fixture_market("BTCUSDT");
    auto stream = [](const string &url) -> Response {
        if (url.ends_with("/fundingInfo"))
            return fixture_response(Json::array({{{"symbol", "BTCUSDT"}, {"fundingIntervalHours", 4}}}));
        if (url.find("premiumIndex?") != string::npos)
            return fixture_response({{"symbol", "BTCUSDT"},
                                     {"markPrice", "100.000000000000000001"},
                                     {"indexPrice", "100"},
                                     {"time", epoch},
                                     {"lastFundingRate", "-0.000025"},
                                     {"nextFundingTime", epoch + 1000}});
        if (url.find("fundingRate?") != string::npos)
            return fixture_response(Json::array({{{"symbol", "BTCUSDT"},
                                                  {"fundingTime", epoch - 300},
                                                  {"fundingRate", "0.000013"},
                                                  {"rateType", "Special"}}}));
        throw std::logic_error("unexpected url");
    };
    auto result = fixture_carry("binanceusdm", market, stream);
    const auto row = result.at("observations").at(0);
    require(row.at("mark_index_basis_bps") == "0.0000000000000001", "exact mark/index basis");
    auto fs = row.at("funding");
    require(fs.size() == 2 && fs[0].at("value") == "-0.000025" && fs[0].at("interval_minutes") == 240,
            "latest rate");
    require(fs[1].at("value") == "0.000013" && fs[1].at("kind") == "settled" &&
                fs[1].at("rate_type") == "Special",
            "history distinguished from current ticker");
    auto old_settings = [&](const string &url) {
        auto r = stream(url);
        if (url.ends_with("/fundingInfo"))
            r.http_ms = epoch - 30000;
        return r;
    };
    result = fixture_carry("binanceusdm", market, old_settings);
    require(result.at("observations")[0].at("funding")[0].at("interval_minutes").is_null(),
            "cached interval admitted as current");
    result = fixture_carry("binanceusdm", market, stream, epoch + 1100);
    require(result.at("observations")[0].at("funding")[0].at("quality") == "settlement_due",
            "expired live rate");
    result = fixture_carry("binanceusdm", market, stream, epoch + 16000);
    require(result.at("usable_observations") == 0 &&
                result.at("observations")[0].at("mark_index_basis_bps").is_null(),
            "stale quote must not produce a basis");
    auto fails_history = [&](const string &url) -> Response {
        if (url.find("fundingRate?") != string::npos)
            throw std::runtime_error("timeout");
        return stream(url);
    };
    result = fixture_carry("binanceusdm", market, fails_history);
    require(result.at("usable_observations") == 1 && result.at("observations")[0].at("funding").size() == 1,
            "settled funding error must not invalidate mark/index");
    auto invalid_cache = [&](const string &url) {
        auto r = stream(url);
        r.http_ms = 0;
        return r;
    };
    result = fixture_carry("binanceusdm", market, invalid_cache);
    require(result.at("observations").size() == 1 &&
                result.at("observations")[0].at("quality") == "invalid_clock",
            "bad cache clock isolated");
    auto wrong_market = [&](const string &url) {
        auto r = stream(url);
        if (url.find("premiumIndex?") != string::npos)
            r.body["symbol"] = "OTHER";
        return r;
    };
    require(fixture_carry("binanceusdm", market, wrong_market).at("observations").empty(),
            "wrong ticker accepted");
    auto dated = market;
    dated.type = "future";
    require(fixture_carry("binanceusdm", dated, stream).at("observations").empty(), "dated future included");
}
void bybit_fixtures() {
    const auto market = fixture_market("BTCUSDT");
    auto feed = [](const string &url) {
        Json item;
        if (url.find("tickers?") != string::npos)
            item = {{"symbol", "BTCUSDT"},        {"markPrice", "90"},
                    {"indexPrice", "100"},        {"fundingRate", "-0.001"},
                    {"fundingIntervalHour", "8"}, {"nextFundingTime", epoch + 1000}};
        else
            item = {{"symbol", "BTCUSDT"}, {"fundingRate", "0.002"}, {"fundingRateTimestamp", epoch - 3000}};
        return fixture_response({{"retCode", 0},
                                 {"time", epoch},
                                 {"result", {{"category", "linear"}, {"list", Json::array({item})}}}});
    };
    const auto report = fixture_carry("bybitlinear", market, feed);
    const auto &row = report.at("observations")[0];
    require(row.at("mark_index_basis_bps") == "-1000", "signed mark basis");
    require(row.at("funding")[0].at("kind") == "indicative_next" &&
                row.at("funding")[0].at("interval_minutes") == 480 &&
                row.at("funding")[1].at("kind") == "settled" &&
                row.at("funding")[1].at("interval_minutes").is_null(),
            "Bybit timeline");
    auto inverse = market;
    inverse.details["inverse"] = true;
    require(fixture_carry("bybitlinear", inverse, feed).at("observations").empty(), "inverse not excluded");
    auto unset = market;
    unset.details.erase("settle");
    require(fixture_carry("bybitlinear", unset, feed).at("observations").empty(), "ambiguous settlement");

    const string controls = "\x1b\r\n\x7f\xc2\x9b\xe2\x80\xae";
    const auto catalog = fixture_market("BTC-계약" + controls, "결제" + controls);
    const auto dirty = fixture_carry("bybitlinear", catalog, [&](const string &url) {
        if (url.find("funding/history") != string::npos)
            throw std::runtime_error("funding unavailable" + controls);
        auto response = feed(url);
        response.body["result"]["list"][0]["symbol"] = catalog.id;
        return response;
    });
    const auto &observed = dirty.at("observations").at(0);
    require(observed.at("market") == catalog.id && observed.at("quote") == catalog.quote &&
                observed.at("settlement") == catalog.quote,
            "carry evidence lost native catalog values");
    std::ostringstream out;
    show_carry(dirty, out);
    const auto displayed = out.str();
    require(displayed.find("BTC-계약??????") != string::npos && displayed.find("settlement 결제??????") != string::npos &&
                displayed.find("funding unavailable\\u001b") != string::npos,
            "carry terminal labels or issue details were not rendered safely");
    for (const auto *control : {"\x1b", "\r", "\x7f", "\xc2\x9b", "\xe2\x80\xae"})
        require(displayed.find(control) == string::npos, "carry wrote a terminal control character");
}
void offline_analysis() {
    const Json saved = {{"observations",
                         {{{"venue", "okxswap"},
                           {"market", "BTC-USDT-SWAP"},
                           {"mark_index_basis_bps", "21.5"},
                           {"funding", {{{"kind", "indicative_next"}, {"value", "0.0001"}, {"interval_minutes", 480}, {"effective_ms", 1764007200000}},
                                        {{"kind", "settled"}, {"value", "0.0001"}, {"interval_minutes", 60}}}}}}},
                        {"usable_observations", 1}};
    const auto report = carry_offline(saved);
    require(report.at("offline") == true, "offline marker missing");
    require(report.at("derived").at(0).at("funding").at(0).at("annualized_fraction") == "0.1095",
            "eight-hour funding annualization changed");
    require(report.at("derived").at(0).at("funding").at(1).at("annualized_fraction") == "0.876",
            "hourly funding annualization changed");
    require(report.at("derived").at(0).at("mark_index_basis_bps") == "21.5", "basis was not preserved");
    require(report.at("derived").at(0).at("funding").at(0).at("next_settlement_ms") == 1764007200000,
            "next settlement was not reported");
    bool rejected = false;
    try {
        (void)carry_offline(Json{{"asset", "BTC"}});
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    require(rejected, "a document without observations was accepted");
}
void margin_model() {
    const Json saved = {{"observations", Json::array()}};
    const auto long_position = carry_offline(
        saved, {{"side", "long"}, {"entry", "46000"}, {"leverage", "10"}, {"maintenance_margin_bps", "50"}});
    require(long_position.at("position").at("liquidation_price") == "41630", "long liquidation price changed");
    require(long_position.at("position").at("initial_margin_fraction") == "0.1", "initial margin changed");
    const auto short_position = carry_offline(
        saved, {{"side", "short"}, {"entry", "46000"}, {"leverage", "10"}, {"maintenance_margin_bps", "50"}});
    require(short_position.at("position").at("liquidation_price") == "50370", "short liquidation price changed");
    bool rejected = false;
    try {
        (void)carry_offline(saved, {{"side", "long"}});
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    require(rejected, "an incomplete position was accepted");
}
void hedge_model() {
    const Json saved = {{"observations",
                         {{{"venue", "v"},
                           {"market", "M"},
                           {"mark_index_basis_bps", "20"},
                           {"funding", {{{"value", "0.0001"}, {"interval_minutes", 480}}}}}}}};
    const auto hedge = carry_offline(saved, {{"hedge", {{"spot_side", "long"}, {"hold_hours", "24"}}}});
    require(hedge.at("hedge").at("perp_side") == "short", "hedge side changed");
    require(hedge.at("hedge").at("expected_capture_fraction") == "0.0023", "hedge capture changed");
    require(hedge.at("hedge").at("funding_periods") == "3", "hedge funding periods changed");
}
} // namespace
void test_carry() {
    binance_fixtures();
    bybit_fixtures();
    kraken_okx_fixtures();
    offline_analysis();
    margin_model();
    hedge_model();
}
