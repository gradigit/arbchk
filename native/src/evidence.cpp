#include "arb/evidence.hpp"
#include "arb/fee_defaults.hpp"
#include "arb/archive_parts.hpp"
#include "arb/capacity.hpp"
#include "arb/cli.hpp"
#include "arb/conversion.hpp"
#include "arb/mixed_capacity.hpp"
#include "arb/pricing.hpp"
#include "arb/research_store.hpp"
#include "arb/route_research.hpp"
#include "diagnostic_text.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <cstring>
#include <filesystem>
#include <format>
#include <fcntl.h>
#include <limits>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <tuple>
#include <unistd.h>

namespace arb {
namespace {
using Json = nlohmann::json;
using std::string;
using namespace std::string_view_literals;

constexpr std::size_t max_record = archive_record_limit;
constexpr std::uint64_t max_scan = 512 * 1024 * 1024;
constexpr std::uint64_t max_lines = 1'000'000;
constexpr std::size_t max_groups = 512;
constexpr int max_depth = 64;
constexpr std::size_t max_scalar = 192;

enum class Mode { summary, detail, decision, stats, replay, project, walk, book, tape };

struct Options {
    Mode mode = Mode::summary;
    string file, event, venue, market, side = "buy", pointer, hash;
    std::size_t levels = 10, prints = 10;
    bool all = false;
    string size = "1", fee_bps, maker_fee_bps;
    string budget, report_quote = "USD", asset, format = "csv", local_quote = "KRW", reference_quote = "USDT";
    std::vector<string> sweep;
    std::vector<double> quantiles{0.5, 0.9, 0.99};
    bool route = false, mixed = false, premium = false, maker = false, plan = false, fees = false;
    std::map<string, string> venue_fees, venue_maker_fees, fee_currency;
    std::uint64_t max_age_ms = 15000, max_skew_ms = 2000;
    std::optional<Millis> as_of;
    std::size_t rows = 16, bytes = 8192, start = 0;
    std::uint64_t line = 0;
    std::optional<std::uint64_t> offset;
};

std::uint64_t number(std::string_view key, std::string_view value, std::uint64_t lo, std::uint64_t hi) {
    std::uint64_t n = 0;
    const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), n);
    if (ec != std::errc{} || end != value.data() + value.size() || n < lo || n > hi)
        throw std::invalid_argument(string(key) + " must be an integer in " + std::to_string(lo) + ".." +
                                    std::to_string(hi));
    return n;
}

constexpr std::string_view subcommands[] = {"summary", "detail", "decision", "stats", "book",
                                            "tape",    "walk",   "replay",   "export"};

Options options(const std::vector<string> &args) {
    static constexpr std::string_view choose =
        "Choose summary, detail, decision, stats, book, tape, walk, replay or export.";
    if (args.empty())
        throw Failure("missing_argument", "evidence needs a subcommand and FILE", string(choose));
    if (std::ranges::find(subcommands, std::string_view(args[0])) == std::end(subcommands)) {
        const auto near =
            nearest_name(args[0], std::vector<std::string_view>(std::begin(subcommands), std::end(subcommands)));
        throw Failure("unknown_command", "unknown evidence subcommand: " + args[0],
                      (near.empty() ? string() : "Did you mean " + near + "? ") + string(choose));
    }
    if (args.size() < 2)
        throw Failure("missing_argument", "evidence " + args[0] + " needs FILE",
                      "FILE is a path a previous result reported, such as `archive.path`.");
    Options o;
    if (args[0] == "detail")
        o.mode = Mode::detail;
    else if (args[0] == "decision")
        o.mode = Mode::decision;
    else if (args[0] == "stats")
        o.mode = Mode::stats;
    else if (args[0] == "replay")
        o.mode = Mode::replay;
    else if (args[0] == "export")
        o.mode = Mode::project;
    else if (args[0] == "walk")
        o.mode = Mode::walk;
    else if (args[0] == "book")
        o.mode = Mode::book;
    else if (args[0] == "tape")
        o.mode = Mode::tape;
    o.file = args[1];
    std::set<string> seen;
    for (std::size_t i = 2; i < args.size();) {
        const auto &key = args[i++];
        // JSON is the only output format; accept the flag for symmetry.
        if (key == "--json")
            continue;
        if (key == "--route") {
            o.route = true;
            continue;
        }
        if (key == "--plan") {
            o.plan = true;
            continue;
        }
        if (key == "--fees" && o.mode == Mode::walk) {
            o.fees = true;
            continue;
        }
        if (key == "--all" && o.mode == Mode::book) {
            o.all = true;
            continue;
        }
        if (key == "--mixed") {
            o.mixed = true;
            continue;
        }
        if (key == "--premium") {
            o.premium = true;
            continue;
        }
        if (key == "--maker") {
            o.maker = true;
            continue;
        }
        if (i == args.size() || args[i].starts_with("--"))
            throw std::invalid_argument("missing value for " + key);
        if (key != "--venue-fee" && key != "--venue-maker-fee" && key != "--fee-currency" &&
            !seen.insert(key).second)
            throw std::invalid_argument("duplicate option " + key);
        const auto &value = args[i++];
        if (key == "--max-rows" && o.mode != Mode::decision)
            o.rows = number(key, value, 1, 100);
        else if (key == "--max-bytes")
            o.bytes = number(key, value, 1024, 1048576);
        else if (o.mode == Mode::summary && (key == "--event" || key == "--venue")) {
            if (value.empty() || value.size() > max_scalar)
                throw std::invalid_argument("invalid value for " + key);
            (key == "--event" ? o.event : o.venue) = value;
        } else if (o.mode == Mode::project && key == "--format") {
            if (value != "csv" && value != "tsv")
                throw std::invalid_argument("--format expects csv or tsv");
            o.format = value;
        } else if (o.mode == Mode::project && (key == "--event" || key == "--venue")) {
            if (value.empty() || value.size() > max_scalar)
                throw std::invalid_argument("invalid value for " + key);
            (key == "--event" ? o.event : o.venue) = value;
        } else if (o.mode == Mode::detail && key == "--line")
            o.line = number(key, value, 1, max_lines);
        else if (o.mode == Mode::detail && key == "--offset")
            o.offset = number(key, value, 0, max_scan - 1);
        else if (o.mode == Mode::detail && key == "--hash") {
            if (value.size() != 16 || value.find_first_not_of("0123456789abcdef") != string::npos)
                throw std::invalid_argument("--hash requires a 16-digit lowercase hexadecimal record hash");
            o.hash = value;
        } else if (o.mode == Mode::detail && key == "--start")
            o.start = number(key, value, 0, max_scan);
        else if (o.mode == Mode::detail && key == "--pointer") {
            if (value.size() > 2048)
                throw std::invalid_argument("--pointer exceeds 2048 bytes");
            try {
                (void)Json::json_pointer(value);
            } catch (const Json::exception &) {
                throw std::invalid_argument("invalid JSON pointer");
            }
            o.pointer = value;
        } else if (o.mode == Mode::replay && key == "--size") {
            if (parse_decimal(value) <= 0)
                throw std::invalid_argument("--size must be positive");
            o.size = value;
        } else if (o.mode == Mode::replay && key == "--fee-bps") {
            if (parse_decimal(value) <= -10000)
                throw std::invalid_argument("--fee-bps must be above -10000");
            o.fee_bps = value;
        } else if (o.mode == Mode::replay && key == "--maker-fee-bps") {
            if (parse_decimal(value) <= -10000)
                throw std::invalid_argument("--maker-fee-bps must be above -10000");
            o.maker_fee_bps = value;
        } else if (o.mode == Mode::replay && key == "--venue-fee") {
            const auto separator = value.find('=');
            if (separator == 0 || separator == string::npos || separator + 1 == value.size())
                throw std::invalid_argument("expected --venue-fee ID=BPS");
            if (parse_decimal(value.substr(separator + 1)) <= -10000)
                throw std::invalid_argument("--venue-fee must be above -10000");
            o.venue_fees[value.substr(0, separator)] = value.substr(separator + 1);
        } else if (o.mode == Mode::replay && key == "--venue-maker-fee") {
            const auto separator = value.find('=');
            if (separator == 0 || separator == string::npos || separator + 1 == value.size())
                throw std::invalid_argument("expected --venue-maker-fee ID=BPS");
            if (parse_decimal(value.substr(separator + 1)) <= -10000)
                throw std::invalid_argument("--venue-maker-fee must be above -10000");
            o.venue_maker_fees[value.substr(0, separator)] = value.substr(separator + 1);
        } else if (o.mode == Mode::replay && key == "--fee-currency") {
            const auto separator = value.find('=');
            if (separator == 0 || separator == string::npos ||
                (value.substr(separator + 1) != "base" && value.substr(separator + 1) != "quote"))
                throw std::invalid_argument("expected --fee-currency ID=base|quote");
            o.fee_currency[value.substr(0, separator)] = value.substr(separator + 1);
        } else if (o.mode == Mode::replay && key == "--as-of-ms")
            o.as_of = static_cast<Millis>(number(key, value, 1, 1ull << 62));
        else if (o.mode == Mode::replay && key == "--budget") {
            if (parse_decimal(value) <= 0)
                throw std::invalid_argument("--budget must be positive");
            o.budget = value;
        } else if (o.mode == Mode::replay && key == "--report-quote")
            o.report_quote = value;
        else if (o.mode == Mode::replay && key == "--asset")
            o.asset = value;
        else if (o.mode == Mode::replay && key == "--local-quote")
            o.local_quote = value;
        else if (o.mode == Mode::replay && key == "--reference-quote")
            o.reference_quote = value;
        else if (o.mode == Mode::stats && key == "--quantiles") {
            std::istringstream values(value);
            o.quantiles.clear();
            for (string item; std::getline(values, item, ',');) {
                const double quantile = std::stod(item);
                if (!(quantile > 0 && quantile < 1))
                    throw std::invalid_argument("--quantiles expects values between 0 and 1");
                o.quantiles.push_back(quantile);
            }
            if (o.quantiles.empty() || o.quantiles.size() > 8)
                throw std::invalid_argument("--quantiles accepts 1 to 8 values");
        } else if (o.mode == Mode::replay && key == "--sweep") {
            std::istringstream sizes(value);
            for (string size; std::getline(sizes, size, ',');) {
                if (size.empty() || parse_decimal(size) <= 0)
                    throw std::invalid_argument("--sweep expects comma-separated positive sizes");
                o.sweep.push_back(size);
            }
            if (o.sweep.empty() || o.sweep.size() > 8)
                throw std::invalid_argument("--sweep accepts 1 to 8 sizes");
        }
        else if (o.mode == Mode::tape && key == "--trades")
            o.prints = number(key, value, 1, 1000);
        else if (o.mode == Mode::book && key == "--levels")
            o.levels = number(key, value, 1, 100);
        else if ((o.mode == Mode::walk || o.mode == Mode::book || o.mode == Mode::tape) &&
                 (key == "--venue" || key == "--market")) {
            if (value.empty() || value.size() > max_scalar)
                throw std::invalid_argument("invalid value for " + key);
            (key == "--venue" ? o.venue : o.market) = value;
        } else if (o.mode == Mode::walk && key == "--side") {
            if (value != "buy" && value != "sell")
                throw std::invalid_argument("--side expects buy or sell");
            o.side = value;
        } else if (o.mode == Mode::walk && key == "--size") {
            if (parse_decimal(value) <= 0)
                throw std::invalid_argument("--size must be positive");
            o.size = value;
        } else if (o.mode == Mode::walk && key == "--fee-bps") {
            if (parse_decimal(value) <= -10000)
                throw std::invalid_argument("--fee-bps must be above -10000");
            o.fee_bps = value;
        } else if (o.mode == Mode::walk && key == "--venue-fee") {
            const auto separator = value.find('=');
            if (separator == 0 || separator == string::npos || separator + 1 == value.size())
                throw std::invalid_argument("expected --venue-fee ID=BPS");
            if (parse_decimal(value.substr(separator + 1)) <= -10000)
                throw std::invalid_argument("--venue-fee must be above -10000");
            o.venue_fees[value.substr(0, separator)] = value.substr(separator + 1);
        }
        else if (o.mode == Mode::replay && key == "--max-age-ms")
            o.max_age_ms = number(key, value, 0, 3600000);
        else if (o.mode == Mode::replay && key == "--max-skew-ms")
            o.max_skew_ms = number(key, value, 0, 3600000);
        else
            throw Failure(key.starts_with("--") ? "unknown_option" : "unexpected_argument",
                          (key.starts_with("--") ? "unexpected option: " : "unexpected argument: ") + key);
    }
    if (o.mode == Mode::detail && !o.line) {
        // A pointer implies a record to address; JSON snapshots are line 1.
        if (o.pointer.empty())
            throw std::invalid_argument("detail requires --line");
        o.line = 1;
    }
    if (o.offset && o.hash.empty())
        throw std::invalid_argument("--offset requires the locator's --hash");
    return o;
}

struct Line {
    string raw;
    std::uint64_t offset = 0, number = 0;
    bool terminated = false, oversized = false;
};

