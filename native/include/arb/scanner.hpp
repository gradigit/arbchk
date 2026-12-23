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
// How long a venue's complete market listing is reused within this process.
// Zero, the default, fetches it for every scan; the MCP server sets a few
// minutes. A scan that used a held listing reports its age per venue.
void scan_catalog_cache(int seconds) noexcept;
// A supplied client confines acquisition to that transport. The default uses native public feeds.
Json scan(const std::vector<Adapter> &, const ScanOptions &, const ClientFactory & = {});
} // namespace arb
