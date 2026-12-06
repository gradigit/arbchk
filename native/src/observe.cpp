#include "arb/observe.hpp"
#include "arb/evidence.hpp"
#include "diagnostic_text.hpp"

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <ostream>
#include <sstream>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace arb {
namespace {
namespace fs = std::filesystem;

constexpr std::size_t max_record = 8 * 1024 * 1024;
constexpr std::size_t summary_budget = 8192;
constexpr std::size_t output_budget = 32768;

fs::path observation_root() {
    if (const char *xdg = std::getenv("XDG_STATE_HOME"); xdg && fs::path(xdg).is_absolute())
        return fs::path(xdg) / "arbchk" / "observations";
    const char *home = std::getenv("HOME");
    if (!home || !fs::path(home).is_absolute())
        throw std::runtime_error("no state directory for live observations");
    return fs::path(home) / ".local" / "state" / "arbchk" / "observations";
}

[[noreturn]] void file_error(const char *message) {
    throw std::system_error(errno, std::generic_category(), message);
}

class Archive {
  public:
    explicit Archive(const fs::path &root) {
        fs::create_directories(root);
        auto pattern = (fs::absolute(root) / "run-XXXXXX").string();
        path = (fs::path(pattern) / "live.ndjson").string();
        const auto source_bytes = Json(path).dump().size();
        if (source_bytes + summary_budget + 1024 > output_budget)
            throw std::runtime_error("observation archive path exceeds the summary byte budget");
        if (!::mkdtemp(pattern.data()))
            file_error("create private observation directory");
        path.replace(0, pattern.size(), pattern);
        fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd_ == -1) {
            const int saved = errno;
            ::rmdir(pattern.c_str());
            errno = saved;
            file_error("create observation archive");
        }
    }

    ~Archive() {
        if (fd_ >= 0)
            ::close(fd_);
    }
    Archive(const Archive &) = delete;
    Archive &operator=(const Archive &) = delete;

    void append(const string &line) {
        std::size_t sent = 0;
        while (sent < line.size()) {
            const auto n = ::write(fd_, line.data() + sent, line.size() - sent);
            if (n > 0) {
                sent += static_cast<std::size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR)
                continue;
            const int saved = n == 0 ? EIO : errno;
            if (sent) {
                int rc;
                do {
                    rc = ::ftruncate(fd_, static_cast<off_t>(bytes));
                } while (rc == -1 && errno == EINTR);
                if (rc == -1)
                    file_error("roll back incomplete observation record");
            }
            errno = saved;
            file_error("write observation archive");
        }
        bytes += line.size();
        ++records;
    }

    void seal() {
        const char *failure = nullptr;
        int error = 0;
        if (::fchmod(fd_, 0400) == -1) {
            failure = "make observation archive read-only";
            error = errno;
        }
        int rc;
        do {
            rc = ::fsync(fd_);
        } while (rc == -1 && errno == EINTR);
        if (rc == -1 && !failure) {
            failure = "sync observation archive";
            error = errno;
        }
        const auto fd = std::exchange(fd_, -1);
        if (::close(fd) == -1 && !failure) {
            failure = "close observation archive";
            error = errno;
        }
        if (failure)
            throw std::system_error(error, std::generic_category(), failure);
    }

    string path;
    std::uint64_t bytes = 0, records = 0;

  private:
    int fd_ = -1;
};

void diagnostic(std::ostream &err, std::string_view message) {
    err << "arb-check: observe: " << detail::diagnostic_text(message.substr(0, 512)) << '\n';
}

