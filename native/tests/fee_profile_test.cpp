#include "arb/fee_profile.hpp"
#include "arb/pricing.hpp"

#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
using namespace arb;

void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

struct Scratch {
    fs::path path;

    Scratch() {
        auto pattern = (fs::temp_directory_path() / "arb-fee-profile-XXXXXX").string();
        require(::mkdtemp(pattern.data()) != nullptr, "could not create fee profile fixture directory");
        path = pattern;
    }

    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

struct Env {
    const char *name;
    std::optional<string> saved;

    Env(const char *key, const string &value) : name(key) {
        if (const char *previous = std::getenv(name))
            saved = previous;
        require(::setenv(name, value.c_str(), 1) == 0, "could not set fee profile fixture environment");
    }

    ~Env() {
        if (saved)
            ::setenv(name, saved->c_str(), 1);
        else
            ::unsetenv(name);
    }
};

void write_profile(const fs::path &path, std::string_view data) {
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file << data;
    file.close();
    require(file.good(), "could not write fee profile fixture");
}

template <class Operation> void rejected(Operation operation, std::string_view diagnostic) {
    try {
        operation();
    } catch (const std::runtime_error &error) {
        const std::string_view message(error.what());
        require(message.starts_with("fee profile ") && message.find(diagnostic) != string::npos,
                "fee profile error did not identify the problem");
        return;
    }
    throw std::runtime_error("invalid fee profile was accepted");
}
} // namespace

