#pragma once
#include "arb/pricing.hpp"
#include <memory>

namespace arb {
class AccountLimits;
struct ScanOptions {
    string asset, quote;
    bool premium = false;
    string local_quote = "KRW", reference_quote = "USDT";
    int tape = 5, max_markets = 3, jobs = 8, timeout = 8;
    bool transfers = true;
    Json identities = Json::object(); // venue -> native market ID -> {base_identity, quote_identity}
    PricingOptions pricing;
    bool routes = false;
    string report_quote = "USDT";
    std::map<string, string> route_venue_quotes;
    std::optional<string> budget; // Maximum fee-inclusive buy spend in report_quote.
    Json fee_provenance;
    bool korea_overseas = false;
    std::shared_ptr<const AccountLimits> account_limits;
};
using ClientFactory = std::function<Get(int)>;
std::vector<Adapter> all_adapters();
std::vector<Adapter> select_adapters(const std::vector<Adapter> &, const string &preset,
                                     const std::vector<string> &selection,
                                     const std::vector<string> &allowlist);
// What a long-lived process may keep between scans. Everything is off by
// default, so a one-shot command fetches all it reports; the MCP server turns
// these on. Nothing kept is hidden: a reused listing reports its age, a
// transfer status carries the time it was checked, and a streamed book says
// its transport and when it was received.
struct ScanReuse {
    // Seconds a venue's market listing is reused (thirty at most when it came
    // back with issues, which are reported again each time).
    int listing_seconds = 0;
    // Seconds a venue's public deposit and withdrawal status is reused.
    int transfer_seconds = 0;
    // Milliseconds an order-book stream stays open after the last scan that
    // wanted its market. Zero keeps no streams. A plain scan then takes a
    // market's book from its stream when that book arrived within
    // live_book_fresh_ms and can fill the scan's size on both sides, and
    // fetches it otherwise.
    int live_book_idle_ms = 0;
    int live_book_fresh_ms = 1000;
    int live_book_streams = 24; // most streams held at once
};
void scan_reuse(const ScanReuse &) noexcept;
// A supplied client confines acquisition to that transport. The default uses native public feeds.
Json scan(const std::vector<Adapter> &, const ScanOptions &, const ClientFactory & = {});
} // namespace arb