int capture(const fs::path &root, const detail::ObservationLimits &limits, std::ostream &out, std::ostream &err,
            const detail::LiveProducer &produce, std::atomic_bool &stop, const std::atomic_int &received_signal) {
    Archive archive(root);
    const char *issue = nullptr;
    string failure;
    bool has_start = false, ends_with_summary = false;
    auto fail = [&](const char *reason) {
        issue = reason;
        stop.store(true);
        return false;
    };
    const auto sink = [&](const Json &record) {
        if (issue)
            return false;
        if (archive.records == limits.records)
            return fail("record_limit");
        string line;
        try {
            line = record.dump();
            if (line.size() > max_record)
                return fail("record_size_limit");
            line.push_back('\n');
        } catch (const std::exception &e) {
            failure = e.what();
            return fail("serialization_failed");
        }
        if (line.size() > limits.bytes - archive.bytes)
            return fail("byte_limit");
        try {
            archive.append(line);
        } catch (const std::exception &e) {
            failure = e.what();
            return fail("write_failed");
        }
        const auto event = record.find("event");
        if (archive.records == 1)
            has_start = event != record.end() && *event == "start";
        ends_with_summary = event != record.end() && *event == "summary";
        return true;
    };

    int producer_exit = 1;
    try {
        producer_exit = produce(sink, stop);
    } catch (const std::invalid_argument &e) {
        diagnostic(err, e.what());
        producer_exit = 2;
        if (!issue)
            issue = "invalid_session";
    } catch (const std::exception &e) {
        diagnostic(err, e.what());
        if (!issue)
            issue = "producer_failed";
    }
    if (!issue && (!has_start || !ends_with_summary))
        issue = "incomplete_stream";
    if (!failure.empty())
        diagnostic(err, failure);
    try {
        archive.seal();
    } catch (const std::exception &e) {
        diagnostic(err, e.what());
        if (!issue)
            issue = "seal_failed";
    }

    std::ostringstream summary;
    const int evidence_exit = run_evidence({"summary", archive.path, "--max-bytes", std::to_string(summary_budget)},
                                           summary, err);
    auto report = evidence_exit == 0 ? Json::parse(summary.str()) : Json::object();
    report["schema_version"] = 1;
    report["source"] = archive.path;
    if (issue || evidence_exit != 0)
        report["coverage"]["status"] = archive.records ? "partial" : "unavailable";
    if (!has_start)
        report["coverage"]["missing_start"] = true;
    if (!ends_with_summary)
        report["coverage"]["missing_summary"] = true;
    const int signal = received_signal.load();
    report["observation"] = {{"capture_status", issue ? (archive.records ? "partial" : "unavailable") : "complete"},
                             {"reason", issue ? Json(issue) : Json(nullptr)},
                             {"bytes", archive.bytes}, {"records", archive.records},
                             {"producer_exit", producer_exit}, {"evidence_exit", evidence_exit},
                             {"signal", signal ? Json(signal) : Json(nullptr)}};
    const auto encoded = report.dump(-1, ' ', false, Json::error_handler_t::replace);
    try {
        out << encoded << '\n' << std::flush;
    } catch (const std::ios_base::failure &) {
        // The archive is already closed and can be retrieved via stderr.
    }
    if (!out) {
        err << "arb-check: observe: cannot write evidence summary, saved archive at "
            << Json(archive.path).dump(-1, ' ', true, Json::error_handler_t::replace)
            << '\n';
        return 1;
    }
    if (issue || evidence_exit != 0)
        return producer_exit ? producer_exit : 1;
    return signal ? 128 + signal : producer_exit;
}
} // namespace

int detail::observe_with(const fs::path &root, const ObservationLimits &limits, std::ostream &out, std::ostream &err,
                         const LiveProducer &produce) {
    const ObservationLimits maximum;
    if (!limits.bytes || limits.bytes > maximum.bytes || !limits.records || limits.records > maximum.records) {
        diagnostic(err, "invalid observation archive limits");
        return 2;
    }
    try {
        return run_interruptible_live([&](auto &stop, const auto &signal) {
            return capture(root, limits, out, err, produce, stop, signal);
        });
    } catch (const std::exception &e) {
        diagnostic(err, e.what());
        return 1;
    }
}

int observe(const std::vector<Adapter> &venues, const ScanOptions &scan, const LiveOptions &live,
            std::ostream &out, std::ostream &err) {
    if (live.seconds < 0 || live.events < 0 || (!live.seconds && !live.events)) {
        diagnostic(err, "observation requires a positive duration or event limit");
        return 2;
    }
    try {
        return detail::observe_with(observation_root(), {}, out, err, [&](const LiveSink &sink, const auto &stop) {
            return run_live(venues, scan, live, sink, stop);
        });
    } catch (const std::exception &e) {
        diagnostic(err, e.what());
        return 1;
    }
}
} // namespace arb
