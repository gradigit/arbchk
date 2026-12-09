#pragma once
#include "arb/api.hpp"
#include "arb/keys.hpp"
#include <vector>

namespace arb {
// Bybit v5 signature: hex HMAC-SHA256 of timestamp + api_key + recv_window + query.
// The returned lines are request headers; the secret is never included.
std::vector<string> bybit_headers(const ApiKey &key, const string &query, Millis timestamp,
                                  const string &recv_window = "5000");

// OKX v5: base64 HMAC-SHA256 of timestamp + method + requestPath + body, with the
// ISO-8601 millisecond timestamp and the passphrase as headers.
std::vector<string> okx_headers(const ApiKey &key, Millis timestamp, const string &request_path,
                                const string &method = "GET", const string &body = "");

// MEXC: the query string extended with timestamp, recvWindow and an HMAC-SHA256
// signature, plus the API key header.
string mexc_signed_query(const ApiKey &key, const string &base_query, Millis timestamp,
                         const string &recv_window = "5000");
std::vector<string> mexc_headers(const ApiKey &key);

// Upbit: JWT HS512 over {access_key, nonce[, query_hash SHA512]}, Bearer header.
std::vector<string> upbit_headers(const ApiKey &key, const string &nonce, const string &query_hash = {});

// A random UUID v4 for request nonces.
string uuid();
} // namespace arb
