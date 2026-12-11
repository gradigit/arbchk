#pragma once
#include "arb/scanner.hpp"
#include <iosfwd>

namespace arb {
// Within-contract reference observations. Each product retains its native index,
// price denomination, settlement conventions and funding event semantics.
Json carry(const std::vector<Adapter> &venues, const ScanOptions &options,
           const ClientFactory &client = http_client);
// Re-analyse a saved carry report offline: validates it and derives annualized
// funding from each recorded rate and interval. A position object (side, entry,
// leverage, maintenance_margin_bps) adds isolated-margin liquidation and margin.
Json carry_offline(const Json &report, const Json &position = Json());
void show_carry(const Json &report, std::ostream &output);
} // namespace arb
