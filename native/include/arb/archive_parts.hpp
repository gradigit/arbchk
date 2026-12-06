#pragma once

#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace arb {

inline constexpr std::size_t archive_record_limit = 8 * 1024 * 1024;

enum class ArchivePartKind { scalar, array, object };

struct ArchivePart {
    std::uint64_t size = 0, children = 0;
    ArchivePartKind kind = ArchivePartKind::scalar;
    bool indexed() const {
        return child_offset != 0;
    }

    // Offsets refer to the already-open snapshot or its fixed-name sidecar.
    std::uint64_t offset = 0, child_offset = 0, key_offset = 0, key_size = 0;
};

// Write canonical JSON and, when needed, its seek index inside the caller's
// private staging directory. Publish the directory after both files close.
void write_indexed_snapshot(const nlohmann::json &report, const std::filesystem::path &path);

class ArchiveParts {
  public:
    // The caller keeps snapshot_fd open. The index never names another file.
    static std::optional<ArchiveParts> open(const std::filesystem::path &path, int snapshot_fd);
    ~ArchiveParts();
    ArchiveParts(ArchiveParts &&other) noexcept;
    ArchiveParts(const ArchiveParts &) = delete;
    ArchiveParts &operator=(const ArchiveParts &) = delete;

    const ArchivePart &root() const {
        return root_;
    }
    const std::string &hash() const {
        return hash_;
    }
    std::optional<ArchivePart> child(const ArchivePart &part, std::uint64_t index) const;
    std::optional<ArchivePart> child(const ArchivePart &part, std::string_view key) const;
    std::optional<std::string> key(const ArchivePart &part, std::uint64_t index, std::size_t max_bytes) const;
    std::optional<nlohmann::json> read(const ArchivePart &part, std::size_t max_bytes) const;
    void verify() const;

  private:
    class Verifier;

    ArchiveParts(int fd, int snapshot_fd);
    ArchivePart entry(const ArchivePart &part, std::uint64_t index) const;
    void validate(const ArchivePart &part) const;

    int fd_, snapshot_fd_;
    std::uint64_t index_size_ = 0, snapshot_size_ = 0;
    std::array<std::uint64_t, 6> index_stamp_{}, snapshot_stamp_{};
    ArchivePart root_;
    std::string hash_;
};

} // namespace arb
