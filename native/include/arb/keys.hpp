#pragma once
#include "arb/api.hpp"
#include <map>

namespace arb {
struct ApiKey {
    string api_key, api_secret, passphrase;
};

// Reads the operator's key file. Missing file means no keys. The file must be
// owned by the user with no group/other access, like an SSH private key.
std::map<string, ApiKey> load_api_keys();

// Masked description for display: venue, last four characters, passphrase presence.
Json describe_api_keys();
} // namespace arb
