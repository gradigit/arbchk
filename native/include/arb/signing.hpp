#pragma once
#include "arb/api.hpp"
#include "arb/keys.hpp"
#include <vector>

namespace arb {
// Bybit v5 signature: hex HMAC-SHA256 of timestamp + api_key + recv_window + query.
// The returned lines are request headers; the secret is never included.
std::vector<string> bybit_headers(const ApiKey &key, const string &query, Millis timestamp,
                                  const string &recv_window = "5000");
} // namespace arb
