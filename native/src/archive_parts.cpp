#include "arb/archive_parts.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <streambuf>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace arb {
namespace {

using Json = nlohmann::json;
using Size = std::uint64_t;
constexpr std::array<char, 8> magic{'A', 'R', 'B', 'P', 'A', 'R', 'T', '1'};
constexpr unsigned max_archive_depth = 128;
constexpr Size word_size = sizeof(Size);
constexpr Size entry_size = 7 * word_size;
using Stamp = std::array<Size, 6>;
// Little-endian header: marker, snapshot length, snapshot hash, stat stamp,
// and root entry. Each indexed parent holds contiguous direct-child entries
// followed by its object keys. Entries refer only to the two open descriptors.
constexpr Size metadata_size = (2 + std::tuple_size_v<Stamp>) * word_size;
constexpr Size header_size = magic.size() + metadata_size + entry_size;
constexpr Size fnv_basis = 14695981039346656037ull;
constexpr Size fnv_prime = 1099511628211ull;

std::filesystem::path index_path(const std::filesystem::path &snapshot) {
    auto path = snapshot;
    path += ".parts";
    return path;
}

[[noreturn]] void invalid_index() {
    throw std::runtime_error("invalid archive snapshot index");
}

struct Descriptor {
    int fd;
    ~Descriptor() {
        if (fd >= 0)
            ::close(fd);
    }
};

struct stat regular_stat(int fd) {
    struct stat info{};
    if (::fstat(fd, &info) < 0 || !S_ISREG(info.st_mode) || info.st_size < 0)
        invalid_index();
    return info;
}

Stamp stamp(const struct stat &info) {
#if defined(__APPLE__)
    const auto modified = info.st_mtimespec, changed = info.st_ctimespec;
#else
    const auto modified = info.st_mtim, changed = info.st_ctim;
#endif
    return {static_cast<Size>(info.st_dev),     static_cast<Size>(info.st_ino),
            static_cast<Size>(modified.tv_sec), static_cast<Size>(modified.tv_nsec),
            static_cast<Size>(changed.tv_sec),  static_cast<Size>(changed.tv_nsec)};
}

void read_at(int fd, char *dest, std::size_t count, Size offset) {
    while (count) {
        const auto n = ::pread(fd, dest, count, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            invalid_index();
        const auto done = static_cast<std::size_t>(n);
        dest += done;
        count -= done;
        offset += done;
    }
}

Size extend_hash(Size hash, std::string_view bytes) {
    for (unsigned char byte : bytes)
        hash = (hash ^ byte) * fnv_prime;
    return hash;
}

Size file_hash(int fd, Size bytes) {
    Size hash = fnv_basis;
    std::array<char, 64 * 1024> buffer;
    for (Size offset = 0; offset < bytes;) {
        const auto count = std::min<Size>(buffer.size(), bytes - offset);
        read_at(fd, buffer.data(), count, offset);
        hash = extend_hash(hash, {buffer.data(), static_cast<std::size_t>(count)});
        offset += count;
    }
    return hash;
}

std::string hash_text(Size hash) {
    char buffer[16];
    const auto end = std::to_chars(buffer, buffer + sizeof buffer, hash, 16).ptr;
    return std::string(buffer + sizeof buffer - end, '0') + std::string(buffer, end);
}

void word(std::ostream &out, Size value) {
    std::array<char, word_size> bytes;
    for (auto &byte : bytes) {
        byte = static_cast<char>(value & 0xff);
        value >>= 8;
    }
    out.write(bytes.data(), bytes.size());
}

Size word(const char *bytes) {
    Size value = 0;
    for (Size i = 0; i < word_size; ++i)
        value |= static_cast<Size>(static_cast<unsigned char>(bytes[i])) << (8 * i);
    return value;
}

void encode(std::ostream &out, const ArchivePart &part) {
    for (const auto value : {part.offset, part.size, static_cast<Size>(part.kind), part.children,
                             part.child_offset, part.key_offset, part.key_size})
        word(out, value);
}

ArchivePart decode(const char *bytes) {
    ArchivePart part;
    part.offset = word(bytes);
    part.size = word(bytes + word_size);
    const auto kind = word(bytes + 2 * word_size);
    if (kind > static_cast<Size>(ArchivePartKind::object))
        invalid_index();
    part.kind = static_cast<ArchivePartKind>(kind);
    part.children = word(bytes + 3 * word_size);
    part.child_offset = word(bytes + 4 * word_size);
    part.key_offset = word(bytes + 5 * word_size);
    part.key_size = word(bytes + 6 * word_size);
    return part;
}

class FileWindow {
  public:
    FileWindow(int fd, Size size) : fd_(fd), size_(size) {}

    std::string_view at(Size offset) {
        if (offset >= size_)
            return {};
        if (offset < begin_ || offset - begin_ >= used_) {
            begin_ = offset - offset % buffer_.size();
            used_ = std::min<Size>(buffer_.size(), size_ - begin_);
            read_at(fd_, buffer_.data(), used_, begin_);
        }
        const auto within = offset - begin_;
        return {buffer_.data() + within, static_cast<std::size_t>(used_ - within)};
    }

  private:
    int fd_;
    Size size_, begin_ = 0, used_ = 0;
    std::array<char, 64 * 1024> buffer_;
};

class SnapshotCursor {
  public:
    SnapshotCursor(int fd, Size size) : file_(fd, size) {}

    Size position() const { return position_; }
    Size hash() const { return hash_; }

    std::string_view available() {
        if (remaining_.empty()) {
            remaining_ = file_.at(position_);
            hash_ = extend_hash(hash_, remaining_);
        }
        return remaining_;
    }

    void advance(std::size_t count) {
        remaining_.remove_prefix(count);
        position_ += count;
    }

    unsigned char peek() {
        const auto bytes = available();
        return bytes.empty() ? 0 : static_cast<unsigned char>(bytes.front());
    }

    bool consume(unsigned char byte) {
        if (peek() != byte)
            return false;
        advance(1);
        return true;
    }

    unsigned char take() {
        const auto bytes = available();
        if (bytes.empty())
            invalid_index();
        const auto byte = static_cast<unsigned char>(bytes.front());
        advance(1);
        return byte;
    }

    void expect(unsigned char byte) {
        if (!consume(byte))
            invalid_index();
    }

  private:
    FileWindow file_;
    Size position_ = 0, hash_ = fnv_basis;
    std::string_view remaining_;
};

class SnapshotBuffer : public std::streambuf {
  public:
    explicit SnapshotBuffer(std::streambuf *sink) : sink_(sink) {}
    Size bytes = 0;
    Size hash = fnv_basis;

  protected:
    std::streamsize xsputn(const char *source, std::streamsize count) override {
        const auto written = sink_->sputn(source, count);
        bytes += written;
        hash = extend_hash(hash, {source, static_cast<std::size_t>(written)});
        return written;
    }
    int_type overflow(int_type value) override {
        if (traits_type::eq_int_type(value, traits_type::eof()))
            return traits_type::not_eof(value);
        const auto byte = traits_type::to_char_type(value);
        return xsputn(&byte, 1) == 1 ? value : traits_type::eof();
    }

  private:
    std::streambuf *sink_;
};

class Writer {
  public:
    explicit Writer(const std::filesystem::path &path)
        : path_(path), buffer_(snapshot_.rdbuf()), out_(&buffer_) {
        snapshot_.exceptions(std::ios::badbit | std::ios::failbit);
        snapshot_.open(path, std::ios::binary);
        out_.exceptions(std::ios::badbit | std::ios::failbit);
        index_.exceptions(std::ios::badbit | std::ios::failbit);
    }

    void write(const Json &report) {
        auto root = node(report);
        out_.put('\n');
        snapshot_.close();
        if (buffer_.bytes <= archive_record_limit)
            return;
        const Descriptor fd{::open(path_.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC)};
        const auto info = regular_stat(fd.fd);
        ensure_index();
        index_.seekp(0);
        index_.write(magic.data(), magic.size());
        for (const auto value : {buffer_.bytes, buffer_.hash})
            word(index_, value);
        for (const auto value : stamp(info))
            word(index_, value);
        encode(index_, root);
        index_.close();
    }

  private:
    struct Child {
        ArchivePart part;
        std::string_view key;
    };

    void ensure_index() {
        if (index_.is_open())
            return;
        index_.open(index_path(path_), std::ios::binary);
        const std::array<char, header_size> placeholder{};
        index_.write(placeholder.data(), placeholder.size());
    }

    ArchivePart node(const Json &value, unsigned depth = 0) {
        if (depth > max_archive_depth)
            throw std::runtime_error("archive nesting limit exceeded");
        ArchivePart part;
        part.offset = buffer_.bytes;
        if (!value.is_object() && !value.is_array()) {
            out_ << value;
            part.size = buffer_.bytes - part.offset;
            return part;
        }
        const bool object = value.is_object();
        part.kind = object ? ArchivePartKind::object : ArchivePartKind::array;
        part.children = value.size();
        std::vector<Child> children;
        children.reserve(value.size());
        out_.put(object ? '{' : '[');
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (it != value.begin())
                out_.put(',');
            std::string_view key;
            if (object) {
                key = it.key();
                out_ << Json(key);
                out_.put(':');
            }
            children.push_back({node(*it, depth + 1), key});
        }
        out_.put(object ? '}' : ']');
        part.size = buffer_.bytes - part.offset;
        if (part.size > archive_record_limit && !children.empty())
            write_children(part, children);
        return part;
    }

    void write_children(ArchivePart &part, std::vector<Child> &children) {
        ensure_index();
        part.child_offset = static_cast<Size>(index_.tellp());
        auto key_offset = part.child_offset + children.size() * entry_size;
        for (auto &[entry, key] : children) {
            if (part.kind == ArchivePartKind::object) {
                entry.key_offset = key_offset;
                entry.key_size = key.size();
                key_offset += key.size();
            }
            encode(index_, entry);
        }
        for (const auto &child : children)
            if (!child.key.empty())
                index_.write(child.key.data(), child.key.size());
    }

    const std::filesystem::path &path_;
    std::ofstream snapshot_, index_;
    SnapshotBuffer buffer_;
    std::ostream out_;
};

} // namespace