// Read through a stable regular-file descriptor. The scan consumes only the
// initially observed size, and a final stat detects changes during the read.
class Source {
  public:
    explicit Source(const string &path)
        : fd_(::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC)) {
        if (fd_ < 0)
            throw std::system_error(errno, std::generic_category(), "open evidence source");
        if (::fstat(fd_, &stat_) < 0 || !S_ISREG(stat_.st_mode)) {
            ::close(fd_);
            throw std::runtime_error("evidence source must be a readable regular file");
        }
    }
    ~Source() { ::close(fd_); }
    Source(const Source &) = delete;
    Source &operator=(const Source &) = delete;

    std::uint64_t size() const { return stat_.st_size; }
    std::uint64_t position() const { return position_; }
    int fd() const { return fd_; }

    void seek(std::uint64_t position) {
        position_ = position;
        used_ = end_ = 0;
    }

    bool next(Line &line, std::uint64_t number) {
        line.raw.clear();
        line.offset = position_;
        line.number = number;
        line.terminated = line.oversized = false;
        const auto limit = std::min(size(), max_scan);
        while (position_ < limit) {
            if (used_ == end_) {
                end_ = read(buf_.data(), std::min<std::uint64_t>(buf_.size(), limit - position_), position_);
                used_ = 0;
            }
            const char *start = buf_.data() + used_;
            const auto *nl = static_cast<const char *>(std::memchr(start, '\n', end_ - used_));
            const std::size_t length = nl ? nl - start : end_ - used_;
            if (length > max_record - line.raw.size())
                line.oversized = true;
            if (!line.oversized)
                line.raw.append(start, length);
            used_ += length + (nl != nullptr);
            position_ += length + (nl != nullptr);
            if (nl) {
                line.terminated = true;
                return true;
            }
        }
        return position_ > line.offset;
    }

    string whole() const {
        string raw(size(), '\0');
        if (!raw.empty())
            read(raw.data(), raw.size(), 0);
        return raw;
    }

    bool boundary(std::uint64_t offset) const {
        if (offset >= size())
            return false;
        if (offset == 0)
            return true;
        char previous;
        read(&previous, 1, offset - 1);
        return previous == '\n';
    }

    bool at_end() const { return position_ == size(); }

    void verify() const {
        struct stat after {};
        if (::fstat(fd_, &after) < 0)
            throw std::system_error(errno, std::generic_category(), "stat evidence source");
#if defined(__APPLE__)
        const auto before_time = stat_.st_mtimespec, after_time = after.st_mtimespec;
        const auto before_change = stat_.st_ctimespec, after_change = after.st_ctimespec;
#else
        const auto before_time = stat_.st_mtim, after_time = after.st_mtim;
        const auto before_change = stat_.st_ctim, after_change = after.st_ctim;
#endif
        const auto same = [](const auto &a, const auto &b) {
            return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
        };
        if (stat_.st_size != after.st_size || !same(before_time, after_time) || !same(before_change, after_change))
            throw std::runtime_error("evidence source changed during the read");
    }

  private:
    std::size_t read(char *dest, std::size_t length, std::uint64_t offset) const {
        std::size_t done = 0;
        while (done < length) {
            const auto count = ::pread(fd_, dest + done, length - done, static_cast<off_t>(offset + done));
            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0)
                throw std::system_error(errno, std::generic_category(), "read evidence source");
            if (count == 0)
                throw std::runtime_error("evidence source was truncated during the read");
            done += static_cast<std::size_t>(count);
        }
        return done;
    }

    int fd_;
    struct stat stat_ {};
    std::uint64_t position_ = 0;
    std::array<char, 64 * 1024> buf_;
    std::size_t used_ = 0, end_ = 0;
};

bool blank(std::string_view s) {
    return s.find_first_not_of(" \r\t") == std::string_view::npos;
}

Json parse_record(const string &raw) {
    try {
        return Json::parse(raw, [](int depth, Json::parse_event_t, const Json &) {
            if (depth > max_depth)
                throw std::range_error("JSON record nesting limit");
            return true;
        }, false);
    } catch (const std::range_error &) {
        return Json::value_t::discarded;
    }
}

const Json &field(const Json &node, std::string_view name) {
    static const Json missing;
    const auto it = node.find(name);
    return it == node.end() ? missing : *it;
}

std::string_view word(const Json &node, std::string_view key) {
    const auto &v = field(node, key);
    if (!v.is_string() || v.get_ref<const string &>().size() > max_scalar)
        return {};
    return v.get_ref<const string &>();
}

std::uint64_t natural(const Json &value) {
    if (value.is_number_unsigned())
        return value.get<std::uint64_t>();
    if (value.is_number_integer() && value.get<std::int64_t>() > 0)
        return value.get<std::int64_t>();
    return 0;
}

std::uint64_t natural(const Json &node, std::string_view key) {
    return natural(field(node, key));
}

bool timeline_record(const Json &node) {
    return field(node, "event").is_string() || field(node, "watch").is_object();
}

struct Snapshot {
    Line line;
    Json node;
};

std::optional<Snapshot> snapshot(Source &source) {
    // A native one-line event or watch cycle remains NDJSON even when it is
    // the sole record. A native snapshot may be pretty-printed.
    if (source.size() > max_record)
        return std::nullopt;
    auto raw = source.whole();
    auto node = parse_record(raw);
    if (node.is_structured() && !timeline_record(node))
        return Snapshot{Line{std::move(raw), 0, 1}, std::move(node)};
    return std::nullopt;
}

string record_hash(std::string_view raw) {
    // FNV-1a pins archived record bytes for accidental-change detection.
    std::uint64_t hash = 14695981039346656037ull;
    for (const unsigned char c : raw)
        hash = (hash ^ c) * 1099511628211ull;
    char digits[16];
    const auto result = std::to_chars(digits, digits + sizeof digits, hash, 16);
    return string(digits + sizeof digits - result.ptr, '0') + string(digits, result.ptr);
}

struct Locator {
    explicit Locator(const Line &source, string known_hash = {}) : line(source), hash(std::move(known_hash)) {}
    Json at(std::string_view pointer = {}) const {
        if (hash.empty())
            hash = record_hash(line.raw);
        return {{"line", line.number}, {"offset", line.offset}, {"hash", hash}, {"pointer", pointer}};
    }
    const Line &line;
    mutable string hash;
};

string child(std::string_view parent, std::string_view name) {
    string result(parent);
    result += '/';
    for (char c : name) {
        if (c == '~')
            result += "~0";
        else if (c == '/')
            result += "~1";
        else
            result += c;
    }
    return result;
}

Json select(const Json &node, std::initializer_list<std::string_view> names) {
    Json selected = Json::object();
    for (const auto key : names) {
        const auto v = node.find(key);
        if (v != node.end() && v->is_primitive() && (!v->is_string() || v->get_ref<const string &>().size() <= max_scalar))
            selected[key] = *v;
    }
    return selected;
}

bool matches_venue(const Json &node, std::string_view venue) {
    const auto &buy = field(node, "buy");
    const auto &sell = field(node, "sell");
    const auto scope = word(node, "scope");
    const auto separator = scope.find("->");
    const bool scoped = word(node, "event") == "missing" &&
                        (scope.substr(0, scope.find('/')) == venue ||
                         (separator != string::npos &&
                          (scope.substr(0, separator) == venue || scope.substr(separator + 2) == venue)));
    return word(node, "venue") == venue || word(node, "buy_venue") == venue ||
           word(node, "sell_venue") == venue || word(node, "local_venue") == venue ||
           word(node, "foreign_venue") == venue || word(node, "fx_venue") == venue ||
           word(buy, "venue") == venue || word(sell, "venue") == venue || scoped;
}

bool embedded_venue(const Json &node, std::string_view venue) {
    if (matches_venue(node, venue))
        return true;
    for (const auto key : {"venues", "feeds"})
        for (const auto &entry : field(node, key))
            if (matches_venue(entry, venue))
                return true;
    return false;
}

// Keep deterministic latest examples per kind/venue, while counting every
// matching candidate and retaining the first distinct gap evidence separately.
struct Candidate {
    unsigned rank;
    Json row;
    std::uint64_t order = 0;
};

struct Summary {
    explicit Summary(const Options &options) : o(options) {}

    const Options &o;
    std::uint64_t lines = 0, records = 0, matched = 0, candidates = 0, malformed = 0,
                  oversized = 0, unterminated = 0, unmatched_seq = 0, group_limit = 0;
    std::uint64_t gap_events = 0, local_gaps = 0, input_dropped = 0, output_dropped = 0,
                  missing_catalogs = 0, book_errors = 0, quote_partials = 0, stale_books = 0, missing_fields = 0;
    std::uint64_t marked_input_dropped = 0, marked_output_dropped = 0, total_bytes = 0, scanned_bytes = 0;
    std::uint64_t latest = 0, max_age = 0, last_seq = 0, last_watch = 0, watch_cycles = 0;
    std::uint64_t openings = 0, positive_fee_observations = 0;
    bool scan_limit = false, snapshot_record = false, stream = false, native_live = false, research_records = false,
         data_after_summary = false, multiple_summaries = false, indexed_projection = false;
    std::uint64_t start_line = 0, summary_line = 0;
    string producer_status, producer_reason;
    Json scope = Json::object(), event_counts = Json::object(), matched_event_counts = Json::object(),
         pricing = Json::object(), peak_pricing, first_open, first_positive_open, last_local_gap;
    std::map<string, Candidate> groups;
    std::map<string, Json> current_books;

    void add(unsigned rank, std::string_view kind, string group, const Locator &loc, std::string_view path,
             Json fields, bool first = false) {
        if (!o.event.empty() && kind != o.event)
            return;
        ++candidates;
        string key(kind);
        key += '\n' + group;
        auto at = groups.find(key);
        if (at == groups.end()) {
            if (groups.size() >= max_groups) {
                ++group_limit;
                return;
            }
            at = groups.try_emplace(std::move(key), Candidate{rank, nullptr}).first;
        } else if (first)
            return;
        at->second = Candidate{rank, {{"kind", kind}, {"fields", std::move(fields)}, {"evidence", loc.at(path)}},
                               candidates};
    }

    void context(const Json &record) {
        const auto kind = word(record, "event");
        if (kind.empty() || kind == "book" || kind == "trade" || kind == "aggregate_trade" ||
            kind == "quote" || kind == "partial_quote" || kind == "route") {
            const auto timestamp = std::max({natural(record, "as_of_ms"), natural(record, "received_ms"),
                                             natural(record, "received_at_ms"), natural(record, "time_ms")});
            latest = std::max(latest, timestamp);
        }
        const auto age = natural(record, "max_age_ms");
        if (age)
            max_age = age;
        if (scope.empty() || kind.empty() || kind == "start")
            scope.update(select(record, {"asset", "base", "size", "quote", "quote_filter", "max_age_ms", "max_skew_ms",
                                         "fee_bps_per_leg", "local_quote", "reference_quote", "report_quote"}));
    }

    void comparison(const Json &record, const Locator &loc) {
        const auto &value = field(record, "spot_comparison_coverage");
        if (!value.is_object())
            return;
        pricing = select(value, {"evaluated", "evaluated_with_assumed_fees", "pairs_tested", "positive_gross",
                                 "positive_after_assumed_fees", "positive_gross_unknown_fees"});
        pricing["evidence"] = loc.at("/spot_comparison_coverage");
        if (!field(value, "evaluated").is_number_integer())
            return;
        if (peak_pricing.is_null() || natural(value, "evaluated") > natural(peak_pricing, "evaluated"))
            peak_pricing = {{"evaluated", field(value, "evaluated")}, {"evidence", pricing.at("evidence")}};
    }

    void route(const Json &row, std::string_view kind, const Locator &loc, const string &path) {
        if (!o.venue.empty() && !matches_venue(row, o.venue))
            return;
        if (kind == "opportunity") {
            const auto state = word(row, "state");
            const bool positive = word(row, "classification") == "positive_after_fees";
            positive_fee_observations += positive && (state == "open" || state == "update");
            if (state == "open") {
                ++openings;
                auto opening = [&] {
                    auto fields = select(row, {"buy_venue", "sell_venue", "quote", "gross_quote",
                                               "fee_adjusted_quote", "seq"});
                    fields["evidence"] = loc.at(path);
                    return fields;
                };
                if (first_open.is_null())
                    first_open = opening();
                if (positive && first_positive_open.is_null())
                    first_positive_open = opening();
            }
        }
        const string group = string(word(row, "direction")) + '/' + string(word(row, "buy_venue")) + '/' +
                             string(word(row, "buy_market")) + '/' + string(word(row, "sell_venue")) + '/' +
                             string(word(row, "sell_market")) + '/' + string(word(row, "local_venue")) + '/' +
                             string(word(row, "foreign_venue")) + '/' + string(word(row, "foreign_market")) + '/' +
                             string(word(row, "state"));
        add(2, kind, group, loc, path,
            select(row, {"direction", "buy_venue", "buy_market", "sell_venue", "sell_market", "local_venue",
                         "local_market", "foreign_venue", "foreign_market", "fx_venue", "fx_market", "quote", "size",
                         "gross_quote", "gross_local", "gross_bps", "gross_status", "fee_adjusted_quote",
                         "fee_adjusted_local", "fee_adjusted_bps", "fee_adjusted_status", "classification", "state",
                         "reason", "seq", "identity_basis", "snapshot_skew_ms", "emitted_ms"}));
    }

    void report(const Json &record, const Locator &loc);
    void research_route(const Json &row, const Locator &loc, const string &path);
    void event(const Json &record, const Locator &loc);
    void consume(const Json &record, const Locator &loc);
    Json output(const std::filesystem::path &path) const;

    void invalidate_books() { current_books.clear(); }
};

void Summary::research_route(const Json &row, const Locator &loc, const string &path) {
    if (!o.venue.empty() && !matches_venue(row, o.venue))
        return;
    const auto &buy = field(row, "buy");
    const auto &sell = field(row, "sell");
    const auto &execution = field(row, "execution");
    const auto &reporting = field(row, "reporting");
    const auto &closure = field(row, "rebalance");
    const auto &gross = field(reporting, "gross");
    const auto &net = field(reporting, "fee_adjusted");
    const auto transfer_status = [&](std::string_view leg) {
        return field(field(closure, leg), "status");
    };
    Json fields = {{"buy_venue", field(buy, "venue")}, {"buy_market", field(buy, "market_id")},
                   {"buy_quote", field(buy, "quote")}, {"sell_venue", field(sell, "venue")},
                   {"sell_market", field(sell, "market_id")}, {"sell_quote", field(sell, "quote")},
                   {"execution_quote", field(execution, "quote")}, {"execution_status", field(execution, "status")},
                   {"execution_reason", field(execution, "reason")}, {"reporting_quote", field(gross, "currency")},
                   {"gross_reporting_profit", field(gross, "profit")}, {"gross_reporting_status", field(gross, "status")},
                   {"fee_adjusted_reporting_profit", field(net, "profit")},
                   {"fee_adjusted_reporting_status", field(net, "status")},
                   {"fee_adjusted_reporting_reason", field(net, "reason")}, {"rebalance_status", field(closure, "status")},
                   {"rebalance_reason", field(closure, "reason")},
                   {"closed_cycle_profit", field(field(closure, "valuation"), "profit")},
                   {"return_currency", field(closure, "return_currency")},
                   {"base_transfer_status", transfer_status("base_transfer")},
                   {"return_transfer_status", transfer_status("return_transfer")}};
    for (auto &value : fields)
        if (!value.is_primitive() || (value.is_string() && value.get_ref<const string &>().size() > max_scalar))
            value = nullptr;
    const auto group = string(word(buy, "venue")) + '/' + string(word(buy, "market_id")) + '/' +
                       string(word(sell, "venue")) + '/' + string(word(sell, "market_id"));
    add(2, "route", group, loc, path, std::move(fields));
}

