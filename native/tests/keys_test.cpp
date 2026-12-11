#include "arb/keys.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <sys/stat.h>

namespace {
namespace fs = std::filesystem;
using namespace arb;
void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}
struct Env {
    const char *name;
    std::optional<string> saved;
    Env(const char *key, const string &value) : name(key) {
        if (const char *previous = std::getenv(name))
            saved = previous;
        ::setenv(name, value.c_str(), 1);
    }
    ~Env() {
        if (saved)
            ::setenv(name, saved->c_str(), 1);
        else
            ::unsetenv(name);
    }
};
struct Scratch {
    fs::path path;
    Scratch() {
        std::random_device device;
        path = fs::temp_directory_path() / ("arb-keys-" + std::to_string(device()));
        fs::create_directories(path);
        require(fs::is_directory(path), "could not create key fixture directory");
    }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    fs::path write(const string &data, mode_t mode) const {
        const auto file = path / "keys.json";
        std::ofstream(file) << data;
        ::chmod(file.c_str(), mode);
        return file;
    }
};
} // namespace

void test_keys() {
    const Scratch scratch;
    const Env xdg("XDG_CONFIG_HOME", scratch.path.string());
    fs::create_directories(scratch.path / "arbchk");
    require(load_api_keys().empty(), "a missing key file was not treated as empty");

    auto write = [&](const string &data, mode_t mode) {
        const auto file = scratch.path / "arbchk/keys.json";
        std::ofstream(file) << data;
        ::chmod(file.c_str(), mode);
        return file;
    };

    write(R"({"bybit":{"api_key":"secretkey1234","api_secret":"shh"}})", 0644);
    bool refused = false;
    try {
        (void)load_api_keys();
    } catch (const std::runtime_error &) {
        refused = true;
    }
    require(refused, "a group/other-readable key file was accepted");

    write(R"({"bybit":{"api_key":"secretkey1234","api_secret":"shh"},"okx":{"api_key":"okxkey5678","api_secret":"s","passphrase":"p"}})", 0600);
    const auto keys = load_api_keys();
    require(keys.size() == 2 && keys.at("bybit").api_key == "secretkey1234" &&
                keys.at("okx").passphrase == "p",
            "valid keys were not loaded");
    const auto described = describe_api_keys();
    require(described.at("venues").at("bybit").at("api_key_last4") == "1234" &&
                described.at("venues").at("bybit").at("passphrase") == false &&
                described.at("venues").at("okx").at("passphrase") == true,
            "masked description changed");
    require(described.dump().find("secretkey1234") == string::npos, "the key was echoed in the description");

    write(R"({"bybit":{"api_key":"only"}})", 0600);
    refused = false;
    try {
        (void)load_api_keys();
    } catch (const std::runtime_error &) {
        refused = true;
    }
    require(refused, "an incomplete key entry was accepted");

    save_api_keys({{"bybit", {"k1", "s1", ""}}});
    struct stat saved {};
    require(::stat((scratch.path / "arbchk/keys.json").c_str(), &saved) == 0 && (saved.st_mode & 0777) == 0600,
            "saved key file is not 0600");
    require(load_api_keys().at("bybit").api_key == "k1", "saved key did not reload");
}