// A sidecar is an acceleration structure. Walk the canonical snapshot in order
// and require every entry to match the value at that position in the JSON tree.
// Even oversized strings and objects use fixed-size windows during validation.
class ArchiveParts::Verifier {
  public:
    explicit Verifier(const ArchiveParts &parts)
        : parts_(parts), snapshot_(parts.snapshot_fd_, parts.snapshot_size_), entries_(parts.fd_, parts.index_size_),
          keys_(parts.fd_, parts.index_size_),
          previous_keys_(parts.fd_, parts.index_size_) {}

    Size run() {
        node(&parts_.root_, 0);
        snapshot_.expect('\n');
        if (snapshot_.position() != parts_.snapshot_size_ || next_entries_ != parts_.index_size_)
            invalid_index();
        return snapshot_.hash();
    }

  private:
    ArchivePart entry(Size offset) {
        std::array<char, entry_size> bytes;
        for (std::size_t copied = 0; copied < bytes.size();) {
            const auto data = entries_.at(offset + copied).substr(0, bytes.size() - copied);
            if (data.empty())
                invalid_index();
            std::copy(data.begin(), data.end(), bytes.begin() + copied);
            copied += data.size();
        }
        auto part = decode(bytes.data());
        parts_.validate(part);
        return part;
    }

