#pragma once
#include "arb/api.hpp"
#include <filesystem>
#include <map>

namespace arb {
struct ApiKey {
    string api_key, api_secret, passphrase;
};

// $XDG_CONFIG_HOME/arbchk/keys.json or ~/.config/arbchk/keys.json.
std::filesystem::path api_key_path();

// Reads the operator's key file. Missing file means no keys. The file must be
// owned by the user with no group/other access, like an SSH private key.
std::map<string, ApiKey> load_api_keys();

// Writes the key file atomically with mode 0600 (directory 0700).
void save_api_keys(const std::map<string, ApiKey> &keys);

// Masked description for display: venue, last four characters, passphrase presence.
Json describe_api_keys();
} // namespace arb
