#include "IXDNSLookup.h"
#include "IXNetSystem.h"
#include "IXSelectInterrupt.h"
#include "IXSocket.h"
#include "IXUniquePtr.h"

#include <algorithm>
#include <chrono>
#include <fcntl.h>
#include <iostream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr int pending = -1;
constexpr int connectedImmediately = -2;

struct Scenario {
    std::vector<int> outcomes;
    std::vector<int> families;
    std::vector<int> sockets;
    std::size_t started = 0;
};

Scenario *scenario;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

int fixtureSocket(int family, int, int) {
    // Use real, distinct descriptors to verify that every loser is closed.
    // The fixture opens no network connection.
    int source = ::socket(AF_UNIX, SOCK_STREAM, 0);
    require(source >= 0, "could not allocate fixture socket");
    int fd = fcntl(source, F_DUPFD, scenario->sockets.empty() ? 16 : scenario->sockets.back() + 1);
    ::close(source);
    require(fd >= 0, "could not assign fixture descriptor");
    scenario->families.push_back(family);
    scenario->sockets.push_back(fd);
    return fd;
}

int fixtureConnect(int fd, const sockaddr *, socklen_t) {
    require(fd == scenario->sockets.at(scenario->started), "unexpected socket connect order");
    if (scenario->outcomes.at(scenario->started++) == connectedImmediately) {
        return 0;
    }
    errno = EINPROGRESS;
    return -1;
}

int outcomeFor(int fd) {
    const auto match = std::find(scenario->sockets.begin(), scenario->sockets.end(), fd);
    require(match != scenario->sockets.end(), "unexpected fixture descriptor");
    return scenario->outcomes.at(static_cast<std::size_t>(match - scenario->sockets.begin()));
}

int fixturePoll(pollfd *sockets, nfds_t count, int timeout) {
    int ready = 0;
    for (std::size_t i = 0; i < count; ++i) {
        // Report POLLOUT for failed connections too, as the kernel may do.
        sockets[i].revents = outcomeFor(sockets[i].fd) == pending ? 0 : POLLOUT;
        ready += sockets[i].revents != 0;
    }
    if (ready == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(timeout));
    }
    return ready;
}

int fixtureGetSocketOption(int fd, int level, int option, void *value, socklen_t *length) {
    require(level == SOL_SOCKET && option == SO_ERROR && *length == sizeof(int),
            "expected a socket error check");
    *static_cast<int *>(value) = outcomeFor(fd);
    return 0;
}

} // namespace

// Compile the pinned, patched connector with deterministic syscall responses.
// A local class name allows IX's unmodified socket support to link normally.
#define SocketConnect FixtureSocketConnect
#define socket fixtureSocket
#define connect fixtureConnect
#define poll fixturePoll
#define getsockopt fixtureGetSocketOption
#include "IXSocketConnect.cpp"
#undef getsockopt
#undef poll
#undef connect
#undef socket
#undef SocketConnect

namespace {

void check(std::vector<int> resolver_order, std::vector<int> outcomes,
           std::vector<int> expected_families, int winner, std::size_t cancel_after = 99) {
    Scenario current{std::move(outcomes), {}, {}};
    scenario = &current;
    std::vector<addrinfo> addresses(resolver_order.size());
    for (std::size_t i = 0; i < addresses.size(); ++i) {
        auto &address = addresses[i];
        address.ai_family = resolver_order[i];
        address.ai_next = i + 1 < addresses.size() ? &addresses[i + 1] : nullptr;
    }

    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    std::string error;
    const int fd = connectToAddresses(addresses.data(), error, [&] {
        return current.started >= cancel_after || Clock::now() >= deadline;
    });

    require(Clock::now() < deadline, "address race reached the fixture deadline");
    require(current.families == expected_families, "DNS address families were not interleaved");
    require(fd == (winner < 0 ? -1 : current.sockets.at(static_cast<std::size_t>(winner))),
            "unexpected winning socket");
    require(winner >= 0 || error == "Cancelled", "cancellation was not reported");
    for (std::size_t i = 0; i < current.sockets.size(); ++i) {
        require((fcntl(current.sockets[i], F_GETFD) >= 0) == (static_cast<int>(i) == winner),
                "address race did not close exactly its losing sockets");
    }
    if (fd >= 0) {
        ::close(fd);
    }
}

} // namespace

int main() {
    try {
        check({AF_INET6, AF_INET6, AF_INET, AF_INET}, {pending, 0}, {AF_INET6, AF_INET}, 1);
        check({AF_INET, AF_INET, AF_INET6, AF_INET6}, {pending, ECONNREFUSED, 0},
              {AF_INET, AF_INET6, AF_INET}, 2);
        check({AF_INET6, AF_INET6, AF_INET}, {pending, pending}, {AF_INET6, AF_INET}, -1, 2);
        check({AF_INET, AF_INET6}, {}, {}, -1, 0);
        check({AF_INET, AF_INET6}, {connectedImmediately}, {AF_INET}, 0);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