void test_fee_profile() {
    const Scratch scratch;
    const Env home("HOME", (scratch.path / "home").string());
    const Env xdg("XDG_CONFIG_HOME", (scratch.path / "xdg").string());
    const auto fallback = scratch.path / "home/.config/arbchk/fees.json";
    const auto from_xdg = scratch.path / "xdg/arbchk/fees.json";
    const auto explicit_path = scratch.path / "explicit.json";
    const std::vector<Adapter> adapters{{"upbit", {}, {}, {}, {}, {}}, {"okx", {}, {}, {}, {}, {}}};

    require(!load_fee_profile(), "missing default profile assigned fees");
    PricingOptions unspecified;
    const auto unavailable = apply_fee_profile(unspecified, {});
    require(!resolve_fee(unspecified, "upbit") && unavailable.at("profile_path").is_null() &&
                unavailable.at("default_source").is_null() && unavailable.at("venue_sources").is_object() &&
                unavailable.at("venue_sources").empty(),
            "missing profile lost unknown fee provenance");

    write_profile(fallback, R"({"default_fee_bps":"21"})");
    require(!load_fee_profile(), "absolute XDG config fell back to HOME");
    {
        const Env relative_xdg("XDG_CONFIG_HOME", "relative");
        const auto loaded = load_fee_profile();
        require(loaded && loaded->path == fallback && loaded->default_fee_bps == "21",
                "relative XDG config did not fall back to HOME");
    }

    write_profile(from_xdg, R"({"default_fee_bps":10.25,"venue_fee_bps":{"okx":1e-3,"upbit":"5"}})");
    const auto loaded = load_fee_profile({}, adapters);
    require(loaded && loaded->path == from_xdg && loaded->default_fee_bps == "10.25" &&
                loaded->venue_fee_bps.at("okx") == "1e-3",
            "profile failed to retain exact decimal inputs");

    PricingOptions per_venue;
    per_venue.venue_fee_bps.emplace("upbit", "0");
    const auto merged = apply_fee_profile(per_venue, loaded);
    require(resolve_fee(per_venue, "okx") == parse_decimal("1e-7") && resolve_fee(per_venue, "upbit") == 0 &&
                resolve_fee(per_venue, "other") == parse_decimal("0.001025") &&
                merged.at("profile_path") == from_xdg.string() && merged.at("default_source") == "profile" &&
                merged.at("venue_sources") == Json{{"okx", "profile"}, {"upbit", "cli"}},
            "CLI override, profile venue and profile default precedence or provenance changed");

    PricingOptions cli_default;
    cli_default.fee_bps = "0";
    cli_default.venue_fee_bps.emplace("upbit", "10");
    const auto cli = apply_fee_profile(cli_default, loaded);
    require(resolve_fee(cli_default, "okx") == 0 && resolve_fee(cli_default, "upbit") == parse_decimal("0.001") &&
                cli.at("default_source") == "cli" && cli.at("venue_sources") == Json{{"upbit", "cli"}},
            "explicit CLI fees did not take precedence over profile fees");

    rejected([&] { load_fee_profile(explicit_path, adapters); }, "cannot open");
    write_profile(explicit_path, R"({"venue_fee_bps":{"okx":0}})");
    const auto explicit_profile = load_fee_profile(explicit_path, adapters);
    PricingOptions partial;
    apply_fee_profile(partial, explicit_profile);
    require(explicit_profile && explicit_profile->path == explicit_path && resolve_fee(partial, "okx") == 0 &&
                !resolve_fee(partial, "upbit"),
            "explicit partial profile inherited or imposed a default fee");

    write_profile(explicit_path,
                  R"({"venue_fee_bps":{"okx":{"taker_bps":"2","maker_bps":-0.5,"fee_currency":"base"}}})");
    const auto tiered = load_fee_profile(explicit_path, adapters);
    PricingOptions tiered_pricing;
    apply_fee_profile(tiered_pricing, tiered);
    require(tiered && tiered->venue_fee_bps.at("okx") == "2" &&
                tiered->venue_maker_fee_bps.at("okx") == "-0.5" &&
                tiered->venue_fee_currency.at("okx") == "base" &&
                tiered_pricing.venue_fee_currency.at("okx") == "base",
            "venue fee object form was lost");
    write_profile(explicit_path, R"({"venue_fee_bps":{"okx":{"fee_currency":"ether"}}})");
    rejected([&] { load_fee_profile(explicit_path, adapters); }, "must be base or quote");

    write_profile(
        explicit_path,
        R"({"venue_fee_bps":{"okx":{"taker_bps":"2","groups":{"A":{"taker_bps":"4","maker_bps":"1"},"B":{"taker_bps":"8","fee_currency":"base"}}}}})");
    const auto grouped = load_fee_profile(explicit_path, adapters);
    PricingOptions group_a;
    const auto group_a_report = apply_fee_profile(group_a, grouped, {{"okx", "A"}});
    require(group_a.venue_fee_bps.at("okx") == "4" && group_a.venue_maker_fee_bps.at("okx") == "1" &&
                group_a_report.at("venue_sources").at("okx") == "profile:group:A",
            "fee group A was not applied");
    PricingOptions group_b;
    apply_fee_profile(group_b, grouped, {{"okx", "B"}});
    require(group_b.venue_fee_bps.at("okx") == "8" && group_b.venue_fee_currency.at("okx") == "base",
            "fee group B was not applied");
    PricingOptions group_cli;
    group_cli.venue_fee_bps["okx"] = "9";
    apply_fee_profile(group_cli, grouped, {{"okx", "A"}});
    require(group_cli.venue_fee_bps.at("okx") == "9", "a group overrode a CLI fee");
    bool unknown_group = false;
    try {
        PricingOptions bad_group;
        apply_fee_profile(bad_group, grouped, {{"okx", "C"}});
    } catch (const std::runtime_error &) {
        unknown_group = true;
    }
    require(unknown_group, "an unknown fee group was accepted");

    const std::pair<std::string_view, std::string_view> invalid[] = {        {"", "malformed JSON"},
        {"[15]", "expected a JSON object"},
        {R"({"default_fee_bps":3,"default_fee_bps":5})", "duplicate JSON key"},
        {R"({"venue_fee_bps":{"okx":0,"okx":1}})", "duplicate JSON key"},
        {R"({"default_fee_bps":-0.1})", "default_fee_bps must be a decimal"},
        {R"({"default_fee_bps":"10000"})", "default_fee_bps must be a decimal"},
        {R"({"default_fee_bps":true})", "default_fee_bps must be a decimal"},
        {R"({"default_fee_bps":null})", "default_fee_bps must be a decimal"},
        {R"({"venue_fee_bps":{"okx":"ten"}})", "venue_fee_bps.okx must be a decimal"},
        {R"({"venue_fee_bps":[]})", "venue_fee_bps must be an object"},
        {R"({"venue_fee_bps":{"":0}})", "invalid adapter ID"},
        {R"({"venue_fee_bps":{"okxx":0}})", "unknown adapter ID in venue_fee_bps: okxx"},
        {R"({"default_fee":10})", "only default_fee_bps and venue_fee_bps"},
    };
    for (const auto &[data, diagnostic] : invalid) {
        write_profile(explicit_path, data);
        rejected([&] { load_fee_profile(explicit_path, adapters); }, diagnostic);
    }
    write_profile(explicit_path, string(64 * 1024 + 1, ' '));
    rejected([&] { load_fee_profile(explicit_path); }, "file exceeds 64 KiB");
    rejected([&] { load_fee_profile(scratch.path); }, "expected a regular file");
    const auto pipe = scratch.path / "fee-pipe";
    require(::mkfifo(pipe.c_str(), 0600) == 0, "could not create FIFO fee profile fixture");
    rejected([&] { load_fee_profile(pipe); }, "expected a regular file");

    write_profile(from_xdg, R"({"default_fee_bps":"-1"})");
    rejected([&] { load_fee_profile(); }, "default_fee_bps must be a decimal");
    fs::remove(from_xdg);
    fs::create_symlink(explicit_path, from_xdg);
    write_profile(explicit_path, R"({"default_fee_bps":2})");
    const auto linked = load_fee_profile();
    require(linked && linked->default_fee_bps == "2", "regular symlink profile could not be loaded");
    fs::remove(explicit_path);
    rejected([&] { load_fee_profile(); }, "cannot open");
}
