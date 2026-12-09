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
}
