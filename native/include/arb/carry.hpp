#pragma once
#include "arb/scanner.hpp"
#include <iosfwd>

namespace arb {
// Within-contract reference observations. Each product retains its native index,
// price denomination, settlement conventions and funding event semantics.
Json carry(const std::vector<Adapter> &venues, const ScanOptions &options,
           const ClientFactory &client = http_client);
void show_carry(const Json &report, std::ostream &output);
} // namespace arb
