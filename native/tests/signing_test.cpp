#include "arb/signing.hpp"

#include <stdexcept>

namespace {
using namespace arb;
void require(bool condition, const char *reason) {
    if (!condition)
        throw std::runtime_error(reason);
}
} // namespace

void test_signing() {
    const ApiKey key{"key", "secret", ""};
    const auto lines = bybit_headers(key, "", 1700000000000);
    require(lines.size() == 4 && lines[0] == "X-BAPI-API-KEY: key" && lines[1] == "X-BAPI-TIMESTAMP: 1700000000000" &&
                lines[2] == "X-BAPI-RECV-WINDOW: 5000",
            "bybit headers changed");
    // Independently: printf '1700000000000key5000' | openssl dgst -sha256 -hmac secret
    require(lines[3] == "X-BAPI-SIGN: 409b3edd049b76dda5f93952b22658a4ccbd498ce7934755f12cb9249b80777a",
            "bybit signature changed");
    for (const auto &line : lines)
        require(line.find("secret") == string::npos, "the secret leaked into a header");
    // OKX: base64(HMAC-SHA256(timestamp + method + path + body)) at 2020-12-08T09:08:57.715Z.
    const auto okx = okx_headers(ApiKey{"key", "secret", "phrase"}, 1607418537715, "/api/v5/asset/currencies");
    require(okx.size() == 4 && okx[2] == "OK-ACCESS-TIMESTAMP: 2020-12-08T09:08:57.715Z" &&
                okx[1] == "OK-ACCESS-SIGN: FyRode1NrLhKgCNfBWE9InL26DGHNdQzebHbyMr/RoM=" &&
                okx[3] == "OK-ACCESS-PASSPHRASE: phrase",
            "okx signature changed");
    // MEXC: hex HMAC-SHA256 over the query including timestamp and recvWindow.
    require(mexc_signed_query(ApiKey{"key", "secret", ""}, "", 1700000000000) ==
                "timestamp=1700000000000&recvWindow=5000&signature="
                "52713c242e41357b33f1eeba15ca7207838d2487182ac9873a8d305ae59b0d8b",
            "mexc signature changed");
    require(mexc_headers(ApiKey{"key", "secret", ""}) == std::vector<string>{"X-MEXC-APIKEY: key"},
            "mexc header changed");
    // Upbit: JWT HS512, independently computed for the fixed nonce.
    const auto upbit = upbit_headers(ApiKey{"key", "secret", ""}, "b2f1e3f8-2dc1-4d6f-a838-c74c49b0e39a");
    require(upbit.size() == 1 &&
                upbit[0] == "Authorization: Bearer "
                            "eyJhbGciOiJIUzUxMiIsInR5cCI6IkpXVCJ9.eyJhY2Nlc3Nfa2V5Ijoia2V5Iiwibm9uY2UiOiJiMmYxZTNmOC0yZ"
                            "GMxLTRkNmYtYTgzOC1jNzRjNDliMGUzOWEifQ.nlBxvjOcrrH-4aJSluB5avL7rgEDWZkr4-IZGufYxJmXlgmpwcQjVv0a"
                            "KVq_Yck7H3oueVGlVFsbDZ2bRdvYZQ",
            "upbit jwt changed");
    const auto nonce = uuid();
    require(nonce.size() == 36 && nonce[8] == '-' && nonce[13] == '-' && nonce[18] == '-' && nonce[23] == '-' &&
                nonce != uuid(),
            "uuid changed");
    // Crypto.com: hex HMAC-SHA256 over method + id + api_key + flat params + nonce.
    const auto request = cryptocom_request(ApiKey{"key", "secret", ""}, "private/get-currency-networks", 1,
                                           Json::object(), 1700000000000);
    require(request.at("sig") == "41afeced8f42f73077fa1c899c6ceef60c4b363dc23b9c35b9cdf4d709316af1" &&
                request.at("api_key") == "key" && request.at("nonce") == 1700000000000,
            "cryptocom signature changed");
    // Phemex: HMAC over path + query + expiry, keyed with the base64url-decoded secret.
    const auto phemex = phemex_headers(ApiKey{"key", "c2VjcmV0", ""}, "/accounts/accountPositions", "currency=BTC", "",
                                      1575735514);
    require(phemex.size() == 3 &&
                phemex[2] == "x-phemex-request-signature: "
                             "f5e41a7c4437e224ab95b114bc60a0d7b6ca9a2e1ed06ca23a1f905968280125",
            "phemex signature changed");
}
