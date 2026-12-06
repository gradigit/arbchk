#include "arb/archive_parts.hpp"

#include <array>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <unistd.h>

namespace {

using Json = nlohmann::json;
namespace fs = std::filesystem;

void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

struct Scratch {
    Scratch() {
        auto pattern = (fs::temp_directory_path() / "arb-archive-parts-XXXXXX").string();
        if (!::mkdtemp(pattern.data()))
            throw std::runtime_error("could not create archive test directory");
        path = pattern;
    }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    fs::path path;
};

struct Descriptor {
    explicit Descriptor(const fs::path &path) : fd(::open(path.c_str(), O_RDWR | O_CLOEXEC)) {
        require(fd >= 0, "could not open test snapshot or index");
    }
    ~Descriptor() {
        ::close(fd);
    }
    const int fd;
};

template <class Operation> bool rejects(Operation operation) {
    try {
        operation();
    } catch (const std::runtime_error &) {
        return true;
    }
    return false;
}

std::string hash(std::string_view value) {
    std::uint64_t result = 14695981039346656037ull;
    for (unsigned char byte : value)
        result = (result ^ byte) * 1099511628211ull;
    std::ostringstream out;
    out << std::hex << std::setfill('0') << std::setw(16) << result;
    return out.str();
}

std::string read_file(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    require(in.good(), "could not read written archive");
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_word(int fd, std::uint64_t offset, std::uint64_t value) {
    std::array<char, 8> bytes;
    for (auto &byte : bytes) {
        byte = static_cast<char>(value & 0xff);
        value >>= 8;
    }
    require(::pwrite(fd, bytes.data(), bytes.size(), offset) == static_cast<ssize_t>(bytes.size()),
            "could not modify test index entry");
}

} // namespace

void test_archive_parts() {
    const Scratch scratch;
    const auto small = scratch.path / "small.json";
    const Json small_report = {{"small", {true, nullptr, "escaped\nstring", 1.25}}};
    arb::write_indexed_snapshot(small_report, small);
    const Descriptor small_fd(small);
    require(read_file(small) == small_report.dump() + '\n', "small snapshot bytes changed");
    require(!arb::ArchiveParts::open(small, small_fd.fd), "small snapshot created an unnecessary index");

    // An indexed object with multiple pages of both keys and entries. A deep
    // unrelated subtree must not prevent retrieval of shallow fields.
    const auto wide_path = scratch.path / "wide.json";
    {
        Json wide = {{"z_payload", std::string(arb::archive_record_limit, 'x')}};
        for (int i = 0; i < 20000; ++i)
            wide["venue_" + std::to_string(i)] = i;
        Json nested = 0;
        for (int i = 0; i < 72; ++i)
            nested = Json::array({std::move(nested)});
        wide["deep"] = std::move(nested);
        arb::write_indexed_snapshot(wide, wide_path);
    }
    const Descriptor wide_fd(wide_path);
    auto wide_index = arb::ArchiveParts::open(wide_path, wide_fd.fd);
    require(wide_index && wide_index->read(*wide_index->child(wide_index->root(), "venue_9999"), 16) == Json(9999),
            "wide archive key resolution failed");
    const auto raw = scratch.path / "snapshot.json";
    const auto index = scratch.path / "snapshot.json.parts";
    const Json small_route = {{"buy", "kraken"}, {"decimal", "1.0000"}};
    auto later_route = small_route;
    later_route["decimal"] = "3.0000";
    const std::string escaped_key = "escaped\n\t\\\"\x01한";
    const Json report = {
        {"asset", "BTC"},
        {"other_asset", "ETH"},
        {"route_research",
         {{"routes", Json::array({{{"huge", std::string(arb::archive_record_limit, 'x')},
                                   {"", "empty key"},
                                   {escaped_key, {true, false, nullptr, -1.25e-15}},
                                   {"~market/1", {{"decimal", "0.0100"}}}},
                                  small_route, later_route})}}},
    };
    arb::write_indexed_snapshot(report, raw);
    require(fs::file_size(raw) > arb::archive_record_limit, "did not exercise oversized input");
    require(fs::file_size(index) < 8192, "archive index copied raw payload bytes");
    const auto bytes = read_file(raw);
    require(bytes == report.dump() + '\n', "indexed snapshot bytes changed");

    const Descriptor fd(raw);
    const auto parts = arb::ArchiveParts::open(raw, fd.fd);
    require(parts.has_value() && parts->hash() == hash(bytes), "snapshot checksum scope changed");
    const auto &root = parts->root();
    require(root.kind == arb::ArchivePartKind::object && root.indexed() && root.size + 1 == bytes.size(),
            "index root is not a complete snapshot");
    require(parts->read(*parts->child(root, "asset"), 8) == Json("BTC"), "cannot drill into large root");
    const auto section = parts->child(root, "route_research");
    require(section.has_value() && section->indexed(), "large section has no index");
    const auto routes = parts->child(*section, "routes");
    require(routes.has_value() && routes->kind == arb::ArchivePartKind::array && routes->children == 3,
            "large array has no index");
    const auto first = parts->child(*routes, 0);
    require(first.has_value() && first->indexed() && !parts->read(*first, arb::archive_record_limit),
            "single oversized route must remain independently indexed");
    require(parts->key(*first, 0, 0) == "", "empty key was lost");
    require(parts->read(*parts->child(*first, ""), 32) == Json("empty key"), "empty key cannot be read");
    require(parts->key(*first, 1, 32) == escaped_key &&
                parts->read(*parts->child(*first, escaped_key), 64) == Json({true, false, nullptr, -1.25e-15}),
            "escaped or UTF-8 key validation changed the archive value");
    const auto market = parts->child(*first, "~market/1");
    require(market.has_value() && parts->read(*market, 64) == Json{{"decimal", "0.0100"}},
            "nested name or decimal changed");
    require(!parts->read(*market, 3) && !parts->child(*first, "missing") && !parts->child(*routes, 10) &&
                !parts->key(*first, 1, 1),
            "invalid child or read budget was accepted");
    require(parts->read(*parts->child(*routes, 1), 64) == small_route, "array paging skipped the next route");
    require(parts->read(*parts->child(*routes, 2), 64) == later_route, "array paging changed route order");
    parts->verify();

    const auto copy = scratch.path / "copied.json";
    fs::copy_file(raw, copy);
    fs::copy_file(index, scratch.path / "copied.json.parts");
    const Descriptor copied(copy);
    const auto relocated = arb::ArchiveParts::open(copy, copied.fd);
    require(relocated.has_value() && relocated->hash() == parts->hash(),
            "byte-identical copied archive could not be verified");
    const char changed = 'z';
    require(::pwrite(copied.fd, &changed, 1, 0) == 1, "could not modify copied fixture");
    require(rejects([&] { relocated->verify(); }) &&
                rejects([&] { (void)arb::ArchiveParts::open(copy, copied.fd); }),
            "mutated snapshot passed verification");

    const auto link = scratch.path / "linked.json";
    fs::copy_file(raw, link);
    fs::create_symlink(index, scratch.path / "linked.json.parts");
    const Descriptor linked(link);
    require(rejects([&] { (void)arb::ArchiveParts::open(link, linked.fd); }),
            "index sidecar links were followed");

    const Descriptor index_fd(index);
    const auto asset = *parts->child(root, "asset");
    const auto other_asset = *parts->child(root, "other_asset");
    const auto second = *parts->child(*routes, 1);
    const auto third = *parts->child(*routes, 2);
    const auto reject_index = [&] { return rejects([&] { (void)arb::ArchiveParts::open(raw, fd.fd); }); };
    const auto tamper_word = [&](std::uint64_t offset, std::uint64_t original, std::uint64_t forged) {
        write_word(index_fd.fd, offset, forged);
        const bool rejected = reject_index();
        write_word(index_fd.fd, offset, original);
        return rejected;
    };
    require(tamper_word(root.child_offset, asset.offset, other_asset.offset),
            "valid scalar span from another key passed index validation");
    require(::pwrite(index_fd.fd, &changed, 1, asset.key_offset) == 1, "could not forge an index key");
    const bool rejected_key = reject_index();
    require(::pwrite(index_fd.fd, "a", 1, asset.key_offset) == 1 && rejected_key,
            "wrong key passed index validation");
    constexpr std::uint64_t entry_size = 7 * 8;
    write_word(index_fd.fd, routes->child_offset + entry_size, third.offset);
    write_word(index_fd.fd, routes->child_offset + 2 * entry_size, second.offset);
    const bool rejected_order = reject_index();
    write_word(index_fd.fd, routes->child_offset + entry_size, second.offset);
    write_word(index_fd.fd, routes->child_offset + 2 * entry_size, third.offset);
    require(rejected_order, "reordered array values passed index validation");
    require(tamper_word(16, std::stoull(parts->hash(), nullptr, 16), 0),
            "matching archived snapshot stat allowed a forged locator hash");
    require(arb::ArchiveParts::open(raw, fd.fd).has_value(), "restored sidecar failed validation");

    require(::pwrite(index_fd.fd, &changed, 1, 0) == 1, "could not modify index fixture");
    require(rejects([&] { parts->verify(); }) && rejects([&] { (void)arb::ArchiveParts::open(raw, fd.fd); }),
            "invalid index passed verification");
}