void Summary::report(const Json &record, const Locator &loc) {
    if (field(record, "buy").is_object() && field(record, "sell").is_object() &&
        field(record, "reporting").is_object()) {
        research_route(record, loc, "");
        return;
    }
    const auto kind = !field(record, "watch").is_null() ? "watch"sv
                    : field(record, "route_research").is_object() ? "routes"sv
                    : !field(record, "premium").is_null() ? "premium"sv
                    : word(record, "kind") == "perpetual_reference" ? "carry"sv
                    : field(record, "acquisition").is_object() ? "scan"sv : "snapshot"sv;
    if (kind == "watch") {
        const auto &watch = field(record, "watch");
        const auto cycle = natural(watch, "cycle");
        if (cycle != last_watch + 1)
            ++unmatched_seq;
        last_watch = cycle;
        watch_cycles = natural(watch, "cycles");
    }
    const bool matches = o.venue.empty() || embedded_venue(record, o.venue);
    const auto &acquisition = field(record, "acquisition");
    missing_catalogs += natural(acquisition, "unknown_listing_results");
    book_errors += natural(acquisition, "book_errors");
    if (matches)
        add(3, kind, "", loc, "", select(record, {"asset", "size", "as_of_ms", "quote_filter", "usable_observations",
                                                "status", "pagination_stop"}));
    if (acquisition.is_object() && matches)
        add(1, "acquisition", "", loc, "/acquisition",
            select(acquisition, {"surfaces", "unknown_listing_results", "markets_selected", "books_received",
                                 "book_errors", "markets_with_trades"}));

    const auto &research = field(record, "route_research");
    const auto &route_coverage = field(research, "coverage");
    if (route_coverage.is_object() && matches)
        add(1, "route_coverage", "", loc, "/route_research/coverage",
            select(route_coverage, {"candidate_directions", "directions_evaluated", "directions_omitted",
                                    "complete_candidate_coverage", "execution_priced", "reporting_gross_priced",
                                    "reporting_fee_adjusted_priced", "positive_after_assumed_fees", "rebalance_priced"}));
    const auto &research_routes = field(research, "routes");
    if (research_routes.is_array())
        for (std::size_t i = 0; i < research_routes.size(); ++i)
            research_route(research_routes[i], loc, child("/route_research/routes", std::to_string(i)));

    const auto &premium = field(record, "premium");
    const auto &premium_coverage = field(premium, "coverage");
    if (premium_coverage.is_object() && matches)
        add(1, "premium_coverage", "", loc, "/premium/coverage",
            select(premium_coverage, {"candidate_directions", "evaluated", "gross_evaluated",
                                      "fee_adjusted_evaluated", "positive_gross", "positive_after_assumed_fees",
                                      "local_books_without_usable_fx"}));
    const auto &premium_routes = field(premium, "routes");
    if (premium_routes.is_array())
        for (std::size_t i = 0; i < premium_routes.size(); ++i)
            route(premium_routes[i], "premium_route", loc, child("/premium/routes", std::to_string(i)));

    const auto &venues = field(record, "venues");
    if (venues.is_array())
        for (std::size_t i = 0; i < venues.size(); ++i) {
            const auto &venue = venues[i];
            if (!venue.is_object() || (!o.venue.empty() && !matches_venue(venue, o.venue)))
                continue;
            const string id(word(venue, "venue"));
            const string base = child("/venues", std::to_string(i));
            auto venue_fields = select(venue, {"venue", "listed", "catalog_complete", "markets_omitted"});
            venue_fields["error_count"] = field(venue, "errors").size();
            add(3, "venue", id, loc, base, std::move(venue_fields));
            const auto &funding = field(venue, "funding");
            if (funding.is_object()) {
                auto fields = select(funding, {"status", "source", "deposit", "withdrawal", "checked_at_ms",
                                               "source_response_at_ms"});
                fields["venue"] = id;
                fields["networks"] = field(funding, "networks").size();
                add(3, "transfers", id, loc, child(base, "funding"), std::move(fields));
            }
            const auto &markets = field(venue, "markets");
            if (!markets.is_array())
                continue;
            for (std::size_t j = 0; j < markets.size(); ++j) {
                const auto &market = markets[j];
                auto fields = select(market, {"id", "base", "quote", "type", "taker_eligible_confirmed"});
                fields["venue"] = id;
                const auto &book = field(market, "book");
                fields["book_available"] = book.is_object();
                fields["tape_count"] = field(market, "tape").size();
                fields["error_count"] = field(market, "errors").size();
                fields.update(select(book, {"exchange_time_ms", "http_time_ms", "received_at_ms", "requested_at_ms",
                                            "source_transport", "source_sequence", "wave"}));
                add(4, "market", id + '/' + string(word(market, "id")), loc,
                    child(child(base, "markets"), std::to_string(j)), std::move(fields));
            }
        }
    for (const auto &[key, label, rank] :
         {std::tuple{"book_quality", "book_quality", 3u}, std::tuple{"observations", "carry_observation", 2u}}) {
        const auto &entries = field(record, key);
        if (!entries.is_array())
            continue;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const auto &entry = entries[i];
            const auto quality = word(entry, "quality");
            if (quality == "stale" || quality == "expired")
                ++stale_books;
            if (!o.venue.empty() && !matches_venue(entry, o.venue))
                continue;
            auto fields = select(entry, {"venue", "market_id", "market", "quote", "quality", "settlement",
                                         "mark_index_basis_bps", "observed_at_ms", "expiry_ms"});
            const auto &funding = field(entry, "funding");
            if (funding.is_array())
                fields["funding_rows"] = funding.size();
            add((quality == "stale" || quality == "expired") ? 1 : rank, label,
                string(word(entry, "venue")) + '/' + string(word(entry, "market_id")) + '/' +
                    string(word(entry, "market")), loc, child(child("", key), std::to_string(i)), std::move(fields));
        }
    }
}

void Summary::event(const Json &record, const Locator &loc) {
    auto kind = word(record, "event");
    // Known producer event counts stay bounded even with untrusted archive fields.
    static constexpr std::array known{
        "start"sv, "summary"sv, "book"sv, "trade"sv, "aggregate_trade"sv, "status"sv, "gap"sv, "local_gap"sv,
        "opportunity"sv, "quote"sv, "partial_quote"sv, "heartbeat"sv, "connected"sv, "subscribed"sv,
        "subscription_rejected"sv, "unavailable"sv, "rate_limit_wait"sv, "catalog_retry"sv, "route"sv, "missing"sv};
    const auto key = std::find(known.begin(), known.end(), kind) == known.end() ? "other"sv : kind;
    event_counts[key] = natural(event_counts, key) + 1;
    const auto seq = natural(record, "seq");
    if (seq) {
        native_live = true;
        if (seq <= last_seq || seq - last_seq != 1) {
            ++unmatched_seq;
            invalidate_books();
        }
        last_seq = seq;
    } else if (native_live) {
        ++unmatched_seq;
        invalidate_books();
    }
    if (summary_line)
        data_after_summary = true;
    if (kind == "start" && !start_line)
        start_line = loc.line.number;
    if (kind == "summary") {
        multiple_summaries |= summary_line != 0;
        summary_line = loc.line.number;
        producer_status = word(record, "status");
        producer_reason = word(record, "reason");
        input_dropped += natural(record, "input_dropped");
        output_dropped += natural(record, "output_dropped");
        if (producer_status.empty()) {
            const auto &confirmed = field(record, "subscription_confirmed");
            const auto &synchronized = field(record, "synchronized_at_last_report");
            if (confirmed.is_boolean() || synchronized.is_boolean()) {
                producer_status = confirmed == false || synchronized == false || natural(record, "gaps") ? "partial"
                                                                                        : "complete";
            }
        }
        const auto &feeds = field(record, "feeds");
        if (feeds.is_array())
            for (const auto &feed : feeds) {
                if (word(feed, "channel") != "book")
                    continue;
                const auto it = current_books.find(string(word(feed, "venue")));
                if (it != current_books.end() &&
                    (field(feed, "ready") != true || field(feed, "epoch") != field(it->second, "epoch")))
                    current_books.erase(it);
            }
    }
    const auto quality = word(record, "quality");
    const auto state = word(record, "state");
    gap_events += kind == "gap";
    local_gaps += kind == "local_gap";
    quote_partials += kind == "partial_quote";
    stale_books += quality == "stale" || quality == "expired" || state == "stale" || state == "expired";
    missing_fields += kind == "missing";
    if (kind == "local_gap") {
        const auto scope = word(record, "scope");
        const auto count = natural(record, "count");
        const auto bounded_add = [count](std::uint64_t &t) {
            t += std::min(count, std::numeric_limits<std::uint64_t>::max() - t);
        };
        if (scope == "input")
            bounded_add(marked_input_dropped);
        if (scope == "output")
            bounded_add(marked_output_dropped);
        last_local_gap = loc.at();
        invalidate_books();
    }
    const auto venue = word(record, "venue");
    if (!venue.empty() && (o.venue.empty() || o.venue == venue) &&
        (word(record, "channel") == "book" || kind == "book")) {
        const string id(venue);
        const bool live_ready = field(record, "ready") == true && field(record, "synchronized") == true &&
                                quality != "stale" && quality != "expired";
        const auto previous = current_books.find(id);
        if (previous != current_books.end() &&
            (kind == "gap" || (kind == "status" &&
                               (field(record, "ready") != true || field(record, "epoch") != field(previous->second, "epoch"))) ||
             (kind == "book" && !live_ready)))
            current_books.erase(previous);
        if (kind == "book" && live_ready && field(record, "bids").is_array() && field(record, "asks").is_array() &&
            (current_books.contains(id) || current_books.size() < max_groups)) {
            auto entry = select(record, {"seq", "venue", "quote", "product", "quality", "state", "ready", "epoch"});
            entry["evidence"] = loc.at();
            current_books[id] = std::move(entry);
        }
    }
    const bool global = kind == "start" || kind == "summary" || kind == "local_gap";
    if (!o.venue.empty() && !global && !embedded_venue(record, o.venue))
        return;
    if (kind == "opportunity") {
        route(record, kind, loc, "");
        return;
    }
    if (kind == "route") {
        research_route(record, loc, "");
        return;
    }
    const unsigned rank = kind == "gap" || kind == "local_gap" || kind == "missing" || quality == "stale" ||
                                  quality == "expired" || state == "stale" || state == "expired"
                              ? 0
                              : kind == "summary" || kind == "start" ? 1
                              : kind == "partial_quote" || kind == "subscription_rejected" || kind == "unavailable" ||
                                        state == "subscription_rejected" || state == "unavailable" || kind == "route" ? 2
                              : kind == "book" || kind == "quote" || kind == "trade" || kind == "aggregate_trade" ? 4 : 5;
    auto fields = select(record, {"seq", "event", "venue", "channel", "product", "quote", "epoch", "scope",
                                  "first_missing", "last_missing", "count", "reason", "state", "quality", "ready",
                                  "status", "subscription_confirmed", "synchronized_at_last_report", "time_ms",
                                  "received_ms", "emitted_ms", "price", "amount", "side", "side_basis", "id",
                                  "book_events", "trade_events", "aggregate_trade_events", "input_dropped",
                                  "output_dropped", "gaps", "quotes", "trades", "depth_limit", "field", "route_id", "pointer",
                                  "market", "buy_venue", "sell_venue", "buy_market", "sell_market"});
    const auto &omissions = field(record, "omitted_venues");
    if (omissions.is_array())
        fields["omitted_venues"] = omissions.size();
    const auto &feeds = field(record, "feeds");
    if (feeds.is_array()) {
        fields["feeds"] = feeds.size();
        for (std::size_t i = 0; i < feeds.size(); ++i) {
            const auto &feed = feeds[i];
            if (!o.venue.empty() && !matches_venue(feed, o.venue))
                continue;
            const auto feed_fields = select(feed, {"venue", "channel", "quote", "product", "product_resolution",
                                                   "state", "ready", "ever_ready", "epoch", "gaps", "worker_exit"});
            add(kind == "summary" ? 3 : 4, kind == "summary" ? "feed" : "requested_feed",
                string(word(feed, "venue")) + '/' + string(word(feed, "channel")), loc,
                child("/feeds", std::to_string(i)), feed_fields);
        }
    }
    if (kind.empty())
        kind = "other";
    const string group = string(word(record, "venue")) + '/' + string(word(record, "channel")) + '/' +
                         string(word(record, "product")) + '/' + string(word(record, "scope")) + '/' +
                         (rank <= 2 ? string(state) + '/' + string(quality) : string{}) + '/' +
                         string(word(record, "route_id")) + '/' + string(word(record, "field")) + '/' +
                         string(word(record, "pointer"));
    add(rank, kind, group, loc, "", std::move(fields), kind == "gap" || kind == "local_gap");
}

void Summary::consume(const Json &record, const Locator &loc) {
    ++records;
    // Event counts stay archive-wide; a filtered read also reports what matched.
    if (!o.event.empty() || !o.venue.empty()) {
        const auto kind = word(record, "event");
        if ((o.event.empty() || kind == o.event) && (o.venue.empty() || embedded_venue(record, o.venue))) {
            const auto key = kind.empty() ? string("other") : string(kind);
            matched_event_counts[key] = natural(matched_event_counts, key) + 1;
        }
    }
    const auto prior_candidates = candidates;
    context(record);
    comparison(record, loc);
    const auto &spreads = field(record, "spot_spreads");
    if (spreads.is_array())
        for (std::size_t i = 0; i < spreads.size(); ++i)
            route(spreads[i], "spot_spread", loc, child("/spot_spreads", std::to_string(i)));
    if (field(record, "event").is_string()) {
        const auto kind = word(record, "event");
        if (kind == "route" || kind == "missing")
            research_records = true;
        else
            stream = true;
        event(record, loc);
    } else if (!stream)
        report(record, loc);
    else
        ++malformed;
    matched += candidates > prior_candidates;
}

string encode(const Json &value) {
    return value.dump(-1, ' ', false, Json::error_handler_t::replace);
}

bool within(const Json &value, std::size_t bytes) {
    return encode(value).size() < bytes; // Final newline is part of the budget.
}

