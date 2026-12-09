#include "arb/fee_profile.hpp"
#include "arb/pricing.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace arb {
namespace {
namespace fs = std::filesystem;
constexpr std::size_t profile_limit = 64 * 1024;

std::optional<fs::path> default_path() {
    if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg && fs::path(xdg).is_absolute())
        return fs::path(xdg) / "arbchk/fees.json";
    if (const char *home = std::getenv("HOME"); home && fs::path(home).is_absolute())
        return fs::path(home) / ".config/arbchk/fees.json";
    return {};
}

struct Descriptor {
    const int fd;
    ~Descriptor() {
        if (fd >= 0)
            ::close(fd);
    }
};

[[noreturn]] void profile_error(const fs::path &path, const string &reason) {
    throw std::runtime_error("fee profile " + path.string() + ": " + reason);
}

std::optional<string> read_profile(const fs::path &path, bool required) {
    const Descriptor file{::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC)};
    if (file.fd < 0) {
        const int error = errno;
        if (!required && error == ENOENT) {
            std::error_code ignored;
            if (!fs::is_symlink(fs::symlink_status(path, ignored)))
                return {};
        }
        profile_error(path, "cannot open: " + std::error_code(error, std::generic_category()).message());
    }

    struct stat info{};
    if (::fstat(file.fd, &info) < 0 || !S_ISREG(info.st_mode))
        profile_error(path, "expected a regular file");
    if (info.st_size > static_cast<off_t>(profile_limit))
        profile_error(path, "file exceeds 64 KiB");

    string data(profile_limit + 1, '\0');
    std::size_t used = 0;
    while (used < data.size()) {
        const auto count = ::read(file.fd, data.data() + used, data.size() - used);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            profile_error(path, "cannot read file");
        if (count == 0)
            break;
        used += static_cast<std::size_t>(count);
    }
    if (used > profile_limit)
        profile_error(path, "file exceeds 64 KiB");
    data.resize(used);
    return data;
}

Json parse_profile(const fs::path &path, const string &data) {
    try {
        return parse_wire(data);
    } catch (const Json::exception &) {
        profile_error(path, "malformed JSON");
    } catch (const std::invalid_argument &error) {
        profile_error(path, error.what());
    }
}

string read_rate(const fs::path &path, const string &field, const Json &input, bool allow_rebate = false) {
    try {
        const auto text = scalar(input);
        const auto rate = parse_decimal(text);
        if (allow_rebate ? (rate > -10000 && rate < 10000) : (rate >= 0 && rate < 10000))
            return text;
    } catch (const std::invalid_argument &) {
    }
    profile_error(path, field + (allow_rebate ? " must be a decimal above -10000 and below 10000 bps"
                                              : " must be a decimal >= 0 and < 10000 bps"));
}

bool valid_venue(const string &venue) {
    return !venue.empty() && venue.size() <= 64 &&
           venue.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") == string::npos;
}
} // namespace

std::optional<FeeProfile> load_fee_profile(const std::optional<std::filesystem::path> &explicit_path,
                                           std::span<const Adapter> known_adapters) {
    auto path = explicit_path ? explicit_path : default_path();
    if (!path)
        return {};
    if (path->empty())
        throw std::invalid_argument("fee profile path is empty");
    const auto data = read_profile(*path, explicit_path.has_value());
    if (!data)
        return {};

    const auto doc = parse_profile(*path, *data);
    if (!doc.is_object())
        profile_error(*path, "expected a JSON object");
    FeeProfile result{fs::absolute(*path), {}, {}, {}, {}};
    for (const auto &[key, value] : doc.items()) {
        if (key == "default_fee_bps") {
            result.default_fee_bps = read_rate(*path, key, value);
            continue;
        }
        if (key != "venue_fee_bps")
            profile_error(*path, "only default_fee_bps and venue_fee_bps are supported");
        if (!value.is_object())
            profile_error(*path, "venue_fee_bps must be an object");
        for (const auto &[venue, fee] : value.items()) {
            if (!valid_venue(venue))
                profile_error(*path, "invalid adapter ID in venue_fee_bps");
            if (!known_adapters.empty() &&
                std::ranges::none_of(known_adapters, [&](const Adapter &adapter) { return adapter.id == venue; }))
                profile_error(*path, "unknown adapter ID in venue_fee_bps: " + venue);
            if (!fee.is_object()) {
                result.venue_fee_bps.emplace(venue, read_rate(*path, "venue_fee_bps." + venue, fee));
                continue;
            }
            for (const auto &[field, setting] : fee.items()) {
                const auto name = "venue_fee_bps." + venue + "." + field;
                if (field == "taker_bps")
                    result.venue_fee_bps[venue] = read_rate(*path, name, setting);
                else if (field == "maker_bps")
                    result.venue_maker_fee_bps[venue] = read_rate(*path, name, setting, true);
                else if (field == "fee_currency") {
                    if (!setting.is_string() || (setting != "base" && setting != "quote"))
                        profile_error(*path, name + " must be base or quote");
                    result.venue_fee_currency[venue] = setting.get<string>();
                } else
                    profile_error(*path, "unsupported venue fee field: " + field);
            }
        }
    }
    return result;
}

Json apply_fee_profile(PricingOptions &pricing, const std::optional<FeeProfile> &profile) {
    Json default_source = pricing.fee_bps ? Json("cli") : Json(nullptr);
    Json venue_sources = Json::object();
    for (const auto &entry : pricing.venue_fee_bps)
        venue_sources[entry.first] = "cli";
    if (profile && !pricing.fee_bps) {
        if (profile->default_fee_bps) {
            pricing.fee_bps = profile->default_fee_bps;
            default_source = "profile";
        }
        for (const auto &[venue, fee] : profile->venue_fee_bps)
            if (pricing.venue_fee_bps.try_emplace(venue, fee).second)
                venue_sources[venue] = "profile";
        for (const auto &[venue, fee] : profile->venue_maker_fee_bps)
            if (pricing.venue_maker_fee_bps.try_emplace(venue, fee).second)
                venue_sources[venue] = "profile";
        for (const auto &[venue, currency] : profile->venue_fee_currency)
            pricing.venue_fee_currency.try_emplace(venue, currency);
    }
    return {{"profile_path", profile ? Json(profile->path.string()) : Json(nullptr)},
            {"default_source", std::move(default_source)},
            {"venue_sources", std::move(venue_sources)}};
}
} // namespace arb
