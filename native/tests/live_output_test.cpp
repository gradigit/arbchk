#include "arb/live_output.hpp"
#include <chrono>
#include <fcntl.h>
#include <signal.h>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unistd.h>

namespace {
using namespace arb;
using namespace std::chrono_literals;

void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

class Pipe {
  public:
    Pipe() {
        if (pipe(fds) == -1)
            throw std::runtime_error("test pipe");
    }
    ~Pipe() {
        for (int fd : fds)
            if (fd >= 0)
                close(fd);
    }
    void close_end(int end) {
        close(fds[end]);
        fds[end] = -1;
    }
    int fds[2];
};

string read_all(int fd) {
    string output;
    char buf[4096];
    for (;;) {
        auto n = read(fd, buf, sizeof buf);
        if (n == 0)
            return output;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            throw std::runtime_error("test pipe read");
        }
        output.append(buf, static_cast<size_t>(n));
    }
}

void draining_output() {
    Pipe p;
    // Darwin reports an additional descriptor status bit after the first write.
    char primer{};
    require(write(p.fds[1], &primer, 1) == 1 && read(p.fds[0], &primer, 1) == 1, "prime test pipe");
    const int original_flags = fcntl(p.fds[1], F_GETFL);
    const Json first{{"event", "book"}, {"data", string(256 * 1024, 'x') + "\nend"}};
    const Json second{{"event", "summary"}};
    std::ostringstream errors;
    string wire;
    std::thread reader([&] { wire = read_all(p.fds[0]); });
    const int rc = detail::stream_live_to(p.fds[1], 2s, errors, [&](const LiveSink &emit, const auto &) {
        return emit(first) && emit(second) ? 0 : 1;
    });
    const bool restored = fcntl(p.fds[1], F_GETFL) == original_flags;
    p.close_end(1);
    reader.join();
    require(rc == 0 && restored && errors.str().empty(), "draining output failed or flags leaked");
    require(wire == first.dump() + "\n" + second.dump() + "\n", "partial writes damaged NDJSON");
}

void stopped_session(int signal_number) {
    Pipe p;
    struct sigaction old_int {}, old_term {}, old_pipe {};
    sigaction(SIGINT, nullptr, &old_int);
    sigaction(SIGTERM, nullptr, &old_term);
    sigaction(SIGPIPE, nullptr, &old_pipe);
    std::ostringstream errors;
    const int rc =
        detail::stream_live_to(p.fds[1], 100ms, errors, [&](const LiveSink &emit, const auto &stop) {
            require(!stop.load(), "stop leaked across sessions");
            raise(signal_number);
            require(stop.load(), "signal did not cancel live engine");
            require(emit({{"event", "book"}}), "could not drain queued update on signal");
            // Time taken to join upstream workers does not spend the pipe write budget.
            std::this_thread::sleep_for(125ms);
            return emit({{"event", "summary"}, {"reason", "stopped"}}) ? 0 : 1;
        });
    p.close_end(1);
    require(rc == 0 && errors.str().empty(), "graceful signal shutdown failed");
    const auto wire = read_all(p.fds[0]);
    require(wire == "{\"event\":\"book\"}\n{\"event\":\"summary\",\"reason\":\"stopped\"}\n",
            "signal lost final summary");
    struct sigaction current {};
    sigaction(SIGINT, nullptr, &current);
    require(current.sa_handler == old_int.sa_handler, "SIGINT handler leaked");
    sigaction(SIGTERM, nullptr, &current);
    require(current.sa_handler == old_term.sa_handler, "SIGTERM handler leaked");
    sigaction(SIGPIPE, nullptr, &current);
    require(current.sa_handler == old_pipe.sa_handler, "SIGPIPE handler leaked");
}

void broken_pipe() {
    Pipe p;
    p.close_end(0);
    std::ostringstream errors;
    const int rc = detail::stream_live_to(p.fds[1], 1s, errors, [&](const LiveSink &emit, const auto &stop) {
        require(!emit({{"event", "trade"}}) && stop.load(), "EPIPE did not stop producer");
        require(!emit({{"event", "summary"}}), "output failure accepted a subsequent record");
        return 0;
    });
    require(rc == 1 && !errors.str().empty(), "EPIPE incorrectly succeeded");
}

// How long a producer may take to notice a stalled reader. Serializing the
// 4 MiB row dominates in unoptimized and instrumented builds, where it took
// 2.5 to 3.8 s on a busy machine.
#if defined(__OPTIMIZE__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
constexpr auto stall_limit = 1500ms;
#else
constexpr auto stall_limit = 10000ms;
#endif

void stalled_pipe(bool drip) {
    Pipe p;
    std::ostringstream errors;
    const Json book{{"event", "book"}, {"data", string(4 * 1024 * 1024, 'x')}};
    std::atomic_bool done{false};
    int positive_reads = 0;
    std::thread reader;
    if (drip) {
        // Drain just enough for occasional additional partial writes.
        const int flags = fcntl(p.fds[0], F_GETFL);
        require(fcntl(p.fds[0], F_SETFL, flags | O_NONBLOCK) != -1, "test reader flags");
        reader = std::thread([&] {
            // Keep reading for as long as the producer may take: it writes
            // nothing until the row is serialized.
            char buf[8192];
            const auto give_up = std::chrono::steady_clock::now() + stall_limit;
            while (!done.load() && std::chrono::steady_clock::now() < give_up) {
                std::this_thread::sleep_for(10ms);
                if (read(p.fds[0], buf, sizeof buf) > 0)
                    ++positive_reads;
            }
        });
    }
    auto start = std::chrono::steady_clock::now();
    const int rc = detail::stream_live_to(p.fds[1], 80ms, errors, [&](const LiveSink &emit, const auto &) {
        return emit(book) ? 0 : 1;
    });
    auto elapsed = std::chrono::steady_clock::now() - start;
    done.store(true);
    p.close_end(1);
    if (reader.joinable())
        reader.join();
    const auto tail = read_all(p.fds[0]);
    require(rc == 1 && !errors.str().empty() && elapsed < stall_limit, "slow pipe failed to stop");
    require(!drip || positive_reads > 0, "slow-reader test did not drain any bytes");
    require(tail.find('\n') == string::npos, "truncated output included a commit delimiter");
}
} // namespace

void test_live_output() {
    draining_output();
    stopped_session(SIGINT);
    stopped_session(SIGTERM);
    broken_pipe();
    stalled_pipe(false);
    stalled_pipe(true);
}
