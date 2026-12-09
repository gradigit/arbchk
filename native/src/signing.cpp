#include "arb/signing.hpp"

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <stdexcept>

namespace arb {
namespace {
string hex_hmac_sha256(const string &secret, const string &payload) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (!HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
              reinterpret_cast<const unsigned char *>(payload.data()), payload.size(), digest, &length))
        throw std::runtime_error("cannot sign request");
    static constexpr char digits[] = "0123456789abcdef";
    string hex;
    hex.reserve(length * 2);
    for (unsigned int i = 0; i < length; ++i) {
        hex += digits[digest[i] >> 4];
        hex += digits[digest[i] & 0xf];
    }
    return hex;
}
} // namespace

std::vector<string> bybit_headers(const ApiKey &key, const string &query, Millis timestamp,
                                  const string &recv_window) {
    const auto stamp = std::to_string(timestamp);
    const auto signature = hex_hmac_sha256(key.api_secret, stamp + key.api_key + recv_window + query);
    return {"X-BAPI-API-KEY: " + key.api_key, "X-BAPI-TIMESTAMP: " + stamp,
            "X-BAPI-RECV-WINDOW: " + recv_window, "X-BAPI-SIGN: " + signature};
}

} // namespace arb
