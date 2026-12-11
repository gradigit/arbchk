#include "arb/keys.hpp"

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace arb {
namespace {
namespace fs = std::filesystem;
constexpr std::size_t key_limit = 64 * 1024;

fs::path key_path() {
    if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg && fs::path(xdg).is_absolute())
        return fs::path(xdg) / "arbchk/keys.json";
    if (const char *home = std::getenv("HOME"); home && fs::path(home).is_absolute())
        return fs::path(home) / ".config/arbchk/keys.json";
    throw std::runtime_error("no configuration directory for API keys");
}


bool valid_venue(const string &venue) {
    return !venue.empty() && venue.size() <= 64 &&
           venue.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") == string::npos;
}

string read_file(const fs::path &path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        const int error = errno;
        if (error == ENOENT)
            return {};
        throw std::runtime_error("cannot open API key file " + path.string() + ": " +
                                 std::error_code(error, std::generic_category()).message());
    }
    struct stat info {};
    if (::fstat(fd, &info) < 0 || !S_ISREG(info.st_mode)) {
        ::close(fd);
        throw std::runtime_error("API key file must be a regular file: " + path.string());
    }
    if (info.st_uid != ::getuid() || (info.st_mode & (S_IRWXG | S_IRWXO)) != 0 || info.st_size > static_cast<off_t>(key_limit)) {
        ::close(fd);
        throw std::runtime_error("API key file must be owned by you, readable only by you (chmod 600), and under 64 KiB: " +
                                 path.string());
    }
    string data(static_cast<std::size_t>(info.st_size), '\0');
    std::size_t used = 0;
    while (used < data.size()) {
        const auto count = ::read(fd, data.data() + used, data.size() - used);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            ::close(fd);
            throw std::runtime_error("cannot read API key file: " + path.string());
        }
        used += static_cast<std::size_t>(count);
    }
    ::close(fd);
    return data;
}
} // namespace

fs::path api_key_path() {
    return key_path();
}

std::map<string, ApiKey> load_api_keys() {
    const auto path = key_path();
    const auto data = read_file(path);
    if (data.empty())
        return {};
    const auto document = parse_wire(data);
    if (!document.is_object())
        throw std::runtime_error("API key file must be a JSON object: " + path.string());
    std::map<string, ApiKey> keys;
    for (const auto &[venue, entry] : document.items()) {
        if (!valid_venue(venue) || !entry.is_object())
            throw std::runtime_error("invalid API key entry for a venue in " + path.string());
        ApiKey key;
        for (const auto &[field, value] : entry.items()) {
            if (!value.is_string() || value.get_ref<const string &>().empty())
                throw std::runtime_error("API key fields must be nonempty strings in " + path.string());
            if (field == "api_key")
                key.api_key = value.get<string>();
            else if (field == "api_secret")
                key.api_secret = value.get<string>();
            else if (field == "passphrase")
                key.passphrase = value.get<string>();
            else
                throw std::runtime_error("unsupported API key field in " + path.string());
        }
        if (key.api_key.empty() || key.api_secret.empty())
            throw std::runtime_error("API key entry needs api_key and api_secret in " + path.string());
        keys[venue] = std::move(key);
    }
    return keys;
}

void save_api_keys(const std::map<string, ApiKey> &keys) {
    const auto path = key_path();
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    if (error)
        throw std::runtime_error("cannot create API key directory: " + path.parent_path().string());
    fs::permissions(path.parent_path(), fs::perms::owner_all, fs::perm_options::replace, error);
    Json document = Json::object();
    for (const auto &[venue, key] : keys) {
        Json entry = {{"api_key", key.api_key}, {"api_secret", key.api_secret}};
        if (!key.passphrase.empty())
            entry["passphrase"] = key.passphrase;
        document[venue] = std::move(entry);
    }
    auto temporary = (path.parent_path() / (path.filename().string() + ".XXXXXX")).string();
    const int fd = ::mkstemp(temporary.data());
    if (fd < 0)
        throw std::runtime_error("cannot create API key file");
    const auto payload = document.dump(2) + "\n";
    std::size_t sent = 0;
    while (sent < payload.size()) {
        const auto count = ::write(fd, payload.data() + sent, payload.size() - sent);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            ::close(fd);
            ::unlink(temporary.c_str());
            throw std::runtime_error("cannot write API key file");
        }
        sent += static_cast<std::size_t>(count);
    }
    if (::fchmod(fd, 0600) < 0 || ::fsync(fd) < 0 || ::close(fd) < 0) {
        ::unlink(temporary.c_str());
        throw std::runtime_error("cannot sync API key file");
    }
    if (::rename(temporary.c_str(), path.c_str()) < 0) {
        ::unlink(temporary.c_str());
        throw std::runtime_error("cannot install API key file: " + path.string());
    }
}

Json describe_api_keys() {    const auto keys = load_api_keys();
    Json venues = Json::object();
    for (const auto &[venue, key] : keys) {
        const auto &id = key.api_key;
        venues[venue] = {{"api_key_last4", id.size() <= 4 ? string(id.size(), '*') : id.substr(id.size() - 4)},
                         {"passphrase", !key.passphrase.empty()}};
    }
    return {{"schema_version", 1}, {"path", key_path().string()}, {"venues", std::move(venues)}};
}

} // namespace arb