    void compare_key(const ArchivePart *key, Size &matched, std::string_view bytes) {
        if (!key)
            return;
        if (bytes.size() > key->key_size - matched)
            invalid_index();
        while (!bytes.empty()) {
            const auto expected = keys_.at(key->key_offset + matched).substr(0, bytes.size());
            if (expected.empty() || !bytes.starts_with(expected))
                invalid_index();
            bytes.remove_prefix(expected.size());
            matched += expected.size();
        }
    }

    bool ordered_keys(const ArchivePart &previous, const ArchivePart &next) {
        const auto overlap = std::min(previous.key_size, next.key_size);
        for (Size offset = 0; offset < overlap;) {
            auto left = previous_keys_.at(previous.key_offset + offset);
            auto right = keys_.at(next.key_offset + offset);
            const auto count = std::min<Size>({left.size(), right.size(), overlap - offset});
            const auto order = left.substr(0, count).compare(right.substr(0, count));
            if (order != 0)
                return order < 0;
            offset += count;
        }
        return previous.key_size < next.key_size;
    }

    static unsigned char hex(unsigned char byte) {
        if (byte >= '0' && byte <= '9')
            return byte - '0';
        if (byte >= 'a' && byte <= 'f')
            return byte - 'a' + 10;
        invalid_index();
    }

