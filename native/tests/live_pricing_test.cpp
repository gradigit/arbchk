#include "arb/live_pricing.hpp"
#include <stdexcept>

namespace {
using namespace arb;
using namespace std::chrono_literals;
using detail::LivePricing;
const LivePricing::Time start{};

void check(bool condition, const string &message) {
    if (!condition)
        throw std::runtime_error("live pricing: " + message);
}

BookUpdate snapshot(string venue, string bid, string ask, std::uint64_t updates = 1) {
    BookUpdate u;
    u.id = u.operator_id = std::move(venue);
    u.product = u.id == "kraken" ? "ABC/USD" : "ABC-USD";
    u.market = std::make_shared<Market>(Market{u.product, "ABC", "USD", "spot", true});
    Book b;
    b.bids = Json::array({{bid, "10"}});
    b.asks = Json::array({{ask, "10"}});
    b.exchange_ms = 990;
    b.transport.requested_ms = 980;
    b.transport.received_ms = 1000;
    u.book = std::make_shared<Book>(std::move(b));
    u.status = "synchronized";
    u.epoch = 1;
    u.updates = updates;
    u.metadata_expires = start + 3s;
    return u;
}

void transient_edge() {
    PricingOptions options;
    options.fee_bps = "10";
    options.size = "2";
    LivePricing engine(options);
    auto buy = snapshot("kraken", "90", "100");
    auto sell = snapshot("coinbase", "104", "110");
    sell.source_sequence = 42;
    auto first = engine.observe(buy, 1000, start);
    check(first.size() == 1 && first[0].at("spot_comparison_coverage").at("evaluated") == 0,
          "single book claims a comparison");
    auto opened = engine.observe(sell, 1001, start + 1ms);
    check(opened.size() == 2 && opened[0].at("event") == "book" && opened[0].at("quality") == "usable" &&
              opened[0].at("source_sequence") == 42 && opened[0].at("depth_limit") == 50,
          "validated depth event");
    const auto &edge = opened[1];
    check(edge.at("state") == "open" && edge.at("gross_quote") == "8" &&
              edge.at("fee_adjusted_quote") == "7.592" &&
              edge.at("classification") == "positive_after_fees" && edge.at("buy_updates") == 1 &&
              edge.at("sell_epoch") == 1 &&
              opened[0].at("spot_spreads")[0].at("fee_adjusted_quote") == edge.at("fee_adjusted_quote"),
          "size-aware positive observation");
    sell = snapshot("coinbase", "105", "110", 2);
    const auto updated = engine.observe(sell, 1002, start + 2ms);
    check(updated.size() == 2 && updated[1].at("state") == "update" && updated[1].at("opened_ms") == 1001 &&
              updated[1].at("gross_quote") == "10",
          "reprice before repaint");
    sell = snapshot("coinbase", "99", "110", 3);
    const auto closed = engine.observe(sell, 1003, start + 3ms);
    check(closed.size() == 2 && closed[0].at("spot_spreads").empty() && closed[1].at("state") == "closed" &&
              closed[1].at("buy_venue") == "kraken" && !closed[1].contains("fee_adjusted_quote"),
          "transient edge close");
    auto old = snapshot("coinbase", "105", "110", 2);
    check(engine.observe(old, 1004, start).empty(), "superseded revision reopened edge");
    engine.observe(snapshot("coinbase", "105", "110", 4), 1005, start);
    auto reversed = engine.observe(snapshot("coinbase", "80", "85", 5), 1006, start);
    check(reversed.size() == 3 && reversed[1].at("state") == "closed" &&
              reversed[1].at("buy_venue") == "kraken" && reversed[2].at("state") == "open" &&
              reversed[2].at("buy_venue") == "coinbase",
          "price reversal advertised opposite edges together");
}

void fees_and_qualification() {
    auto x = snapshot("kraken", "90", "100");
    auto y = snapshot("coinbase", "100.1", "110");
    for (const auto &[fee, expected] : std::vector<std::pair<string, string>>{
             {"", "indicative_fee_unknown"}, {"10", "nonpositive_after_fees"}}) {
        PricingOptions o;
        if (!fee.empty())
            o.fee_bps = fee;
        LivePricing engine(o);
        engine.observe(x, 1000, start);
        auto edges = engine.observe(y, 1001, start);
        check(edges.size() == 2 && edges[1].at("classification") == expected &&
                  edges[1].at("fee_adjusted_quote").is_null() == fee.empty(),
              "net fee qualification");
    }
    PricingOptions o;
    o.require_verified_identity = true;
    LivePricing strict(o);
    strict.observe(x, 1000, start);
    auto rows = strict.observe(y, 1001, start);
    check(rows.size() == 1 && rows[0].at("spot_comparison_coverage").at("skipped_identity") == 2,
          "unpinned directional edges");
    o.require_verified_identity = false;
    o.size = "11";
    LivePricing shallow(o);
    shallow.observe(x, 1000, start);
    rows = shallow.observe(y, 1001, start);
    check(rows.size() == 1 && rows[0].at("spot_comparison_coverage").at("skipped_insufficient_depth") == 2,
          "full-size shortfall");
    o.size = "1e-128";
    o.fee_bps = "0";
    LivePricing tiny(o);
    tiny.observe(snapshot("kraken", "1e-128", "2e-128"), 1000, start);
    rows = tiny.observe(snapshot("coinbase", "3e-128", "4e-128"), 1001, start);
    check(rows.size() == 2 && rows[1].at("fee_adjusted_quote").get<string>().size() > 150 &&
              rows[1].at("classification") == "positive_after_fees",
          "long exact result misclassified");
}

void invalidation() {
    PricingOptions o;
    o.max_age_ms = 50;
    LivePricing engine(o);
    auto x = snapshot("kraken", "90", "100");
    auto y = snapshot("coinbase", "105", "110");
    x.metadata_expires = start + 20ms;
    engine.observe(x, 1000, start);
    engine.observe(y, 1001, start);
    check(engine.expire(1020, start + 19ms).empty(), "premature expiry");
    auto expired = engine.expire(1020, start + 20ms);
    check(expired.size() == 2 && expired[0].at("state") == "catalog_expired" &&
              expired[1].at("state") == "closed",
          "metadata deadline did not close route");
    check(engine.expire(1030, start + 30ms).empty(), "oldest bound inclusive");
    expired = engine.expire(1031, start + 31ms);
    check(expired.size() == 1 && expired[0].at("state") == "stale" &&
              expired[0].at("spot_comparison_coverage").at("book_quality_counts").at("stale") == 1,
          "quiet book expiry");
    check(engine.expire(1025, start + 32ms).empty(), "wall-clock rollback resurrected edge");
    engine.reset();
    engine.observe(y, 1001, start);
    const auto reestablished = engine.observe(x, 1001, start);
    check(reestablished.size() == 2 && reestablished[1].at("state") == "open", "repair from full books");
    auto gap = x;
    gap.status = "gap";
    gap.reason = "bad_checksum";
    ++gap.gaps;
    auto rows = engine.observe(gap, 1003, start);
    check(rows.size() == 2 && rows[0].at("event") == "gap" && rows[0].at("spot_spreads").empty() &&
              rows[1].at("state") == "closed",
          "gap with retained pointer resurrected old depth");
    ++x.updates;
    check(engine.observe(x, 1004, start).empty(), "retired epoch accepted a late book");
    ++x.epoch;
    rows = engine.observe(x, 1005, start);
    check(rows.size() == 2 && rows[1].at("state") == "open", "epoch recovery");
    check(engine.observe(gap, 1006, start).empty(), "late old epoch invalidated recovered book");
    engine.reset();
    auto single = engine.observe(x, 1007, start);
    check(single.size() == 1 && single[0].at("spot_spreads").empty(), "input gap kept pre-loss peer");
}

void metadata_refresh() {
    LivePricing engine({});
    auto x = snapshot("kraken", "90", "100");
    auto y = snapshot("coinbase", "105", "110");
    x.metadata_expires = start + 1ms;
    engine.observe(x, 1000, start);
    engine.observe(y, 1000, start);
    auto rows = engine.expire(1001, start + 1ms);
    check(rows.size() == 2 && rows[1].at("state") == "closed", "expired metadata");
    x.status = "metadata";
    x.observed_ms = 1002;
    x.metadata_expires = start + 5s;
    rows = engine.observe(x, 1002, start + 2ms);
    check(rows.size() == 2 && rows[0].at("event") == "status" && rows[0].at("state") == "metadata" &&
              rows[0].at("ready") && rows[0].at("quality") == "usable" &&
              rows[0].at("book_received_ms") == 1000 && !rows[0].contains("bids") &&
              rows[1].at("state") == "open",
          "same-epoch rule refresh did not restore eligible book");
    auto restricted = std::make_shared<Market>(*x.market);
    restricted->tradable = false;
    x.market = std::move(restricted);
    rows = engine.observe(x, 1003, start + 3ms);
    check(rows.size() == 2 && rows[0].at("synchronized") && rows[0].at("quality") == "restricted" &&
              rows[1].at("state") == "closed",
          "restricted metadata did not close prior candidate");
    engine.reset();
    engine.observe(y, 1004, start + 4ms);
    rows = engine.observe(x, 1004, start + 4ms);
    check(rows.size() == 1 && !rows[0].at("ready") && rows[0].at("spot_spreads").empty(),
          "metadata after local loss resurrected missing revision");
    auto one_side = snapshot("kraken", "90", "100", 2);
    auto b = std::make_shared<Book>(*one_side.book);
    b->bids.clear();
    one_side.book = std::move(b);
    rows = engine.observe(one_side, 1005, start + 5ms);
    check(rows[0].at("quality") == "one_sided" && !rows[0].at("ready"), "one-sided feed readiness");
    one_side.status = "metadata";
    rows = engine.observe(one_side, 1006, start + 6ms);
    check(rows[0].at("quality") == "one_sided" && !rows[0].at("ready"), "one-sided metadata readiness");
    engine.reset();
    x = snapshot("kraken", "90", "100");
    x.metadata_expires = start + 10ms;
    engine.observe(x, 1000, start);
    engine.observe(y, 1001, start + 1ms);
    x.status = "metadata";
    x.metadata_expires = start + 2s;
    rows = engine.observe(x, 1011, start + 11ms);
    check(rows.size() == 4 && rows[0].at("state") == "catalog_expired" && rows[1].at("state") == "closed" &&
              rows[2].at("state") == "metadata" && rows[3].at("state") == "open" &&
              rows[3].at("opened_ms") == 1011,
          "refresh crossing prior expiry masked transient close");
}

void mixed_quotes_and_revisions() {
    PricingOptions options;
    options.size = "1";
    options.fee_bps = "10";
    options.venue_fee_bps = {{"coinbase", "20"}};
    LivePricing engine(options);

    auto buy = snapshot("kraken", "90", "100");
    auto depth = std::make_shared<Book>(*buy.book);
    depth->asks = Json::array({{"100", "0.25"}, {"102", "1"}});
    buy.book = depth;
    auto sell = snapshot("coinbase", "110", "115");
    auto bids = std::make_shared<Book>(*sell.book);
    bids->bids = Json::array({{"110", "0.25"}, {"108", "1"}});
    sell.book = bids;
    auto peer = snapshot("bitstamp", "95", "102");
    auto other_quote = snapshot("upbit", "200", "202");
    other_quote.market = std::make_shared<Market>(Market{"KRW-ABC", "ABC", "KRW", "spot", true});

    // Compare the cached engine and the one-shot pricer on the same retained revisions.
    auto check_report = [&](const Json &row, Millis as_of) {
        auto opts = options;
        opts.as_of = as_of;
        std::vector<PriceInput> inputs;
        for (const auto *update : {&peer, &sell, &buy, &other_quote})
            inputs.push_back({update->id, update->operator_id, *update->market, *update->book});
        const auto expected = price_spreads(inputs, opts);
        auto observed = row.at("spot_spreads");
        for (auto &spread : observed)
            for (const char *live_field :
                 {"classification", "buy_epoch", "sell_epoch", "buy_updates", "sell_updates"})
                spread.erase(live_field);
        check(observed == expected.at("spot_spreads") &&
                  row.at("spot_comparison_coverage") == expected.at("spot_comparison_coverage"),
              "cached report disagrees with one-shot pricing");
    };

    engine.observe(buy, 1000, start);
    const auto opened = engine.observe(sell, 1001, start + 1ms);
    check(opened.size() == 2 && opened[1].at("buy_cost_quote") == "101.5" &&
              opened[1].at("sell_proceeds_quote") == "108.5" &&
              opened[1].at("fee_adjusted_quote") == "6.6815",
          "multi-level cash and fees");
    engine.observe(peer, 1002, start + 2ms);
    auto rows = engine.observe(other_quote, 1003, start + 3ms);
    check(rows.size() == 1 && rows[0].at("spot_spreads").size() == 2,
          "unrelated quote changed a peer opportunity");
    check_report(rows[0], 1003);

    const auto original_market = buy.market;
    auto limited = std::make_shared<Market>(*buy.market);
    limited->details["max_notional"] = "101";
    buy.market = limited;
    buy.status = "metadata";
    rows = engine.observe(buy, 1004, start + 4ms);
    check(rows.size() == 2 && rows[1].at("buy_venue") == "kraken" && rows[1].at("state") == "closed",
          "metadata rule failed to close only its own opportunity");
    check_report(rows[0], 1004);

    buy.market = original_market;
    auto metadata = buy;
    metadata.book.reset();
    rows = engine.observe(metadata, 1005, start + 5ms);
    check(rows.size() == 2 && rows[1].at("state") == "open" && rows[1].at("buy_updates") == 1 &&
              rows[1].at("opened_ms") == 1005 && rows[1].at("buy_oldest_observation_ms") == 980,
          "metadata refresh altered the restored book's clocks or revision");
    check_report(rows[0], 1005);

    buy = snapshot("kraken", "95", "109", 2);
    rows = engine.observe(buy, 1006, start + 6ms);
    check(rows.size() == 2 && rows[1].at("buy_venue") == "kraken" && rows[1].at("state") == "closed" &&
              rows[0].at("spot_spreads").size() == 1,
          "replacement retained a superseded fill");
    check_report(rows[0], 1006);

    auto bundle = snapshot("cryptocom", "130", "140");
    auto bundled_market = std::make_shared<Market>(*bundle.market);
    bundled_market->details["quote_settlement"] = "Crypto.com USD Bundle";
    bundle.market = bundled_market;
    rows = engine.observe(bundle, 1007, start + 7ms);
    check(rows.size() == 1 && rows[0].at("quote") == "USD" && rows[0].at("quality") == "usable" &&
              rows[0].at("quote_settlement") == "Crypto.com USD Bundle" &&
              rows[0].at("spot_comparison_coverage").at("skipped_identity") == 6 &&
              rows[0].at("spot_spreads").size() == 1,
          "USD Bundle live record compared against fiat USD");
}
} // namespace

void test_live_pricing() {
    transient_edge();
    fees_and_qualification();
    invalidation();
    metadata_refresh();
    mixed_quotes_and_revisions();
}