Json Summary::output(const std::filesystem::path &path) const {
    const bool watch_incomplete = last_watch && (!watch_cycles || last_watch != watch_cycles);
    const bool file_incomplete = scan_limit || indexed_projection || malformed || oversized || unterminated || unmatched_seq ||
                                 data_after_summary || multiple_summaries || watch_incomplete ||
                                 (stream && !summary_line) || (native_live && start_line != 1);
    const bool reported_incomplete = producer_status == "partial" || producer_status == "unavailable" ||
                                     producer_reason == "cancelled" || gap_events || local_gaps || input_dropped ||
                                     output_dropped || missing_catalogs || book_errors || quote_partials ||
                                     stale_books || missing_fields;
    const string status = !records ? "unavailable" : file_incomplete || reported_incomplete ? "partial" :
                          producer_status == "complete" || (last_watch && !watch_incomplete) ? "complete" : "unknown";
    Json coverage = {{"status", status}, {"scope", "archive"}, {"lines", lines}, {"records", records},
                     {"matched_records", matched},
                     {"malformed_records", malformed}, {"oversized_records", oversized},
                     {"unterminated_records", unterminated}, {"sequence_discontinuities", unmatched_seq},
                     {"gap_events", gap_events}, {"local_gap_events", local_gaps},
                     {"input_dropped", std::max(input_dropped, marked_input_dropped)},
                     {"output_dropped", std::max(output_dropped, marked_output_dropped)}, {"missing_catalogs", missing_catalogs},
                     {"book_errors", book_errors}, {"stale_book_records", stale_books},
                     {"partial_quotes", quote_partials}, {"missing_field_records", missing_fields},
                     {"scan_limit_reached", scan_limit},
                     {"missing_start", native_live && start_line != 1}, {"missing_summary", stream && !summary_line},
                     {"records_after_summary", data_after_summary}, {"multiple_summaries", multiple_summaries},
                     {"watch_incomplete", watch_incomplete}};
    Json result = {{"schema_version", 1}, {"format", snapshot_record ? "json" : "ndjson"},
                   {"source", nullptr}, {"coverage", std::move(coverage)}, {"rows", Json::array()},
                   {"omitted_rows", candidates}, {"truncated", candidates != 0}, {"metadata_omitted", 0}};
    auto optional = [&](const string &key, const Json &value) {
        const auto it = result.find(key);
        Json prior = it == result.end() ? Json(Json::value_t::discarded) : std::move(*it);
        result[key] = value;
        if (within(result, o.bytes - 64))
            return;
        if (prior.is_discarded())
            result.erase(key);
        else
            result[key] = std::move(prior);
        result["metadata_omitted"] = natural(result, "metadata_omitted") + 1;
        result["truncated"] = true;
    };
    // Leave a small minimum-budget response readable even for a huge source path.
    optional("source", path.string());
    if (latest) {
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch()).count();
        const bool future = now_ms < 0 || latest > static_cast<std::uint64_t>(now_ms);
        const auto age = future ? 0 : static_cast<std::uint64_t>(now_ms) - latest;
        optional("observation_time", {{"latest_ms", latest}, {"age_ms", future ? Json(nullptr) : Json(age)},
                                      {"freshness", future ? "future_clock" : !max_age ? "unassessed" :
                                                   age > max_age ? "older_than_source_budget" : "within_source_budget"}});
    }
    if (!producer_status.empty() || !producer_reason.empty())
        optional("producer", {{"status", producer_status.empty() ? Json(nullptr) : Json(producer_status)},
                              {"reason", producer_reason.empty() ? Json(nullptr) : Json(producer_reason)}});
    optional("archive", {{"bytes", total_bytes}, {"scanned_bytes", indexed_projection ? Json(nullptr) : Json(scanned_bytes)},
                         {"indexed_projection", indexed_projection},
                         {"last_complete_seq", last_seq ? Json(last_seq) : Json(nullptr)},
                         {"summary_present", summary_line != 0}});
    if (local_gaps)
        optional("local_gap", {{"marked_input_dropped", marked_input_dropped}, {"marked_output_dropped", marked_output_dropped},
                               {"last_evidence", last_local_gap}});
    if (!peak_pricing.is_null())
        optional("peak_spot_comparison", peak_pricing);
    if (openings || positive_fee_observations || natural(event_counts, "opportunity"))
        optional("opportunities", {{"openings", openings}, {"positive_fee_observations", positive_fee_observations},
                                   {"first_open", first_open}, {"first_positive_open", first_positive_open}});
    if (!scope.empty())
        optional("scope", scope);
    if (!pricing.empty())
        optional("spot_comparison_coverage", pricing);
    if (!event_counts.empty())
        optional("event_counts", event_counts);
    if (!matched_event_counts.empty())
        optional("matched_event_counts", matched_event_counts);
    if (group_limit)
        optional("group_limit_omissions", group_limit);
    if (research_records)
        optional("kind", "research_records");
    if (!o.event.empty() || !o.venue.empty())
        optional("filter", {{"event", o.event.empty() ? Json(nullptr) : Json(o.event)},
                            {"venue", o.venue.empty() ? Json(nullptr) : Json(o.venue)}});

    std::vector<const Candidate *> ordered;
    // The final book state is separate from historical book examples.
    // Both share the outer row budget and use their original record locators.
    std::vector<Candidate> books;
    for (const auto &[venue, book] : current_books) {
        auto fields = book;
        auto evidence = fields.at("evidence");
        fields.erase("evidence");
        fields["scope"] = "observed_prefix";
        books.push_back({2, {{"kind", "current_book"}, {"fields", std::move(fields)}, {"evidence", std::move(evidence)}}});
    }
    ordered.reserve(groups.size() + books.size());
    for (const auto &book : books)
        if ((o.event.empty() || o.event == "book" || o.event == "current_book"))
            ordered.push_back(&book);
    const auto candidate_count = candidates + ordered.size();
    for (const auto &[key, value] : groups)
        ordered.push_back(&value);
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto *a, const auto *b) {
        return std::tie(a->rank, a->order) < std::tie(b->rank, b->order);
    });
    auto &rows = result.at("rows");
    std::uint64_t skipped_bytes = 0;
    for (const auto *entry : ordered) {
        if (rows.size() == o.rows)
            break;
        rows.push_back(entry->row);
        if (!within(result, o.bytes - 64)) {
            rows.erase(rows.end() - 1);
            ++skipped_bytes;
        }
    }
    if (skipped_bytes)
        result["rows_skipped_by_bytes"] = skipped_bytes;
    result["omitted_rows"] = candidate_count - rows.size();
    result["truncated"] = candidate_count > rows.size() || natural(result, "metadata_omitted") ||
                          scan_limit || indexed_projection;
    return result;
}

Json indexed_outline(const ArchiveParts &parts, const ArchivePart &part,
                     std::initializer_list<std::string_view> keys) {
    Json outline = Json::object();
    for (const auto key : keys)
        if (const auto span = parts.child(part, key))
            if (auto value = parts.read(*span, 32768))
                outline[key] = std::move(*value);
    return outline;
}

Json indexed_decision_report(const ArchiveParts &parts) {
    const auto &root = parts.root();
    if (auto report = parts.read(root, max_record))
        return std::move(*report);
    if (parts.child(root, "event") || parts.child(root, "watch"))
        throw std::runtime_error("decision requires a native routes JSON snapshot");

    auto report = indexed_outline(parts, root, {"schema_version", "asset", "budget", "report_quote", "as_of_ms",
                                                "fee_bps_per_leg", "fee_provenance", "venue_fee_bps", "max_age_ms",
                                                "max_skew_ms"});
    if (const auto research = parts.child(root, "route_research")) {
        if (auto value = parts.read(*research, max_record)) {
            report["route_research"] = std::move(*value);
        } else {
            auto sections = indexed_outline(parts, *research, {"max_funding_age_ms"});
            if (const auto span = parts.child(*research, "mixed_capacity")) {
                auto mixed = parts.read(*span, max_record);
                if (!mixed)
                    throw std::runtime_error("mixed capacity section exceeds the decision input limit");
                sections["mixed_capacity"] = std::move(*mixed);
            }
            report["route_research"] = std::move(sections);
        }
    }
    return report;
}

Rational decision_budget(const Json &value, std::string_view name) {
    if (value.is_string()) {
        try {
            auto amount = parse_decimal(value.get_ref<const string &>());
            if (amount > 0)
                return amount;
        } catch (const std::invalid_argument &) {
            // Treat invalid snapshot content as a read failure.
        }
    }
    throw std::runtime_error("snapshot " + string(name) + " must be a positive decimal string");
}

Json decision(Source &source, const std::filesystem::path &path) {
    Json report;
    string hash;
    if (source.size() > max_scan)
        throw std::runtime_error("snapshot exceeds the decision input limit");
    if (source.size() > max_record) {
        auto parts = ArchiveParts::open(path, source.fd());
        if (!parts)
            throw std::runtime_error("snapshot exceeds the decision record limit and has no archive index");
        report = indexed_decision_report(*parts);
        hash = parts->hash();
        parts->verify();
    } else {
        auto saved = snapshot(source);
        if (!saved)
            throw std::runtime_error("decision requires a valid native routes JSON snapshot");
        report = std::move(saved->node);
        hash = record_hash(saved->line.raw);
    }

    const auto &research = field(report, "route_research");
    if (timeline_record(report))
        throw std::runtime_error("decision requires a native routes JSON snapshot");
    if (!research.is_object()) {
        // A scan snapshot: report its freshness, priced coverage and bounded spreads.
        const auto &coverage = field(report, "spot_comparison_coverage");
        const auto &asset = field(report, "asset");
        const auto &captured = field(report, "as_of_ms");
        if (!coverage.is_object() || !asset.is_string() || !captured.is_number_integer())
            throw std::runtime_error("decision requires a native routes JSON snapshot");
        Json valid_until = nullptr, freshness = "unknown";
        if (field(report, "max_age_ms").is_number_integer()) {
            const auto expires = captured.get<Millis>() + field(report, "max_age_ms").get<Millis>();
            valid_until = expires;
            freshness = now_ms() > expires ? "expired" : "current";
        }
        Json spreads = Json::array();
        const auto &rows = field(report, "spot_spreads");
        for (std::size_t i = 0; i < rows.size() && i < 8; ++i) {
            auto brief = select(rows[i], {"buy_venue", "sell_venue", "quote", "size", "gross_bps", "gross_quote",
                                          "fee_adjusted_quote", "classification", "identity_basis",
                                          "buy_taker_basis", "sell_taker_basis"});
            brief["evidence"] = {{"pointer", child("/spot_spreads", std::to_string(i))}};
            spreads.push_back(std::move(brief));
        }
        const Json archive = {{"path", path.string()}, {"line", 1}, {"offset", 0}, {"hash", std::move(hash)}};
        return {{"schema_version", 1},
                {"kind", "scan"},
                {"archive", archive},
                {"asset", asset},
                {"as_of_ms", captured},
                {"valid_until_ms", valid_until},
                {"freshness", freshness},
                {"spot_comparison_coverage", coverage},
                {"spreads", std::move(spreads)}};
    }
    if (field(report, "schema_version") != 2)
        throw std::runtime_error("decision requires a native routes JSON snapshot");
    if (!report.contains("budget"))
        throw std::runtime_error("decision requires a routes snapshot captured with --budget");
    const auto budget = decision_budget(report.at("budget"), "budget");
    const auto &mixed = field(research, "mixed_capacity");
    if (!mixed.is_object())
        throw std::runtime_error("snapshot has no mixed capacity evidence. Capture a budget snapshot with arb-check 1.6 or later");
    if (!field(mixed, "allocation_at_target").is_object() || !field(mixed, "allocation").is_object())
        throw std::runtime_error("snapshot has incomplete mixed capacity evidence");
    const auto budget_quote = decimal_text(budget);
    const auto &mixed_budget = field(mixed, "budget_quote");
    // Native snapshots expand the budget to fixed-point text, which can exceed the input parser's digit limit.
    if (mixed_budget != budget_quote) {
        if (decision_budget(mixed_budget, "mixed_capacity.budget_quote") != budget)
            throw std::runtime_error("snapshot budget disagrees with mixed_capacity.budget_quote");
        report["route_research"]["mixed_capacity"]["budget_quote"] = budget_quote;
    }

    const Json archive = {{"path", path.string()}, {"line", 1}, {"offset", 0}, {"hash", std::move(hash)}};
    return route_decision_receipt(report, archive, now_ms(), true);
}

Json indexed_route(const ArchiveParts &parts, const ArchivePart &route) {
    Json row = Json::object();
    for (const auto section : {"buy", "sell", "execution", "reporting", "rebalance"}) {
        const auto span = parts.child(route, section);
        if (!span)
            continue;
        if (auto value = parts.read(*span, 32768))
            row[section] = std::move(*value);
        else if (span->indexed()) {
            row[section] = indexed_outline(parts, *span, {"venue", "market_id", "quote", "status", "reason",
                                                         "return_currency"});
            for (const auto component : {"gross", "fee_adjusted", "valuation", "base_transfer", "return_transfer"}) {
                const auto detail = parts.child(*span, component);
                if (!detail)
                    continue;
                if (auto value = parts.read(*detail, 32768))
                    row[section][component] = std::move(*value);
                else if (detail->indexed())
                    row[section][component] = indexed_outline(parts, *detail, {"currency", "profit", "status", "reason"});
            }
        }
    }
    return row;
}

Json indexed_summary(const Options &o, Source &source, ArchiveParts &parts, const std::filesystem::path &path) {
    Summary summary(o);
    summary.total_bytes = source.size();
    summary.snapshot_record = summary.indexed_projection = true;
    summary.lines = 1;
    const Line line{"", 0, 1};
    const Locator loc(line, parts.hash());
    const auto &root = parts.root();
    if (auto report = parts.read(root, max_record)) {
        summary.indexed_projection = false;
        summary.scanned_bytes = source.size();
        summary.consume(*report, loc);
        parts.verify();
        return summary.output(path);
    }
    auto report = indexed_outline(parts, root, {"asset", "size", "as_of_ms", "report_quote", "quote_filter", "max_age_ms",
                                               "max_skew_ms", "fee_bps_per_leg", "acquisition", "spot_comparison_coverage"});
    if (const auto venues = parts.child(root, "venues")) {
        if (auto value = parts.read(*venues, max_record))
            report["venues"] = std::move(*value);
        else if (venues->indexed() && venues->kind == ArchivePartKind::array) {
            auto &sample = report["venues"] = Json::array();
            for (std::uint64_t i = 0; i < std::min<std::uint64_t>(venues->children, max_groups); ++i)
                if (const auto span = parts.child(*venues, i)) {
                    if (auto value = parts.read(*span, 32 * 1024))
                        sample[i] = std::move(*value);
                    else if (span->indexed())
                        sample[i] = indexed_outline(parts, *span, {"venue", "listed", "catalog_complete", "markets_omitted"});
                }
        }
    }

    const auto research = parts.child(root, "route_research");
    std::optional<ArchivePart> routes;
    if (research) {
        if (auto value = parts.read(*research, max_record))
            report["route_research"] = std::move(*value);
        else if (research->indexed()) {
            report["route_research"] = Json::object();
            if (const auto coverage = parts.child(*research, "coverage"))
                if (auto value = parts.read(*coverage, 32768))
                    report["route_research"]["coverage"] = std::move(*value);
            routes = parts.child(*research, "routes");
            if (routes)
                if (auto value = parts.read(*routes, max_record)) {
                    report["route_research"]["routes"] = std::move(*value);
                    routes.reset();
                }
        }
    }
    summary.consume(report, loc);
    if (routes && routes->kind == ArchivePartKind::array && routes->indexed()) {
        const auto prior = summary.candidates;
        for (std::uint64_t i = 0; i < std::min<std::uint64_t>(routes->children, max_groups); ++i)
            if (const auto span = parts.child(*routes, i)) {
                if (auto value = parts.read(*span, 256 * 1024))
                    summary.research_route(*value, loc, child("/route_research/routes", std::to_string(i)));
                else if (span->indexed())
                    summary.research_route(indexed_route(parts, *span), loc, child("/route_research/routes", std::to_string(i)));
            }
        if (summary.candidates > prior)
            summary.matched = 1;
    }
    parts.verify();
    return summary.output(path);
}