    char escape() {
        switch (const auto byte = snapshot_.take()) {
        case '"': case '\\': return static_cast<char>(byte);
        case 'b': return '\b';
        case 'f': return '\f';
        case 'n': return '\n';
        case 'r': return '\r';
        case 't': return '\t';
        case 'u': {
            // The compact writer only escapes control characters as \u00xx.
            snapshot_.expect('0');
            snapshot_.expect('0');
            const auto high = hex(snapshot_.take());
            const auto low = hex(snapshot_.take());
            if (high > 1)
                invalid_index();
            return static_cast<char>(high * 16 + low);
        }
        default: invalid_index();
        }
    }

    void utf8(unsigned char lead, const ArchivePart *key, Size &matched) {
        if (lead < 0xc2 || lead > 0xf4)
            invalid_index();
        const std::size_t length = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
        std::array<char, 4> bytes{static_cast<char>(lead)};
        for (std::size_t i = 1; i < length; ++i) {
            const auto byte = snapshot_.take();
            if (byte < 0x80 || byte > 0xbf ||
                (i == 1 && ((lead == 0xe0 && byte < 0xa0) || (lead == 0xed && byte > 0x9f) ||
                            (lead == 0xf0 && byte < 0x90) || (lead == 0xf4 && byte > 0x8f))))
                invalid_index();
            bytes[i] = static_cast<char>(byte);
        }
        compare_key(key, matched, {bytes.data(), length});
    }

    void string(const ArchivePart *key = nullptr) {
        snapshot_.expect('"');
        Size matched = 0;
        for (;;) {
            const auto bytes = snapshot_.available();
            if (bytes.empty())
                invalid_index();
            const auto escape_or_end = std::find_if(bytes.begin(), bytes.end(), [](unsigned char byte) {
                return byte == '"' || byte == '\\' || byte < 0x20 || byte >= 0x80;
            });
            const auto count = static_cast<std::size_t>(escape_or_end - bytes.begin());
            compare_key(key, matched, bytes.substr(0, count));
            snapshot_.advance(count);
            if (escape_or_end == bytes.end())
                continue;
            const auto byte = snapshot_.take();
            if (byte == '"')
                break;
            if (byte >= 0x80) {
                utf8(byte, key, matched);
            } else if (byte == '\\') {
                const auto decoded = escape();
                compare_key(key, matched, {&decoded, 1});
            } else {
                invalid_index();
            }
        }
        if (key && matched != key->key_size)
            invalid_index();
    }

    static bool digit(unsigned char byte) { return byte >= '0' && byte <= '9'; }

    void digits() {
        if (!digit(snapshot_.take()))
            invalid_index();
        while (digit(snapshot_.peek()))
            snapshot_.advance(1);
    }

    void scalar() {
        std::string_view literal;
        switch (snapshot_.peek()) {
        case '"': string(); return;
        case 't': literal = "true"; break;
        case 'f': literal = "false"; break;
        case 'n': literal = "null"; break;
        default:
            snapshot_.consume('-');
            if (!snapshot_.consume('0'))
                digits();
            if (snapshot_.consume('.'))
                digits();
            if (snapshot_.consume('e') || snapshot_.consume('E')) {
                if (!snapshot_.consume('+'))
                    snapshot_.consume('-');
                digits();
            }
            return;
        }
        for (const auto byte : literal)
            snapshot_.expect(byte);
    }

