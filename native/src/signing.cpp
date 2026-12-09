#include "arb/signing.hpp"

#include <array>
#include <cstdio>
#include <ctime>
#include <random>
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

string base64_hmac_sha256(const string &secret, const string &payload) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (!HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
              reinterpret_cast<const unsigned char *>(payload.data()), payload.size(), digest, &length))
        throw std::runtime_error("cannot sign request");
    std::array<unsigned char, 4 * ((EVP_MAX_MD_SIZE + 2) / 3) + 1> encoded{};
    const int written = EVP_EncodeBlock(encoded.data(), digest, static_cast<int>(length));
    return string(reinterpret_cast<const char *>(encoded.data()), static_cast<std::size_t>(written));
}

// ISO-8601 UTC with milliseconds, as OKX expects: 2020-12-08T09:08:57.715Z
string iso_timestamp(Millis timestamp) {
    const std::time_t seconds = static_cast<std::time_t>(timestamp / 1000);
    std::tm parts{};
    ::gmtime_r(&seconds, &parts);
    char buffer[40];
    const auto written = std::snprintf(buffer, sizeof buffer, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                                       parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday, parts.tm_hour,
                                       parts.tm_min, parts.tm_sec, static_cast<int>(timestamp % 1000));
    return string(buffer, static_cast<std::size_t>(written));
}
} // namespace

std::vector<string> bybit_headers(const ApiKey &key, const string &query, Millis timestamp,
                                  const string &recv_window) {
    const auto stamp = std::to_string(timestamp);
    const auto signature = hex_hmac_sha256(key.api_secret, stamp + key.api_key + recv_window + query);
    return {"X-BAPI-API-KEY: " + key.api_key, "X-BAPI-TIMESTAMP: " + stamp,
            "X-BAPI-RECV-WINDOW: " + recv_window, "X-BAPI-SIGN: " + signature};
}

std::vector<string> okx_headers(const ApiKey &key, Millis timestamp, const string &request_path,
                                const string &method, const string &body) {
    const auto stamp = iso_timestamp(timestamp);
    const auto signature = base64_hmac_sha256(key.api_secret, stamp + method + request_path + body);
    return {"OK-ACCESS-KEY: " + key.api_key, "OK-ACCESS-SIGN: " + signature,
            "OK-ACCESS-TIMESTAMP: " + stamp, "OK-ACCESS-PASSPHRASE: " + key.passphrase};
}

string mexc_signed_query(const ApiKey &key, const string &base_query, Millis timestamp,
                         const string &recv_window) {
    string query = base_query;
    if (!query.empty())
        query += '&';
    query += "timestamp=" + std::to_string(timestamp) + "&recvWindow=" + recv_window;
    return query + "&signature=" + hex_hmac_sha256(key.api_secret, query);
}

std::vector<string> mexc_headers(const ApiKey &key) {
    return {"X-MEXC-APIKEY: " + key.api_key};
}

std::vector<string> upbit_headers(const ApiKey &key, const string &nonce, const string &query_hash) {
    const auto encoded = [](const string &raw) {
        std::array<unsigned char, 4 * ((EVP_MAX_MD_SIZE + 2) / 3) + 1> buffer{};
        const int written = EVP_EncodeBlock(buffer.data(), reinterpret_cast<const unsigned char *>(raw.data()),
                                           static_cast<int>(raw.size()));
        string text(reinterpret_cast<const char *>(buffer.data()), static_cast<std::size_t>(written));
        for (auto &c : text) {
            if (c == '+')
                c = '-';
            else if (c == '/')
                c = '_';
        }
        while (!text.empty() && text.back() == '=')
            text.pop_back();
        return text;
    };
    const auto header = encoded(Json{{"alg", "HS512"}, {"typ", "JWT"}}.dump());
    Json payload = {{"access_key", key.api_key}, {"nonce", nonce}};
    if (!query_hash.empty()) {
        payload["query_hash"] = query_hash;
        payload["query_hash_alg"] = "SHA512";
    }
    const auto body = encoded(payload.dump());
    const auto signing_input = header + "." + body;
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (!HMAC(EVP_sha512(), key.api_secret.data(), static_cast<int>(key.api_secret.size()),
              reinterpret_cast<const unsigned char *>(signing_input.data()), signing_input.size(), digest,
              &length))
        throw std::runtime_error("cannot sign request");
    const auto signature = encoded(string(reinterpret_cast<const char *>(digest), length));
    return {"Authorization: Bearer " + signing_input + "." + signature};
}

string uuid() {
    static constexpr char digits[] = "0123456789abcdef";
    std::random_device device;
    std::mt19937_64 engine((static_cast<std::uint64_t>(device()) << 32) ^ device());
    string id = "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx";
    for (auto &c : id) {
        if (c == 'x')
            c = digits[engine() % 16];
        else if (c == 'y')
            c = "89ab"[engine() % 4];
    }
    return id;
}

} // namespace arb