Json summarize(const Options &o, Source &source, const std::filesystem::path &path) {
    if (source.size() > max_record && source.size() <= max_scan)
        if (auto indexed = ArchiveParts::open(path, source.fd()))
            return indexed_summary(o, source, *indexed, path);
    Summary summary(o);
    summary.total_bytes = source.size();
    if (auto report = snapshot(source)) {
        summary.snapshot_record = true;
        summary.lines = 1;
        summary.scanned_bytes = source.size();
        summary.consume(report->node, Locator(report->line));
    } else {
        source.seek(0);
        Line line;
        while (summary.lines < max_lines && source.next(line, summary.lines + 1)) {
            ++summary.lines;
            if (line.oversized) {
                ++summary.oversized;
                summary.invalidate_books();
                continue;
            }
            if (blank(line.raw))
                continue;
            if (!line.terminated) {
                ++summary.unterminated;
                continue;
            }
            const auto record = parse_record(line.raw);
            if (!record.is_object()) {
                ++summary.malformed;
                summary.invalidate_books();
                continue;
            }
            summary.consume(record, Locator(line));
        }
        summary.scanned_bytes = source.position();
        summary.scan_limit = !source.at_end();
    }
    return summary.output(path);
}

// Tidy long-format projection of summary rows for desk reports.
void write_export(const Json &summary, const Options &o, std::ostream &out) {
    const char separator = o.format == "tsv" ? '\t' : ',';
    const auto cell = [&](const string &text) {
        if (separator == '\t')
            return text;
        if (text.find_first_of(",\"\n\r") == string::npos)
            return text;
        string quoted = "\"";
        for (const char c : text) {
            if (c == '"')
                quoted += '"';
            quoted += c;
        }
        return quoted + '"';
    };
    out << "line" << separator << "offset" << separator << "hash" << separator << "pointer" << separator
        << "kind" << separator << "field" << separator << "value\n";
    std::size_t written = 0;
    for (const auto &row : summary.at("rows")) {
        const auto &evidence = row.at("evidence");
        for (const auto &[name, value] : row.at("fields").items()) {
            const auto text = value.is_string() ? value.get<string>() : value.dump();
            const auto line = std::to_string(evidence.at("line").get<std::uint64_t>()) + separator +
                              std::to_string(evidence.at("offset").get<std::uint64_t>()) + separator +
                              cell(evidence.at("hash").get<string>()) + separator +
                              cell(evidence.at("pointer").get<string>()) + separator +
                              cell(row.at("kind").get<string>()) + separator + cell(name) + separator +
                              cell(text) + '\n';
            if (written + line.size() > o.bytes) {
                out << "#" << separator << "truncated" << separator << summary.at("rows").size()
                    << separator << "rows" << separator << "" << separator << "" << separator << "\n";
                return;
            }
            out << line;
            written += line.size();
        }
    }
}

struct Measure {
    // Keeping every value would make memory grow with the archive; a reservoir
    // keeps the quantiles exact below the cap and sampled above it.
    static constexpr std::size_t cap = 10000;
    std::vector<Rational> values;
    std::uint64_t seen = 0;
    void add(const Rational &value) {
        ++seen;
        if (values.size() < cap) {
            values.push_back(value);
            return;
        }
        std::uint64_t slot = seen;
        slot += 0x9e3779b97f4a7c15ULL;
        slot = (slot ^ (slot >> 30)) * 0xbf58476d1ce4e5b9ULL;
        slot = (slot ^ (slot >> 27)) * 0x94d049bb133111ebULL;
        slot ^= slot >> 31;
        slot %= seen;
        if (slot < cap)
            values[slot] = value;
    }
    Json report(const std::vector<double> &quantiles = {0.5, 0.9, 0.99}) const {
        if (values.empty())
            return {{"count", 0}};
        auto sorted = values;
        std::sort(sorted.begin(), sorted.end());
        const auto n = sorted.size();
        Json result = {{"count", seen}};
        if (seen > n)
            result["sampled"] = n;
        for (const double quantile : quantiles) {
            const auto rank = static_cast<std::size_t>(std::ceil(quantile * static_cast<double>(n)));
            std::ostringstream name;
            name << 'p' << quantile * 100;
            result[name.str()] = decimal_text(sorted[std::max<std::size_t>(rank, 1) - 1]);
        }
        result["max"] = decimal_text(sorted.back());
        return result;
    }
};