    Size container(const ArchivePart *part, bool object, unsigned depth) {
        const auto end = object ? '}' : ']';
        if (snapshot_.consume(end))
            return 0;
        // The writer emits children of nested containers before this table.
        // Object keys immediately follow the table in the same order as the JSON.
        const bool indexed = part && part->indexed();
        auto key_offset = indexed ? part->child_offset + part->children * entry_size : 0;
        Size count = 0;
        std::optional<ArchivePart> previous;
        do {
            std::optional<ArchivePart> child;
            if (indexed) {
                if (count >= part->children)
                    invalid_index();
                child = entry(part->child_offset + count * entry_size);
                if (child->key_offset != (object ? key_offset : 0))
                    invalid_index();
                key_offset += child->key_size;
            }
            if (object) {
                string(child ? &*child : nullptr);
                if (previous && !ordered_keys(*previous, *child))
                    invalid_index();
                previous = child;
                snapshot_.expect(':');
            }
            node(child ? &*child : nullptr, depth + 1);
            ++count;
        } while (snapshot_.consume(','));
        snapshot_.expect(end);
        if (indexed) {
            if (part->child_offset != next_entries_)
                invalid_index();
            next_entries_ = key_offset;
        }
        return count;
    }

    void node(const ArchivePart *part, unsigned depth) {
        const auto start = snapshot_.position();
        if (depth > max_archive_depth || (part && part->offset != start))
            invalid_index();
        auto kind = ArchivePartKind::scalar;
        Size count = 0;
        if (snapshot_.consume('{')) {
            kind = ArchivePartKind::object;
            count = container(part, true, depth);
        } else if (snapshot_.consume('[')) {
            kind = ArchivePartKind::array;
            count = container(part, false, depth);
        } else {
            scalar();
        }
        const auto size = snapshot_.position() - start;
        if (part && (part->kind != kind || part->size != size || part->children != count ||
                     part->indexed() != (count != 0 && size > archive_record_limit)))
            invalid_index();
    }

    const ArchiveParts &parts_;
    SnapshotCursor snapshot_;
    // Keep the entry table and its key strings in separate read windows for wide objects.
    FileWindow entries_, keys_, previous_keys_;
    Size next_entries_ = header_size;
};

void write_indexed_snapshot(const Json &report, const std::filesystem::path &path) {
    Writer(path).write(report);
}

ArchiveParts::ArchiveParts(int fd, int snapshot_fd) : fd_(fd), snapshot_fd_(snapshot_fd) {}

ArchiveParts::ArchiveParts(ArchiveParts &&other) noexcept
    : fd_(std::exchange(other.fd_, -1)), snapshot_fd_(other.snapshot_fd_), index_size_(other.index_size_),
      snapshot_size_(other.snapshot_size_), index_stamp_(other.index_stamp_),
      snapshot_stamp_(other.snapshot_stamp_), root_(other.root_), hash_(std::move(other.hash_)) {}

ArchiveParts::~ArchiveParts() {
    if (fd_ >= 0)
        ::close(fd_);
}

std::optional<ArchiveParts> ArchiveParts::open(const std::filesystem::path &path, int snapshot_fd) {
    const auto fd = ::open(index_path(path).c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT)
            return std::nullopt;
        throw std::system_error(errno, std::generic_category(), "open archive snapshot index");
    }
    ArchiveParts parts(fd, snapshot_fd);
    const auto index = regular_stat(fd);
    const auto snapshot = regular_stat(snapshot_fd);
    parts.index_size_ = index.st_size;
    parts.snapshot_size_ = snapshot.st_size;
    parts.index_stamp_ = stamp(index);
    parts.snapshot_stamp_ = stamp(snapshot);
    if (parts.index_size_ < header_size)
        invalid_index();
    std::array<char, header_size> header;
    read_at(fd, header.data(), header.size(), 0);
    if (!std::equal(magic.begin(), magic.end(), header.begin()))
        invalid_index();
    const auto *meta = header.data() + magic.size();
    const auto archived_hash = word(meta + word_size);
    if (word(meta) != parts.snapshot_size_)
        throw std::runtime_error("archive snapshot differs from its index");
    parts.root_ = decode(meta + metadata_size);
    parts.validate(parts.root_);
    if (parts.root_.key_offset)
        invalid_index();
    Size hash;
    try {
        hash = std::make_unique<Verifier>(parts)->run();
    } catch (const std::runtime_error &) {
        if (file_hash(snapshot_fd, parts.snapshot_size_) != archived_hash)
            throw std::runtime_error("archive snapshot differs from its index");
        throw;
    }
    if (hash != archived_hash)
        throw std::runtime_error("archive snapshot differs from its index");
    parts.verify();
    parts.hash_ = hash_text(hash);
    return parts;
}

