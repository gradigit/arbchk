#include "arb/evidence.hpp"
#include "arb/observe.hpp"

#include <algorithm>
#include <csignal>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
using arb::Json;
using arb::LiveSink;
using arb::string;

void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

struct Scratch {
    Scratch() {
        auto pattern = (fs::temp_directory_path() / "arb-observe-XXXXXX").string();
        if (!::mkdtemp(pattern.data()))
            throw std::runtime_error("cannot make observation test scratch directory");
        path = pattern;
    }

    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }

    fs::path path;
};

const Json start = {{"event", "start"}, {"seq", 1}, {"asset", "BTC"}};
const Json print = {{"event", "trade"}, {"seq", 2}, {"venue", "binance"}, {"price", "12.340000000001"},
                    {"raw_payload", string(32'768, 'z')}};

Json summary(int seq, const char *status, const char *reason) {
    return {{"event", "summary"}, {"seq", seq}, {"status", status}, {"reason", reason}};
}

Json observe(const Scratch &scratch, const arb::detail::LiveProducer &producer, int expected_exit,
             const arb::detail::ObservationLimits &limits = {}, bool expect_diagnostic = false) {
    std::ostringstream out, err;
    const auto exit = arb::detail::observe_with(scratch.path / "observations", limits, out, err, producer);
    if (exit != expected_exit)
        throw std::runtime_error("unexpected observation status " + std::to_string(exit) + ": " + err.str());
    if (!expect_diagnostic && !err.str().empty())
        throw std::runtime_error("unexpected observation diagnostic: " + err.str());
    check(out.str().size() < 9'000 && out.str().ends_with('\n'), "observation exceeded the context budget");
    check(out.str().find("raw_payload") == string::npos, "raw evidence escaped to stdout");
    return Json::parse(out.str());
}

string archive_text(const Json &report) {
    const fs::path raw = report.at("source").get<string>();
    check(raw.is_absolute() && raw.parent_path().parent_path().filename() == "observations" &&
              raw.filename() == "live.ndjson",
          "observation archive lacks a stable absolute path");
    struct stat file {}, dir {};
    check(::stat(raw.c_str(), &file) == 0 && (file.st_mode & 0777) == 0400 && S_ISREG(file.st_mode),
          "observation file was not finalized read-only and private");
    check(::stat(raw.parent_path().c_str(), &dir) == 0 && (dir.st_mode & 0777) == 0700 && S_ISDIR(dir.st_mode),
          "observation directory is not private");
    check(static_cast<std::uint64_t>(file.st_size) == report.at("observation").at("bytes"),
          "observation byte accounting does not match the archive");
    std::ifstream in(raw, std::ios::binary);
    check(in.good(), "cannot reopen observation archive");
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void preserves_raw_and_detail(const Scratch &scratch) {
    const auto end = summary(3, "complete", "duration");
    const auto producer = [&](const LiveSink &sink, const auto &) {
        check(sink(start) && sink(print) && sink(end), "archive rejected a bounded healthy session");
        return 0;
    };
    const auto first = observe(scratch, producer, 0);
    const auto second = observe(scratch, producer, 0);
    check(first.at("source") != second.at("source"), "a new observation reused an existing archive path");
    check(first.at("observation").at("capture_status") == "complete" &&
              first.at("coverage").at("status") == "complete" && first.at("observation").at("records") == 3,
          "healthy capture and coverage metadata changed");
    const auto expected = start.dump() + '\n' + print.dump() + '\n' + end.dump() + '\n';
    check(archive_text(first) == expected && archive_text(second) == expected, "raw NDJSON changed during capture");
    for (const auto &row : first.at("rows")) {
        if (row.at("kind") != "trade")
            continue;
        const auto &locator = row.at("evidence");
        const std::vector<string> arguments = {"detail", first.at("source"), "--line", locator.at("line").dump(),
                                               "--offset", locator.at("offset").dump(), "--hash", locator.at("hash"),
                                               "--pointer", "/price"};
        std::ostringstream out, err;
        check(arb::run_evidence(arguments, out, err) == 0 && Json::parse(out.str()).at("value") == print.at("price"),
              "observation locator failed to retrieve the exact archived price");
        return;
    }
    throw std::runtime_error("observation summary omitted the test trade locator");
}

void live_mux(const Scratch &scratch) {
    arb::Adapter adapter;
    adapter.id = adapter.operator_id = "upbit";
    adapter.spot_catalog = [](const arb::Get &, const string &base, const string &quote) {
        return arb::Catalog{{arb::Market{"KRW-BTC", base, quote, "spot", true}}, true, {}};
    };
    arb::ScanOptions scan;
    scan.asset = "BTC";
    scan.quote = "KRW";
    arb::LiveOptions live;
    live.seconds = 3;
    live.books = false;
    arb::detail::LiveSources sources;
    sources.tape = [](const auto &, const auto &product, const auto &, const auto &, auto, const auto &,
                      const auto &emit) {
        emit({{"event", "subscribed"}, {"epoch", 1}, {"product", product}});
        emit({{"event", "trade"}, {"epoch", 1}, {"product", product}, {"received_ms", arb::now_ms()},
              {"price", "12.340000000001"}, {"amount", "0.0040"}});
        emit({{"event", "summary"}, {"epoch", 1}, {"product", product}, {"trades", 1}, {"gaps", 0},
              {"subscription_confirmed", true}, {"subscription_ever_confirmed", true}});
        return 0;
    };
    const auto report = observe(scratch, [&](const LiveSink &sink, const auto &stop) {
        return arb::detail::run_live_with({adapter}, scan, live, sink, stop, sources);
    }, 0);
    check(report.at("event_counts").at("trade") == 1 && report.at("coverage").at("status") == "complete" &&
              archive_text(report).find("12.340000000001") != string::npos,
          "native live queue output did not flow through observation capture");
}

void statuses(const Scratch &scratch) {
    const auto partial = observe(scratch, [](const LiveSink &sink, const auto &) {
        sink(start);
        sink(summary(2, "partial", "duration"));
        return 1;
    }, 1);
    check(partial.at("observation").at("capture_status") == "complete" &&
              partial.at("observation").at("producer_exit") == 1 && partial.at("coverage").at("status") == "partial",
          "partial feed coverage was lost or confused with incomplete capture");
    check(!archive_text(partial).empty(), "partial feed coverage lost its archive");

    const auto interrupted = observe(scratch, [](const LiveSink &sink, const auto &stop) {
        sink(start);
        check(::raise(SIGINT) == 0 && stop.load(), "SIGINT did not cancel the producer");
        sink(summary(2, "partial", "cancelled"));
        return 0;
    }, 130);
    check(interrupted.at("observation").at("signal") == SIGINT &&
              interrupted.at("observation").at("capture_status") == "complete" &&
              interrupted.at("producer").at("reason") == "cancelled" &&
              interrupted.at("coverage").at("status") == "partial",
          "Ctrl-C did not preserve the bounded partial evidence and conventional exit status");
    check(!archive_text(interrupted).empty(), "Ctrl-C lost the archive");

    const auto premature = observe(scratch, [](const LiveSink &sink, const auto &) {
        sink(start);
        return 0;
    }, 1);
    check(premature.at("observation").at("reason") == "incomplete_stream" &&
              premature.at("coverage").at("missing_summary") == true,
          "premature producer EOF looked like successful observation");
}

void limits(const Scratch &scratch) {
    const auto producer = [](const LiveSink &sink, const auto &stop) {
        check(sink(start) && !sink(print) && stop.load() && !sink(summary(3, "complete", "duration")),
              "archive limit failed to stop writes and cancel the session");
        return 1;
    };
    const auto capped = observe(scratch, producer, 1, {256, 100});
    const auto record_limit = observe(scratch, producer, 1, {1'000'000, 1});
    check(capped.at("observation").at("reason") == "byte_limit" &&
              record_limit.at("observation").at("reason") == "record_limit" &&
              capped.at("coverage").at("missing_summary") == true && capped.at("coverage").at("status") == "partial",
          "observation cap was not visible in final coverage");
    check(archive_text(capped) == start.dump() + '\n' && archive_text(record_limit) == start.dump() + '\n',
          "archive cap kept a partial line or lost its retained prefix");
}

// A per-process regular-file limit makes a real write fail after a partial
// record without filling the developer's disk. This test runs in its own CTest process.
class FileLimit {
  public:
    FileLimit() {
        if (::getrlimit(RLIMIT_FSIZE, &previous_) != 0)
            throw std::runtime_error("cannot read test file limit");
        auto bounded = previous_;
        bounded.rlim_cur = 256;
        if (::setrlimit(RLIMIT_FSIZE, &bounded) != 0)
            throw std::runtime_error("cannot set test file limit");
    }
    ~FileLimit() { ::setrlimit(RLIMIT_FSIZE, &previous_); }

  private:
    struct rlimit previous_ {};
};

void disk_failure(const Scratch &scratch) {
    const FileLimit file_limit;
    const auto result = observe(scratch, [](const LiveSink &sink, const auto &stop) {
        check(sink(start) && !sink(print) && stop.load(), "disk failure failed to cancel the producer");
        return 1;
    }, 1, {}, true);
    check(result.at("observation").at("reason") == "write_failed" &&
              result.at("coverage").at("missing_summary") == true && archive_text(result) == start.dump() + '\n',
          "real file write failure concealed incomplete evidence or kept a torn record");
}

void broken_output(const Scratch &scratch) {
    std::ostream out(nullptr);
    std::ostringstream err;
    const auto root = scratch.path / "observations-\x1b\xc2\x9b";
    const int status = arb::detail::observe_with(root, {}, out, err, [](const LiveSink &sink, const auto &) {
        sink(start);
        sink(summary(2, "complete", "duration"));
        return 0;
    });
    const auto message = err.str();
    const auto quote = message.find('"');
    check(status == 1 && quote != string::npos &&
              fs::is_regular_file(Json::parse(message.substr(quote)).get<string>()),
          "failed output did not report the location of the completed archive");
    check(!message.empty() && message.back() == '\n' &&
              std::all_of(message.begin(), message.end() - 1, [](unsigned char byte) {
                  return byte >= 0x20 && byte <= 0x7e;
              }),
          "failed output included terminal control bytes");
}
} // namespace

void test_observe() {
    const Scratch scratch;
    preserves_raw_and_detail(scratch);
    live_mux(scratch);
    statuses(scratch);
    limits(scratch);
    disk_failure(scratch);
    broken_output(scratch);
}