std::optional<Rational> measure(const Json &record, const char *key) {
    const auto item = record.find(key);
    if (item == record.end() || item->is_null())
        return std::nullopt;
    try {
        return parse_decimal(scalar(*item));
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

bool crossed_book(const Json &record) {
    try {
        const auto &bids = field(record, "bids"), &asks = field(record, "asks");
        if (!bids.is_array() || !asks.is_array() || bids.empty() || asks.empty())
            return false;
        return parse_decimal(scalar(bids.front().at(0))) >= parse_decimal(scalar(asks.front().at(0)));
    } catch (const std::exception &) {
        return false;
    }
}

// Profile a single JSON snapshot with the same measures as a capture.
Json document_statistics(const Json &node, const std::filesystem::path &path) {
    Measure gross, net;
    std::map<string, std::size_t> venue_books;
    std::size_t venues = 0, markets = 0, books = 0, trades = 0, spreads = 0, routes = 0;
    for (const auto &[key, value] : node.items()) {
        if (key == "spot_spreads" && value.is_array()) {
            spreads = value.size();
            for (const auto &row : value) {
                if (const auto v = measure(row, "gross_bps"))
                    gross.add(*v);
                if (const auto v = measure(row, "fee_adjusted_quote"))
                    net.add(*v);
            }
        } else if (key == "venues" && value.is_array()) {
            venues = value.size();
            for (const auto &venue : value) {
                for (const auto &market : field(venue, "markets")) {
                    ++markets;
                    if (field(market, "book").is_object()) {
                        ++books;
                        ++venue_books[string(word(venue, "venue"))];
                    }
                    trades += field(market, "tape").size();
                }
            }
        } else if (key == "route_research" && value.is_object()) {
            routes = field(value, "routes").size();
        }
    }
    Json venue_counts = Json::object();
    for (const auto &[name, count] : venue_books)
        venue_counts[name] = count;
    return {{"schema_version", 1}, {"source", path.string()}, {"format", "json"},
            {"scope", {{"records", 1}}},
            {"document", {{"venues", venues}, {"markets", markets}, {"books", books},
                          {"book_venues", std::move(venue_counts)}, {"tape_trades", trades},
                          {"spot_spreads", spreads}, {"route_rows", routes},
                          {"gross_bps", gross.report()}, {"fee_adjusted_quote", net.report()}}}};
}

// Aggregates a capture without retaining raw ladders or tape.
Json statistics(Source &source, const std::filesystem::path &path,
                  const std::vector<double> &quantiles = {0.5, 0.9, 0.99}) {
    // A native JSON snapshot is profiled as a document, not as a timeline.
    if (auto document = snapshot(source))
        return document_statistics(document->node, path);
    source.seek(0);
    std::map<string, std::size_t> events, venues;
    struct MidTrack {
        Rational last;
        Rational last_received;
        Rational sum_squared;
        std::size_t updates = 0, returns = 0, signs = 0, same_sign = 0;
        bool has_last = false, last_up = false, has_received = false;
    };
    std::map<string, MidTrack> mids;
    std::optional<std::int64_t> last_sequence;
    std::size_t sequence_gaps = 0, sequence_out_of_order = 0, sequence_duplicates = 0;
    std::map<string, std::int64_t> last_epoch;
    std::map<string, std::size_t> venue_epoch_changes;
    std::size_t epoch_changes = 0;
    Measure gross, net, durations, transit, skew, spread, microprice, effective, trade_size, mid_age;
    struct TradeVenue {
        std::size_t count = 0, buys = 0, sells = 0;
        Rational volume = 0, notional = 0;
    };
    std::map<string, TradeVenue> trade_venues;
    std::map<string, Measure> venue_transit;
    std::map<string, Measure> venue_spread;
    std::map<string, Measure> venue_cadence;
    std::map<string, Rational> venue_imbalance;
    std::map<string, std::size_t> venue_imbalance_count;
    struct Depth {
        Rational bid_base = 0, ask_base = 0, bid_quote = 0, ask_quote = 0;
    };
    std::map<int, Depth> depth;
    Rational imbalance_sum = 0;
    std::size_t imbalance_count = 0;
    std::size_t opened = 0, updated = 0, closed = 0, positive = 0;
    std::size_t trades = 0, buys = 0, sells = 0, books = 0, crossed = 0, missing_exchange = 0, duplicate_trades = 0;
    // Trade IDs are only needed for duplicate detection, so keep a 64-bit
    // hash: a million trades cost 8 MB instead of tens of MB of strings.
    std::set<std::uint64_t> trade_ids;
    Rational volume = 0, notional = 0;
    bool has_maximum = false;
    Rational maximum;
    Json maximum_evidence = nullptr;
    std::uint64_t lines = 0, records = 0, malformed = 0, oversized = 0, unterminated = 0;
    Line line;
    while (source.next(line, lines + 1)) {
        ++lines;
        if (line.oversized) {
            ++oversized;
            continue;
        }
        if (!line.terminated)
            ++unterminated;
        Json record;
        try {
            record = parse_record(line.raw);
        } catch (const std::exception &) {
            ++malformed;
            continue;
        }
        if (!record.is_object()) {
            ++malformed;
            continue;
        }
        ++records;
        if (record.contains("epoch") && record.at("epoch").is_number_integer()) {
            const auto epoch = record.at("epoch").get<std::int64_t>();
            const string feed = string(word(record, "venue"));
            if (const auto previous = last_epoch.find(feed);
                previous != last_epoch.end() && previous->second != epoch) {
                ++epoch_changes;
                ++venue_epoch_changes[feed];
            }
            last_epoch[feed] = epoch;
        }
        if (record.contains("seq") && record.at("seq").is_number_integer()) {
            const std::int64_t seq = record.at("seq").get<std::int64_t>();
            if (!last_sequence)
                last_sequence = seq;
            else if (seq < *last_sequence)
                ++sequence_out_of_order;
            else if (seq == *last_sequence)
                ++sequence_duplicates;
            else {
                if (seq > *last_sequence + 1)
                    ++sequence_gaps;
                last_sequence = seq;
            }
        }
        const auto event = record.contains("event") && record.at("event").is_string()
                               ? record.at("event").get<string>()
                               : string{};
        ++events[event];
        if (event == "opportunity") {
            const auto state = record.contains("state") && record.at("state").is_string()
                                   ? record.at("state").get<string>()
                                   : string{};
            if (state == "open")
                ++opened;
            else if (state == "update")
                ++updated;
            else if (state == "closed")
                ++closed;
            if (state == "closed") {
                const auto start = measure(record, "opened_ms"), end = measure(record, "as_of_ms");
                if (start && end && *end >= *start)
                    durations.add(*end - *start);
            }
        }
        if (event == "opportunity" || event == "spot_spread") {
            if (const auto value = measure(record, "gross_bps")) {
                gross.add(*value);
                if (!has_maximum || *value > maximum) {
                    has_maximum = true;
                    maximum = *value;
                    maximum_evidence = {{"value", decimal_text(*value)}, {"evidence", Locator(line).at()}};
                }
            }
            if (const auto value = measure(record, "fee_adjusted_quote")) {
                net.add(*value);
                if (*value > 0)
                    ++positive;
            }
            if (const auto value = measure(record, "snapshot_skew_ms"))
                skew.add(*value);
        } else if (event == "trade") {
            ++trades;
            if (record.contains("id") && record.at("id").is_string()) {
                std::uint64_t hash = 14695981039346656037ULL;
                for (const unsigned char byte : record.at("id").get<string>()) {
                    hash ^= byte;
                    hash *= 1099511628211ULL;
                }
                if (!trade_ids.insert(hash).second)
                    ++duplicate_trades;
            }
            const auto side = record.contains("side") && record.at("side").is_string()
                                  ? record.at("side").get<string>()
                                  : string{};
            if (side == "buy")
                ++buys;
            else if (side == "sell")
                ++sells;
            const auto amount = measure(record, "amount"), price = measure(record, "price");
            if (amount) {
                volume += *amount;
                trade_size.add(*amount);
            }
            if (amount && price)
                notional += *amount * *price;
            auto &venue_stats = trade_venues[string(word(record, "venue"))];
            ++venue_stats.count;
            if (side == "buy")
                ++venue_stats.buys;
            else if (side == "sell")
                ++venue_stats.sells;
            if (amount)
                venue_stats.volume += *amount;
            if (amount && price)
                venue_stats.notional += *amount * *price;
            // Effective spread: how far the fill price sits from the prevailing
            // mid, doubled to express it as a round-trip cost in bps.
            string market = string(word(record, "product"));
            if (market.empty())
                market = string(word(record, "native_market_id"));
            const auto book = mids.find(string(word(record, "venue")) + " " + market);
            const auto traded = measure(record, "time_ms");
            if (book != mids.end() && book->second.has_received && traded && *traded >= book->second.last_received)
                mid_age.add(*traded - book->second.last_received);
            if (price && book != mids.end() && book->second.has_last && book->second.last > 0) {
                Rational deviation = *price - book->second.last;
                if (deviation < 0)
                    deviation = -deviation;
                effective.add(2 * deviation / book->second.last * 10000);
            }
        } else if (event == "book") {
            ++books;
            if (record.contains("venue") && record.at("venue").is_string())
                ++venues[record.at("venue").get<string>()];
            const auto exchanged = measure(record, "exchange_ms"), received = measure(record, "received_ms");
            const string feed = string(word(record, "venue"));
            if (exchanged && received && *received >= *exchanged) {
                transit.add(*received - *exchanged);
                venue_transit[feed].add(*received - *exchanged);
            }
            if (!exchanged)
                ++missing_exchange;
            if (crossed_book(record))
                ++crossed;
            try {
                const auto &bids = field(record, "bids"), &asks = field(record, "asks");
                if (bids.is_array() && asks.is_array() && !bids.empty() && !asks.empty()) {
                    const Rational bid_price = parse_decimal(scalar(bids.front().at(0)));
                    const Rational ask_price = parse_decimal(scalar(asks.front().at(0)));
                    const Rational mid = (bid_price + ask_price) / 2;
                    if (bid_price > 0 && ask_price > 0 && mid > 0) {
                        const Rational spread_value = (ask_price - bid_price) / mid * 10000;
                        spread.add(spread_value);
                        venue_spread[feed].add(spread_value);
                        for (const int threshold : {10, 25, 50}) {
                            auto &bucket = depth[threshold];
                            for (const auto &level : bids) {
                                if (!level.is_array() || level.size() < 2)
                                    continue;
                                const Rational price = parse_decimal(scalar(level.at(0)));
                                const Rational qty = parse_decimal(scalar(level.at(1)));
                                if (price <= 0 || qty <= 0)
                                    continue;
                                const Rational distance = (mid - price) / mid * 10000;
                                if (distance > threshold)
                                    continue;
                                bucket.bid_base += qty;
                                bucket.bid_quote += qty * price;
                            }
                            for (const auto &level : asks) {
                                if (!level.is_array() || level.size() < 2)
                                    continue;
                                const Rational price = parse_decimal(scalar(level.at(0)));
                                const Rational qty = parse_decimal(scalar(level.at(1)));
                                if (price <= 0 || qty <= 0)
                                    continue;
                                const Rational distance = (price - mid) / mid * 10000;
                                if (distance > threshold)
                                    continue;
                                bucket.ask_base += qty;
                                bucket.ask_quote += qty * price;
                            }
                        }
                        if (bids.front().size() > 1 && asks.front().size() > 1) {
                            const Rational bid_qty = parse_decimal(scalar(bids.front().at(1)));
                            const Rational ask_qty = parse_decimal(scalar(asks.front().at(1)));
                            if (bid_qty > 0 && ask_qty > 0) {
                                const Rational imbalance = (bid_qty - ask_qty) / (bid_qty + ask_qty);
                                imbalance_sum += imbalance;
                                ++imbalance_count;
                                venue_imbalance[feed] += imbalance;
                                ++venue_imbalance_count[feed];
                                const Rational micro =
                                    (bid_price * ask_qty + ask_price * bid_qty) / (bid_qty + ask_qty);
                                microprice.add((micro - mid) / mid * 10000);
                            }
                        }
                    }
                    string market = string(word(record, "product"));
                    if (market.empty())
                        market = string(word(record, "native_market_id"));
                    auto &track = mids[string(word(record, "venue")) + " " + market];
                    ++track.updates;
                    if (track.has_last && track.last > 0) {
                        const Rational change = (mid - track.last) / track.last;
                        track.sum_squared += change * change;
                        ++track.returns;
                        if (change != 0) {
                            const bool up = change > 0;
                            if (track.signs && up == track.last_up)
                                ++track.same_sign;
                            ++track.signs;
                            track.last_up = up;
                        }
                    }
                    track.last = mid;
                    track.has_last = true;
                    const auto received = measure(record, "received_ms");
                    if (received) {
                        if (track.has_received && *received > track.last_received)
                            venue_cadence[feed].add(*received - track.last_received);
                        track.last_received = *received;
                        track.has_received = true;
                    }
                }
            } catch (const std::exception &) {
            }
        }
    }
    Json event_counts = Json::object();
    for (const auto &[name, count] : events)
        event_counts[name] = count;
    Json venue_counts = Json::object();
    for (const auto &[name, count] : venues)
        venue_counts[name] = count;
    Json volatility = Json::object();
    for (const auto &[name, track] : mids) {
        const auto value = std::sqrt(to_double(track.sum_squared)) * 10000;
        volatility[name] = {
            {"updates", track.updates},
            {"mid_volatility_bps", std::format("{:.6f}", value)},
            {"return_persistence",
             track.signs ? Json(std::format("{:.6f}", static_cast<double>(track.same_sign) / track.signs))
                         : Json(nullptr)}};
    }
    Json venue_trades = Json::object();
    for (const auto &[venue, traded] : trade_venues)
        venue_trades[venue] = {
            {"count", traded.count},
            {"buy", traded.buys},
            {"sell", traded.sells},
            {"base_volume", decimal_text(traded.volume)},
            {"quote_notional", decimal_text(traded.notional)},
            {"vwap", traded.volume > 0 ? Json(decimal_text(traded.notional / traded.volume))
                                       : Json(nullptr)}};
    Json venue_quality = Json::object();
    for (const auto &[venue, values] : venue_spread) {
        const auto counted = venue_imbalance_count.find(venue);
        const auto cadence = venue_cadence.find(venue);
        venue_quality[venue] = {
            {"spread_bps", values.report(quantiles)},
            {"update_interval_ms", cadence == venue_cadence.end() ? Json{{"count", 0}} : cadence->second.report(quantiles)},
            {"epoch_changes", venue_epoch_changes.contains(venue) ? venue_epoch_changes.at(venue) : 0},
            {"mean_top_imbalance",
             counted == venue_imbalance_count.end() || counted->second == 0
                 ? Json(nullptr)
                 : Json(decimal_text(venue_imbalance.at(venue) / Rational(counted->second)))}};
    }
    Json venue_transit_out = Json::object();
    for (const auto &[venue, values] : venue_transit)
        venue_transit_out[venue] = values.report(quantiles);
    Json depth_out = Json::object();
    for (const auto &[threshold, bucket] : depth) {
        depth_out[std::to_string(threshold)] = {
            {"bid_base", decimal_text(bucket.bid_base)}, {"ask_base", decimal_text(bucket.ask_base)},
            {"bid_quote", decimal_text(bucket.bid_quote)}, {"ask_quote", decimal_text(bucket.ask_quote)}};
    }
    return {
        {"schema_version", 1}, {"source", path.string()}, {"format", "ndjson"},
        {"scope", {{"lines", lines}, {"records", records}, {"malformed", malformed}, {"oversized", oversized},
                   {"unterminated", unterminated}}},
        {"event_counts", std::move(event_counts)},
        {"opportunities", {{"opened", opened}, {"updated", updated}, {"closed", closed},
                           {"still_open", opened > closed ? opened - closed : 0},
                           {"positive_after_fees", positive}, {"gross_bps", gross.report(quantiles)},
                           {"fee_adjusted_quote", net.report(quantiles)}, {"open_to_close_ms", durations.report(quantiles)},
                           {"snapshot_skew_ms", skew.report(quantiles)}, {"max_gross_bps", std::move(maximum_evidence)}}},
        {"trades", {{"count", trades}, {"buy", buys}, {"sell", sells}, {"duplicate_ids", duplicate_trades},
                    {"base_volume", decimal_text(volume)}, {"quote_notional", decimal_text(notional)},
                    {"vwap", volume > 0 ? Json(decimal_text(notional / volume)) : Json(nullptr)},
                    {"effective_spread_bps", effective.report(quantiles)},
                    {"mid_age_ms", mid_age.report(quantiles)},
                    {"by_venue", std::move(venue_trades)},
                    {"size", trade_size.report(quantiles)}}},
        {"books", {{"count", books}, {"venues", std::move(venue_counts)},
                   {"exchange_to_receive_ms", transit.report(quantiles)},
                   {"exchange_to_receive_by_venue", std::move(venue_transit_out)},
                   {"by_venue", std::move(venue_quality)},
                   {"missing_exchange_time", missing_exchange},
                   {"crossed_books", crossed}, {"epoch_changes", epoch_changes},
                   {"sequence_gaps", sequence_gaps},
                   {"sequence_out_of_order", sequence_out_of_order},
                   {"sequence_duplicates", sequence_duplicates},
                   {"spread_bps", spread.report(quantiles)},
                   {"microprice_vs_mid_bps", microprice.report(quantiles)},
                   {"top_imbalance", imbalance_count ? Json(decimal_text(imbalance_sum / imbalance_count))
                                                     : Json(nullptr)},
                   {"depth_bps", std::move(depth_out)}}},
        {"volatility", {{"venues", std::move(volatility)}}},
    };
}

std::optional<Millis> milliseconds(const Json &record, const char *key) {
    const auto item = record.find(key);
    if (item == record.end() || !item->is_number_integer())
        return std::nullopt;
    return item->get<Millis>();
}

std::uint64_t counter(const Json &record, const char *key) {
    const auto item = record.find(key);
    return item != record.end() && item->is_number_unsigned() ? item->get<std::uint64_t>() : 0;
}

struct ReplayBook {
    Json bids = Json::array(), asks = Json::array();
    Millis exchange_ms = 0, received_ms = 0, requested_ms = 0;
    std::uint64_t epoch = 0, seq = 0;
    string venue, operator_id, market_id, base, quote;
};

// Re-prices the latest saved book per market under new assumptions.
Json replay(const Options &o, Source &source, const std::filesystem::path &path) {
    std::map<string, ReplayBook> latest;
    Line line;
    std::uint64_t lines = 0, books = 0, malformed = 0;
    while (source.next(line, lines + 1)) {
        ++lines;
        if (line.oversized)
            continue;
        Json record;
        try {
            record = parse_record(line.raw);
        } catch (const std::exception &) {
            ++malformed;
            continue;
        }
        if (!record.is_object() || word(record, "event") != "book")
            continue;
        const auto &bids = field(record, "bids"), &asks = field(record, "asks");
        if (!bids.is_array() || !asks.is_array() || bids.empty() || asks.empty())
            continue;
        ReplayBook book;
        book.venue = string(word(record, "venue"));
        book.operator_id = string(word(record, "operator"));
        book.base = string(word(record, "base"));
        book.quote = string(word(record, "quote"));
        book.market_id = string(word(record, "native_market_id"));
        if (book.market_id.empty())
            book.market_id = string(word(record, "product"));
        if (book.venue.empty() || book.base.empty() || book.quote.empty() || book.market_id.empty()) {
            ++malformed;
            continue;
        }
        book.bids = bids;
        book.asks = asks;
        book.exchange_ms = milliseconds(record, "exchange_ms").value_or(0);
        book.received_ms = milliseconds(record, "received_ms").value_or(0);
        book.requested_ms = milliseconds(record, "requested_ms").value_or(book.received_ms);
        book.epoch = counter(record, "epoch");
        book.seq = counter(record, "seq");
        ++books;
        auto &slot = latest[book.venue + '/' + book.market_id];
        if (slot.market_id.empty() || book.epoch > slot.epoch ||
            (book.epoch == slot.epoch && book.seq >= slot.seq))
            slot = std::move(book);
    }
    if (latest.empty())
        throw std::invalid_argument("no usable book records in the capture");
    Millis as_of = o.as_of.value_or(0);
    if (!o.as_of) {
        for (const auto &[key, book] : latest)
            as_of = std::max(as_of, book.received_ms);
    }
    if (as_of <= 0)
        throw std::invalid_argument("cannot determine the capture time; pass --as-of-ms");
    std::vector<PriceInput> inputs;
    inputs.reserve(latest.size());
    for (const auto &[key, book] : latest) {
        Market market;
        market.id = book.market_id;
        market.base = book.base;
        market.quote = book.quote;
        market.type = "spot";
        // A capture does not record order permissions, so replay cannot confirm them.
        market.details = {{"taker_status", "unknown"}};
        Book priced;
        priced.bids = book.bids;
        priced.asks = book.asks;
        if (book.exchange_ms > 0)
            priced.exchange_ms = book.exchange_ms;
        priced.transport.requested_ms = book.requested_ms;
        priced.transport.received_ms = book.received_ms;
        inputs.push_back({book.venue, book.operator_id.empty() ? book.venue : book.operator_id,
                          std::move(market), std::move(priced)});
    }
    PricingOptions pricing;
    pricing.size = o.size;
    if (!o.fee_bps.empty())
        pricing.fee_bps = o.fee_bps;
    pricing.venue_fee_bps = o.venue_fees;
    pricing.maker = o.maker;
    if (!o.maker_fee_bps.empty())
        pricing.maker_fee_bps = o.maker_fee_bps;
    pricing.venue_maker_fee_bps = o.venue_maker_fees;
    pricing.venue_fee_currency = o.fee_currency;
    pricing.max_age_ms = static_cast<Millis>(o.max_age_ms);
    pricing.max_skew_ms = static_cast<Millis>(o.max_skew_ms);
    pricing.as_of = as_of;
    Json result = {{"schema_version", 1}, {"source", path.string()}, {"format", "ndjson"},
                   {"as_of_ms", as_of},
                   {"options", {{"size", o.size},
                                {"fee_bps", o.fee_bps.empty() ? Json(nullptr) : Json(o.fee_bps)},
                                {"venue_fees", o.venue_fees}, {"max_age_ms", o.max_age_ms},
                                {"max_skew_ms", o.max_skew_ms}}},
                   {"books_read", books}, {"malformed_records", malformed}, {"markets", latest.size()},
                   {"pricing", price_spreads(inputs, pricing)}};
    if (o.route) {
        string asset = o.asset;
        if (asset.empty()) {
            std::set<string> bases;
            for (const auto &[key, book] : latest)
                bases.insert(book.base);
            if (bases.size() != 1) {
                string choices;
                for (const auto &base : bases)
                    choices += (choices.empty() ? "" : ", ") + base;
                throw std::invalid_argument(
                    "--route needs --asset when the capture spans several base assets: " + choices);
            }
            asset = *bases.begin();
        }
        const std::optional<string> budget =
            o.budget.empty() ? std::nullopt : std::optional<string>(o.budget);
        auto routes = price_routes(inputs, pricing, asset, o.report_quote, {}, budget);
        if (budget) {
            routes["capacity"] = price_capacity(inputs, pricing, asset, o.report_quote, *budget);
            if (o.mixed)
                routes["mixed_capacity"] =
                    price_mixed_capacity(inputs, pricing, asset, o.report_quote, *budget, {}, false, nullptr);
        }
        result["route_research"] = std::move(routes);
        result["report_quote"] = o.report_quote;
    }
    if (o.premium) {
        if (o.asset.empty())
            throw std::invalid_argument("--premium needs --asset");
        result["premium"] = price_premium(inputs, pricing, o.asset, o.local_quote, o.reference_quote);
    }
    if (!o.sweep.empty()) {
        Json curve = Json::array();
        for (const auto &size : o.sweep) {
            auto options = pricing;
            options.size = size;
            const auto priced = price_spreads(inputs, options);
            const auto &coverage = priced.at("spot_comparison_coverage");
            const auto &rows = priced.at("spot_spreads");
            curve.push_back({{"size", size},
                             {"evaluated", coverage.at("evaluated")},
                             {"positive_gross", coverage.at("positive_gross")},
                             {"positive_after_fees", coverage.at("positive_after_assumed_fees")},
                             {"best_net", rows.empty() ? Json(nullptr) : rows.front().at("fee_adjusted_quote")}});
        }
        result["sweep"] = std::move(curve);
    }
    return result;
}

// The budget counts nested array members as well as top-level rows.
bool count_rows(const Json &value, std::size_t &remaining) {
    if (value.is_array()) {
        if (value.size() > remaining)
            return false;
        remaining -= value.size();
    }
    if (value.is_structured())
        for (const auto &item : value)
            if (!count_rows(item, remaining))
                return false;
    return true;
}

Json detail_envelope(const Json &locator, const Options &o, std::string_view format,
                     const std::filesystem::path &path) {
    if (!o.hash.empty() && locator.at("hash") != o.hash)
        throw std::runtime_error("record hash differs from the evidence locator");
    Json result = {{"schema_version", 1}, {"source", path.string()}, {"format", format},
                   {"evidence", locator},
                   // line_verified means the record was located by line number
                   // alone. offset_verified and hash_verified report the other
                   // parts of a supplied locator, or null when not supplied.
                   {"line_verified", o.offset && *o.offset != 0 ? Json(nullptr) : Json(true)},
                   {"offset_verified", o.offset ? Json(locator.at("offset") == *o.offset) : Json(nullptr)},
                   {"hash_verified", o.hash.empty() ? Json(nullptr) : Json(true)},
                   {"start", o.start}, {"next_start", nullptr}, {"truncated", false}};
    if (!within(result, o.bytes - 128))
        result["source"] = nullptr;
    if (!within(result, o.bytes - 128))
        return {{"schema_version", 1}, {"truncated", true}, {"reason", "locator_exceeds_byte_budget"}};
    return result;
}

template <typename ReadItem>
Json array_detail(Json result, const Options &o, std::uint64_t count, const ReadItem &read_item) {
    if (o.start > count)
        throw std::invalid_argument("--start is past the end of the array");
    result["total_rows"] = count;
    auto &rows = result["value"] = Json::array();
    std::size_t remaining = o.rows;
    std::uint64_t i = o.start;
    for (; i < count && remaining; ++i) {
        auto item = read_item(i);
        --remaining;
        if (!item || !count_rows(*item, remaining))
            break;
        rows.push_back(std::move(*item));
        if (!within(result, o.bytes - 100)) {
            rows.erase(rows.end() - 1);
            break;
        }
    }
    if (i < count) {
        result["truncated"] = true;
        if (i == o.start) {
            result["reason"] = "row_requires_a_narrower_pointer";
            result["row_pointer"] = child(o.pointer, std::to_string(i));
            if (!within(result, o.bytes))
                result.erase("row_pointer");
        } else
            result["next_start"] = i;
    }
    return result;
}

bool detail_child(Json &result, const Options &o, std::string_view name) {
    const auto pointer = child(o.pointer, name);
    if (pointer.size() > 2048)
        return true;
    auto &children = result.at("child_pointers");
    children.push_back(pointer);
    if (within(result, o.bytes))
        return children.size() < o.rows;
    children.erase(children.end() - 1);
    return false;
}

Json describe_detail(Json result, const Json &value, const Options &o) {
    if (!result.contains("evidence"))
        return result;
    if (value.is_array())
        return array_detail(std::move(result), o, value.size(), [&](auto i) -> std::optional<Json> {
            return std::optional<Json>(std::in_place, value.at(i));
        });
    if (o.start)
        throw std::invalid_argument("--start requires an array pointer");
    std::size_t remaining = o.rows;
    if (count_rows(value, remaining)) {
        result["value"] = value;
        if (within(result, o.bytes))
            return result;
        result.erase("value");
    }
    result["truncated"] = true;
    result["reason"] = value.is_object() ? "value_requires_a_narrower_pointer" : "value_exceeds_byte_budget";
    if (value.is_object()) {
        result["child_pointers"] = Json::array();
        for (auto it = value.begin(); it != value.end(); ++it)
            if (!detail_child(result, o, it.key()))
                break;
    }
    return result;
}

Json detail_value(const Json &record, const Line &line, const Options &o, std::string_view format,
                  const std::filesystem::path &path) {
    auto result = detail_envelope(Locator(line).at(o.pointer), o, format, path);
    const auto ptr = Json::json_pointer(o.pointer);
    const Json *value;
    try {
        value = &record.at(ptr);
    } catch (const Json::exception &) {
        throw std::runtime_error("JSON pointer does not identify a value in the evidence record");
    }
    return describe_detail(std::move(result), *value, o);
}

Json indexed_detail(ArchiveParts &parts, const Options &o, const std::filesystem::path &path) {
    const Line line{"", 0, 1};
    auto result = detail_envelope(Locator(line, parts.hash()).at(o.pointer), o, "json", path);
    if (!result.contains("evidence"))
        return result;
    const auto missing = [] { throw std::runtime_error("JSON pointer does not identify a value in the evidence record"); };
    std::vector<string> tokens;
    for (auto ptr = Json::json_pointer(o.pointer); !ptr.empty(); ptr.pop_back())
        tokens.push_back(ptr.back());
    ArchivePart part = parts.root();
    while (part.indexed() && !tokens.empty()) {
        const auto &token = tokens.back();
        std::optional<ArchivePart> next;
        if (part.kind == ArchivePartKind::array) {
            std::uint64_t index = 0;
            const auto [end, ec] = std::from_chars(token.data(), token.data() + token.size(), index);
            if (ec == std::errc{} && end == token.data() + token.size() &&
                (token.size() == 1 || token.front() != '0'))
                next = parts.child(part, index);
        } else if (part.kind == ArchivePartKind::object)
            next = parts.child(part, token);
        if (!next)
            missing();
        part = *next;
        tokens.pop_back();
    }
    if (const auto value = parts.read(part, max_record)) {
        const Json *selected = &*value;
        if (!tokens.empty()) {
            Json::json_pointer suffix;
            for (auto it = tokens.rbegin(); it != tokens.rend(); ++it)
                suffix /= *it;
            try {
                selected = &value->at(suffix);
            } catch (const Json::exception &) {
                missing();
            }
        }
        return describe_detail(std::move(result), *selected, o);
    }
    if (!tokens.empty())
        missing();
    if (part.kind == ArchivePartKind::array && part.indexed())
        return array_detail(std::move(result), o, part.children, [&](auto i) -> std::optional<Json> {
            const auto span = parts.child(part, i);
            return span ? parts.read(*span, max_record) : std::nullopt;
        });
    if (o.start)
        throw std::invalid_argument("--start requires an array pointer");
    result["truncated"] = true;
    result["reason"] = part.kind == ArchivePartKind::object ? "value_requires_a_narrower_pointer" :
                                                           "value_exceeds_byte_budget";
    if (part.kind == ArchivePartKind::object && part.indexed()) {
        result["child_pointers"] = Json::array();
        for (std::uint64_t i = 0; i < part.children && i < o.rows; ++i)
            if (const auto key = parts.key(part, i, 2048))
                if (!detail_child(result, o, *key))
                    break;
    }
    return result;
}

Json archive_detail(const Options &o, Source &source, const std::filesystem::path &path) {
    if (o.line == 1 && (!o.offset || *o.offset == 0)) {
        if (source.size() > max_record && source.size() <= max_scan)
            if (auto indexed = ArchiveParts::open(path, source.fd())) {
                auto result = indexed_detail(*indexed, o, path);
                indexed->verify();
                return result;
            }
        if (auto report = snapshot(source))
            return detail_value(report->node, report->line, o, "json", path);
    }

    const auto seek = o.offset.value_or(0);
    if ((!seek && o.offset && o.line != 1) || (seek && o.line == 1) || !source.boundary(seek))
        throw std::runtime_error("offset does not identify the start of an evidence record");
    source.seek(seek);
    Line line;
    if (o.offset) {
        source.next(line, o.line);
    } else {
        for (std::uint64_t i = 1; i <= o.line; ++i)
            if (!source.next(line, i))
                throw std::runtime_error("line is outside the evidence archive or scan limit");
    }
    if (line.oversized)
        throw std::runtime_error("evidence record exceeds the input record limit");
    if (!line.terminated)
        throw std::runtime_error("evidence record has no terminating newline");
    const auto record = parse_record(line.raw);
    if (!record.is_object())
        throw std::runtime_error("line does not contain a valid JSON evidence record");
    return detail_value(record, line, o, "ndjson", path);
}
} // namespace

Json inspect_tape(Source &source, const Options &o, const std::filesystem::path &path) {
    if (o.venue.empty())
        throw std::invalid_argument("evidence tape needs --venue ID");
    if (o.market.empty())
        throw std::invalid_argument("evidence tape needs --market NAME");
    const auto text_field = [](const Json &record, const char *key) {
        const auto found = record.find(key);
        return found != record.end() && found->is_string() ? found->get<string>() : string{};
    };
    std::deque<Json> prints;
    std::size_t matched = 0;
    std::uint64_t lines = 0;
    Line line;
    while (source.next(line, lines + 1)) {
        if (line.oversized)
            continue;
        Json record;
        try {
            record = parse_record(line.raw);
        } catch (const std::exception &) {
            continue;
        }
        if (!record.is_object() || text_field(record, "event") != "trade" ||
            text_field(record, "venue") != o.venue)
            continue;
        string market = text_field(record, "product");
        if (market.empty())
            market = text_field(record, "native_market_id");
        if (market != o.market)
            continue;
        ++matched;
        prints.push_back(Json{{"time_ms", record.value("time_ms", Json(nullptr))},
                              {"side", record.value("side", Json(nullptr))},
                              {"amount", record.value("amount", Json(nullptr))},
                              {"price", record.value("price", Json(nullptr))},
                              {"id", record.value("id", Json(nullptr))}});
        if (prints.size() > o.prints)
            prints.pop_front();
    }
    Json rows = Json::array();
    for (auto &print : prints)
        rows.push_back(std::move(print));
    return Json{{"schema_version", 1}, {"source", path.string()}, {"venue", o.venue},
                {"market", o.market}, {"matched", matched}, {"trades", std::move(rows)}};
}

Json inspect_book(Source &source, const Options &o, const std::filesystem::path &path) {
    if (!o.all && o.venue.empty())
        throw std::invalid_argument("evidence book needs --venue ID");
    if (!o.all && o.market.empty())
        throw std::invalid_argument("evidence book needs --market NAME");
    const auto text_field = [](const Json &record, const char *key) {
        const auto found = record.find(key);
        return found != record.end() && found->is_string() ? found->get<string>() : string{};
    };
    struct Saved {
        Json bids = Json::array(), asks = Json::array();
        Millis received = 0;
    };
    std::map<std::pair<string, string>, Saved> saved;
    std::uint64_t lines = 0;
    Line line;
    while (source.next(line, lines + 1)) {
        if (line.oversized)
            continue;
        Json record;
        try {
            record = parse_record(line.raw);
        } catch (const std::exception &) {
            continue;
        }
        if (!record.is_object() || text_field(record, "event") != "book")
            continue;
        const string venue = text_field(record, "venue");
        if (!o.all && venue != o.venue)
            continue;
        string market = text_field(record, "product");
        if (market.empty())
            market = text_field(record, "native_market_id");
        if (!o.all && market != o.market)
            continue;
        auto &book = saved[{venue, market}];
        if (record.contains("bids") && record.at("bids").is_array())
            book.bids = record.at("bids");
        if (record.contains("asks") && record.at("asks").is_array())
            book.asks = record.at("asks");
        if (record.contains("received_ms") && record.at("received_ms").is_number_integer())
            book.received = record.at("received_ms").get<Millis>();
    }
    if (saved.empty())
        throw std::runtime_error(o.all ? "no books in " + path.string()
                                       : "no book for " + o.venue + " " + o.market + " in " + path.string());
    const auto best_price = [](const Json &levels) {
        try {
            if (!levels.empty() && levels.front().is_array())
                return parse_decimal(scalar(levels.front().at(0)));
        } catch (const std::exception &) {
        }
        return Rational(0);
    };
    const auto ladder = [&](const Json &levels) {
        Json rows = Json::array();
        Rational cumulative = 0;
        std::size_t shown = 0;
        for (const auto &level : levels) {
            if (shown == o.levels)
                break;
            if (!level.is_array() || level.size() < 2)
                continue;
            Rational price, amount;
            try {
                price = parse_decimal(scalar(level.at(0)));
                amount = parse_decimal(scalar(level.at(1)));
            } catch (const std::exception &) {
                continue;
            }
            if (price <= 0 || amount <= 0)
                continue;
            cumulative += amount;
            rows.push_back(Json{{"price", decimal_text(price)},
                                {"amount", decimal_text(amount)},
                                {"cumulative", decimal_text(cumulative)}});
            ++shown;
        }
        return rows;
    };
    const auto summary = [&](const string &venue, const string &market, const Saved &book) {
        const Rational best_bid = best_price(book.bids), best_ask = best_price(book.asks);
        const Rational mid = best_bid > 0 && best_ask > 0 ? (best_bid + best_ask) / 2 : Rational(0);
        const Rational spread = mid > 0 ? (best_ask - best_bid) / mid * 10000 : Rational(0);
        return Json{{"venue", venue},
                    {"market", market},
                    {"received_ms", book.received},
                    {"best_bid", best_bid > 0 ? Json(decimal_text(best_bid)) : Json(nullptr)},
                    {"best_ask", best_ask > 0 ? Json(decimal_text(best_ask)) : Json(nullptr)},
                    {"mid", mid > 0 ? Json(decimal_text(mid)) : Json(nullptr)},
                    {"spread_bps", mid > 0 ? Json(decimal_text(spread)) : Json(nullptr)},
                    {"bid_levels", book.bids.size()},
                    {"ask_levels", book.asks.size()}};
    };
    if (o.all) {
        Json rows = Json::array();
        for (const auto &[key, book] : saved)
            rows.push_back(summary(key.first, key.second, book));
        return Json{{"schema_version", 1}, {"source", path.string()}, {"books", std::move(rows)}};
    }
    const auto &book = saved.begin()->second;
    Json result = summary(o.venue, o.market, book);
    result.update(Json{{"schema_version", 1}, {"source", path.string()}});
    result["bids"] = ladder(book.bids);
    result["asks"] = ladder(book.asks);
    return result;
}

Json walk_book(Source &source, const Options &o, const std::filesystem::path &path) {
    if (o.market.empty())
        throw std::invalid_argument("evidence walk needs --market NAME");
    const Rational size = parse_decimal(o.size);
    const Rational fee_bps = o.fee_bps.empty() ? Rational(0) : parse_decimal(o.fee_bps);
    std::map<string, string> default_fees;
    if (o.fees) {
        PricingOptions pricing;
        Json provenance = Json::object();
        apply_fee_defaults(pricing, provenance, "0");
        default_fees = std::move(pricing.venue_fee_bps);
    }
    const auto fee_source = [&](const string &venue) -> const char * {
        if (o.venue_fees.contains(venue))
            return "override";
        if (default_fees.contains(venue))
            return "default";
        return "uniform";
    };
    const auto fee_for = [&](const string &venue) {
        if (const auto found = o.venue_fees.find(venue); found != o.venue_fees.end())
            return parse_decimal(found->second);
        if (const auto found = default_fees.find(venue); found != default_fees.end())
            return parse_decimal(found->second);
        return fee_bps;
    };
    const bool buying = o.side != "sell";
    const auto text_field = [](const Json &record, const char *key) {
        const auto found = record.find(key);
        return found != record.end() && found->is_string() ? found->get<string>() : string{};
    };
    struct SavedBook {
        Json bids = Json::array(), asks = Json::array();
        Millis received = 0;
    };
    std::map<string, SavedBook> saved;
    std::uint64_t lines = 0;
    Line line;
    while (source.next(line, lines + 1)) {
        if (line.oversized)
            continue;
        Json record;
        try {
            record = parse_record(line.raw);
        } catch (const std::exception &) {
            continue;
        }
        if (!record.is_object() || text_field(record, "event") != "book")
            continue;
        const string venue = text_field(record, "venue");
        if (!o.venue.empty() && venue != o.venue)
            continue;
        string market = text_field(record, "product");
        if (market.empty())
            market = text_field(record, "native_market_id");
        if (market != o.market)
            continue;
        auto &book = saved[venue];
        if (record.contains("bids") && record.at("bids").is_array())
            book.bids = record.at("bids");
        if (record.contains("asks") && record.at("asks").is_array())
            book.asks = record.at("asks");
        if (record.contains("received_ms") && record.at("received_ms").is_number_integer())
            book.received = record.at("received_ms").get<Millis>();
    }
    if (saved.empty())
        throw std::runtime_error("no book for " + (o.venue.empty() ? string{} : o.venue + " ") + o.market +
                                 " in " + path.string());
    if (o.plan) {
        struct Level {
            Rational price, amount;
            string venue;
        };
        std::vector<Level> levels;
        for (const auto &[venue, book] : saved) {
            for (const auto &level : buying ? book.asks : book.bids) {
                if (!level.is_array() || level.size() < 2)
                    continue;
                Rational price, amount;
                try {
                    price = parse_decimal(scalar(level.at(0)));
                    amount = parse_decimal(scalar(level.at(1)));
                } catch (const std::exception &) {
                    continue;
                }
                if (price <= 0 || amount <= 0)
                    continue;
                levels.push_back({price, amount, venue});
            }
        }
        std::sort(levels.begin(), levels.end(), [&](const Level &left, const Level &right) {
            Rational left_price, right_price;
            if (buying) {
                left_price = left.price * (1 + fee_for(left.venue) / 10000);
                right_price = right.price * (1 + fee_for(right.venue) / 10000);
            } else {
                left_price = left.price * (1 - fee_for(left.venue) / 10000);
                right_price = right.price * (1 - fee_for(right.venue) / 10000);
            }
            return buying ? left_price < right_price : left_price > right_price;
        });
        Rational remaining = size, total = 0, worst = 0;
        std::map<string, std::pair<Rational, Rational>> allocation;
        for (const auto &level : levels) {
            if (remaining == 0)
                break;
            const Rational take = level.amount < remaining ? level.amount : remaining;
            allocation[level.venue].first += take;
            allocation[level.venue].second += take * level.price;
            total += take * level.price;
            remaining -= take;
            worst = level.price;
        }
        Json plan = Json::array();
        Rational fee = 0;
        for (const auto &[venue, leg] : allocation) {
            const Rational leg_fee = leg.second * fee_for(venue) / 10000;
            fee += leg_fee;
            Rational leg_net;
            if (buying)
                leg_net = leg.second + leg_fee;
            else
                leg_net = leg.second - leg_fee;
            plan.push_back(Json{{"venue", venue},
                                {"filled", decimal_text(leg.first)},
                                {"notional", decimal_text(leg.second)},
                                {"average_price",
                                 leg.first > 0 ? Json(decimal_text(leg.second / leg.first)) : Json(nullptr)},
                                {"fee_quote", decimal_text(leg_fee)},
                                {"net_quote", decimal_text(leg_net)}});
        }
        const Rational filled = size - remaining;
        Rational net_quote;
        if (buying)
            net_quote = total + fee;
        else
            net_quote = total - fee;
        return Json{{"schema_version", 1},
                    {"source", path.string()},
                    {"market", o.market},
                    {"side", buying ? "buy" : "sell"},
                    {"size", decimal_text(size)},
                    {"fee_bps", decimal_text(fee_bps)},
                    {"plan", std::move(plan)},
                    {"filled", decimal_text(filled)},
                    {"remaining", decimal_text(remaining)},
                    {"notional", decimal_text(total)},
                    {"average_price", filled > 0 ? Json(decimal_text(total / filled)) : Json(nullptr)},
                    {"worst_price", filled > 0 ? Json(decimal_text(worst)) : Json(nullptr)},
                    {"fee_quote", decimal_text(fee)},
                    {"net_quote", decimal_text(net_quote)}};
    }
    const auto walk_one = [&](const SavedBook &book, const string &venue) {
        const Json &levels = buying ? book.asks : book.bids;
        Rational remaining = size, filled = 0, notional = 0, worst = 0;
        Json fills = Json::array();
        for (const auto &level : levels) {
            if (remaining == 0)
                break;
            if (!level.is_array() || level.size() < 2)
                continue;
            Rational price, amount;
            try {
                price = parse_decimal(scalar(level.at(0)));
                amount = parse_decimal(scalar(level.at(1)));
            } catch (const std::exception &) {
                continue;
            }
            if (price <= 0 || amount <= 0)
                continue;
            const Rational take = amount < remaining ? amount : remaining;
            fills.push_back(Json{{"price", decimal_text(price)}, {"amount", decimal_text(take)}});
            notional += take * price;
            filled += take;
            remaining -= take;
            worst = price;
        }
        Rational best_bid = 0, best_ask = 0;
        try {
            if (!book.bids.empty() && book.bids.front().is_array() && book.bids.front().size() >= 1)
                best_bid = parse_decimal(scalar(book.bids.front().at(0)));
            if (!book.asks.empty() && book.asks.front().is_array() && book.asks.front().size() >= 1)
                best_ask = parse_decimal(scalar(book.asks.front().at(0)));
        } catch (const std::exception &) {
        }
        const Rational mid = best_bid > 0 && best_ask > 0 ? (best_bid + best_ask) / 2 : Rational(0);
        const Rational average = filled > 0 ? notional / filled : Rational(0);
        Rational slippage = 0;
        if (mid > 0 && filled > 0)
            slippage = (buying ? average - mid : mid - average) / mid * 10000;
        const Rational fee = notional * fee_for(venue) / 10000;
        Rational net_quote;
        if (buying)
            net_quote = notional + fee;
        else
            net_quote = notional - fee;
        return Json{{"received_ms", book.received},
                    {"fee_bps", decimal_text(fee_for(venue))},
                    {"fee_source", fee_source(venue)},
                    {"fee_quote", decimal_text(fee)},
                    {"net_quote", decimal_text(net_quote)},
                    {"best_bid", best_bid > 0 ? Json(decimal_text(best_bid)) : Json(nullptr)},
                    {"best_ask", best_ask > 0 ? Json(decimal_text(best_ask)) : Json(nullptr)},
                    {"mid", mid > 0 ? Json(decimal_text(mid)) : Json(nullptr)},
                    {"filled", decimal_text(filled)},
                    {"remaining", decimal_text(remaining)},
                    {"notional", decimal_text(notional)},
                    {"average_price", filled > 0 ? Json(decimal_text(average)) : Json(nullptr)},
                    {"worst_price", filled > 0 ? Json(decimal_text(worst)) : Json(nullptr)},
                    {"slippage_bps", filled > 0 && mid > 0 ? Json(decimal_text(slippage)) : Json(nullptr)},
                    {"fills", std::move(fills)}};
    };
    if (!o.venue.empty()) {
        auto receipt = walk_one(saved.at(o.venue), o.venue);
        receipt.update(Json{{"schema_version", 1},
                            {"source", path.string()},
                            {"venue", o.venue},
                            {"market", o.market},
                            {"side", buying ? "buy" : "sell"},
                            {"size", decimal_text(size)}});
        return receipt;
    }
    // Cross-venue ranking: the best executable average first for the side.
    struct Ranked {
        bool priced;
        Rational average;
        Json row;
    };
    std::vector<Ranked> ranked;
    for (const auto &[venue, book] : saved) {
        Json row = walk_one(book, venue);
        row["venue"] = venue;
        const bool priced = !row.at("average_price").is_null();
        row["complete"] = priced && parse_decimal(row.at("filled").get<string>()) == size;
        Rational rank = 0;
        if (priced) {
            const Rational filled = parse_decimal(row.at("filled").get<string>());
            rank = filled > 0 ? parse_decimal(row.at("net_quote").get<string>()) / filled
                              : parse_decimal(row.at("average_price").get<string>());
        }
        ranked.push_back({priced, rank, std::move(row)});
    }
    std::sort(ranked.begin(), ranked.end(), [buying](const Ranked &left, const Ranked &right) {
        if (left.priced != right.priced)
            return left.priced;
        return buying ? left.average < right.average : left.average > right.average;
    });
    Json venues = Json::array();
    for (auto &item : ranked)
        venues.push_back(std::move(item.row));
    return Json{{"schema_version", 1}, {"source", path.string()}, {"market", o.market},
                {"side", buying ? "buy" : "sell"}, {"size", decimal_text(size)},
                {"fee_bps", decimal_text(fee_bps)}, {"venues", std::move(venues)}};
}

int run_evidence(const std::vector<std::string> &args, std::ostream &out, std::ostream &err) {
    try {
        if (args.size() == 2 && (args[1] == "--help" || args[1] == "-h")) {
            static const std::map<string, string> usage = {
                {"summary", "Usage: arb-check evidence summary FILE [--event EVENT] [--venue ID] "
                            "[--max-rows N] [--max-bytes N]\n"},
                {"detail", "Usage: arb-check evidence detail FILE --line N [--offset BYTE] [--hash HASH] "
                           "[--pointer JSON_POINTER] [--start N] [--max-rows N] [--max-bytes N]\n"},
                {"decision", "Usage: arb-check evidence decision FILE [--max-bytes N]\n"
                             "Read a saved routes budget snapshot and check its freshness at read time.\n"},
                {"stats", "Usage: arb-check evidence stats FILE [--max-bytes N]\n"
                          "Aggregate a capture, or profile a JSON snapshot.\n"},
                {"tape", "Usage: arb-check evidence tape FILE --venue ID --market NAME [--trades N]\n"
                         "Show the most recent trade prints for one market.\n"},
                {"book", "Usage: arb-check evidence book FILE --venue ID --market NAME [--levels N]\n"
                         "Show the latest saved ladder for one market with cumulative depth.\n"},
                {"walk", "Usage: arb-check evidence walk FILE --venue ID --market NAME [--side buy|sell] "
                         "[--size DECIMAL] [--fee-bps DECIMAL]\n"
                         "Walk the latest saved book for one market and return an execution receipt.\n"},
                {"export", "Usage: arb-check evidence export FILE [--format csv|tsv] [--event EVENT] "
                           "[--venue ID] [--max-bytes N]\n"
                           "Project summary rows as a tidy table for desk reports.\n"},
                {"replay", "Usage: arb-check evidence replay FILE [--size DECIMAL] [--fee-bps DECIMAL] "
                           "[--venue-fee ID=BPS] [--maker [--maker-fee-bps DECIMAL] "
                           "[--venue-maker-fee ID=BPS]] [--fee-currency ID=base|quote] [--max-age-ms N] "
                           "[--max-skew-ms N] [--as-of-ms N] "
                           "[--sweep S1,S2,...] [--route [--budget DECIMAL] [--report-quote QUOTE] "
                           "[--asset ASSET] [--mixed]] [--premium [--local-quote QUOTE] "
                           "[--reference-quote QUOTE]]\n"
                           "Re-price the latest saved book per market under new assumptions, optionally "
                           "running the route planner offline.\n"},
            };
            if (const auto found = usage.find(args[0]); found != usage.end()) {
                out << found->second;
                return 0;
            }
        }
        const auto o = options(args);
        const auto path = std::filesystem::absolute(o.file);
        Source source(path.string());
        Json value;
        switch (o.mode) {
        case Mode::summary:
            value = summarize(o, source, path);
            break;
        case Mode::detail:
            value = archive_detail(o, source, path);
            break;
        case Mode::decision:
            value = decision(source, path);
            break;
        case Mode::stats:
            value = statistics(source, path, o.quantiles);
            break;
        case Mode::replay:
            value = replay(o, source, path);
            break;
        case Mode::walk:
            value = walk_book(source, o, path);
            break;
        case Mode::book:
            value = inspect_book(source, o, path);
            break;
        case Mode::tape:
            value = inspect_tape(source, o, path);
            break;
        case Mode::project:
            write_export(summarize(o, source, path), o, out);
            return 0;
        }
        source.verify();
        auto encoded = encode(value);
        if (o.mode == Mode::stats && encoded.size() >= o.bytes) {
            // Shed the secondary sections before failing the whole read.
            for (const char *section : {"books", "trades", "event_counts", "opportunities"}) {
                if (!value.contains(section))
                    continue;
                value.erase(section);
                value["truncated"] = true;
                encoded = encode(value);
                if (encoded.size() < o.bytes)
                    break;
            }
        }
        if (encoded.size() >= o.bytes)
            throw std::runtime_error("cannot encode result within the requested byte limit");
        out << encoded << '\n';
        if (!out)
            throw std::runtime_error("cannot write evidence result");
        return 0;
    } catch (const std::exception &e) {
        // Status 2 for a command line that cannot be run, 1 for a file that cannot be read. The
        // line is JSON like the result, except for `export`, which prints a table.
        string command = "evidence";
        if (!args.empty() && std::ranges::find(subcommands, std::string_view(args[0])) != std::end(subcommands))
            command += " " + args[0];
        cli::write(err, cli::describe(e, command), args.empty() || args[0] != "export");
        return dynamic_cast<const std::invalid_argument *>(&e) ? 2 : 1;
    }
}

} // namespace arb