void ArchiveParts::verify() const {
    const auto index = regular_stat(fd_);
    const auto snapshot = regular_stat(snapshot_fd_);
    if (static_cast<Size>(index.st_size) != index_size_ || stamp(index) != index_stamp_ ||
        static_cast<Size>(snapshot.st_size) != snapshot_size_ || stamp(snapshot) != snapshot_stamp_)
        throw std::runtime_error("archive snapshot or index changed during the read");
}

void ArchiveParts::validate(const ArchivePart &part) const {
    if (!part.size || part.offset >= snapshot_size_ || part.size > snapshot_size_ - part.offset)
        invalid_index();
    if (part.kind == ArchivePartKind::scalar && (part.children || part.indexed()))
        invalid_index();
    if (part.child_offset &&
        (part.child_offset < header_size || part.child_offset >= index_size_ || !part.children ||
         part.children > (index_size_ - part.child_offset) / entry_size))
        invalid_index();
    if (part.key_offset && (part.key_offset < header_size || part.key_offset > index_size_ ||
                            part.key_size > index_size_ - part.key_offset))
        invalid_index();
    if (!part.key_offset && part.key_size)
        invalid_index();
}

ArchivePart ArchiveParts::entry(const ArchivePart &part, Size index) const {
    validate(part);
    if (!part.indexed() || index >= part.children)
        invalid_index();
    std::array<char, entry_size> bytes;
    read_at(fd_, bytes.data(), bytes.size(), part.child_offset + index * entry_size);
    auto child = decode(bytes.data());
    validate(child);
    if (child.offset <= part.offset || child.offset >= part.offset + part.size ||
        child.size >= part.offset + part.size - child.offset ||
        (child.indexed() && child.child_offset >= part.child_offset) ||
        (part.kind == ArchivePartKind::object &&
         child.key_offset < part.child_offset + part.children * entry_size))
        invalid_index();
    return child;
}

std::optional<ArchivePart> ArchiveParts::child(const ArchivePart &part, Size index) const {
    if (!part.indexed() || part.kind != ArchivePartKind::array || index >= part.children)
        return std::nullopt;
    return entry(part, index);
}

std::optional<ArchivePart> ArchiveParts::child(const ArchivePart &part, std::string_view name) const {
    if (!part.indexed() || part.kind != ArchivePartKind::object)
        return std::nullopt;
    Size lo = 0, hi = part.children;
    while (lo < hi) {
        const auto mid = lo + (hi - lo) / 2;
        const auto child = entry(part, mid);
        std::string prefix(std::min<Size>(name.size(), child.key_size), '\0');
        if (!prefix.empty())
            read_at(fd_, prefix.data(), prefix.size(), child.key_offset);
        int order = std::string_view(prefix).compare(name.substr(0, prefix.size()));
        if (!order)
            order = child.key_size < name.size() ? -1 : child.key_size > name.size() ? 1 : 0;
        if (!order)
            return child;
        if (order < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return std::nullopt;
}

std::optional<std::string> ArchiveParts::key(const ArchivePart &part, Size index,
                                             std::size_t max_bytes) const {
    if (!part.indexed() || part.kind != ArchivePartKind::object || index >= part.children)
        return std::nullopt;
    const auto child = entry(part, index);
    if (child.key_size > max_bytes)
        return std::nullopt;
    std::string name(child.key_size, '\0');
    if (!name.empty())
        read_at(fd_, name.data(), name.size(), child.key_offset);
    return name;
}

std::optional<Json> ArchiveParts::read(const ArchivePart &part, std::size_t max_bytes) const {
    validate(part);
    if (part.size > std::min(max_bytes, archive_record_limit))
        return std::nullopt;
    std::string value(part.size, '\0');
    read_at(snapshot_fd_, value.data(), value.size(), part.offset);
    auto json = Json::parse(
        value,
        [](int depth, Json::parse_event_t, const Json &) {
            if (depth > 64)
                invalid_index();
            return true;
        },
        false);
    if (json.is_discarded() || json.is_object() != (part.kind == ArchivePartKind::object) ||
        json.is_array() != (part.kind == ArchivePartKind::array) ||
        (part.kind != ArchivePartKind::scalar && json.size() != part.children))
        invalid_index();
    return json;
}

} // namespace arb
