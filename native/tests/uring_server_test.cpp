#include "../src/uring_server.hpp"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
using arb::UringServer;
namespace fs = std::filesystem;

void require(bool condition, const std::string &message) {
    if (!condition)
        throw std::runtime_error(message);
}

fs::path scratch() {
    auto pattern = (fs::temp_directory_path() / "arbchk-uring-XXXXXX").string();
    require(::mkdtemp(pattern.data()) != nullptr, "cannot make a scratch directory");
    return pattern;
}

sockaddr_un address(const fs::path &path) {
    sockaddr_un name{};
    name.sun_family = AF_UNIX;
    std::strncpy(name.sun_path, path.c_str(), sizeof name.sun_path - 1);
    return name;
}

// Tearing down a ring (the availability check makes one) reaches its thread as
// a task-work interrupt, which a read with a timeout reports as EINTR.
template <typename Call> auto retried(Call call) {
    for (;;) {
        const auto count = call();
        if (count >= 0 || errno != EINTR)
            return count;
    }
}

class Client {
  public:
    explicit Client(const fs::path &path) : fd_(::socket(AF_UNIX, SOCK_STREAM, 0)) {
        const auto name = address(path);
        require(fd_ >= 0 && ::connect(fd_, reinterpret_cast<const sockaddr *>(&name), sizeof name) == 0,
                "cannot connect to " + path.string());
        // A broken server must fail the test, not hang it.
        const timeval limit{20, 0};
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
        ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    }
    ~Client() {
        ::close(fd_);
    }
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    void write(std::string_view bytes) const {
        for (std::size_t sent = 0; sent < bytes.size();) {
            const auto count =
                retried([&] { return ::send(fd_, bytes.data() + sent, bytes.size() - sent, MSG_NOSIGNAL); });
            require(count > 0, "a write to the server failed");
            sent += static_cast<std::size_t>(count);
        }
    }
    std::string read(std::size_t size) const {
        std::string bytes(size, '\0');
        for (std::size_t got = 0; got < size;) {
            const auto count = retried([&] { return ::recv(fd_, bytes.data() + got, size - got, 0); });
            require(count > 0,
                    "the server sent " + std::to_string(got) + " of " + std::to_string(size) + " bytes");
            got += static_cast<std::size_t>(count);
        }
        return bytes;
    }
    std::string read_to_end() const {
        std::string bytes;
        char part[4096];
        for (;;) {
            const auto count = retried([&] { return ::recv(fd_, part, sizeof part, 0); });
            require(count >= 0, "waiting for the server to close failed");
            if (count == 0)
                return bytes;
            bytes.append(part, static_cast<std::size_t>(count));
        }
    }
    void finish_writing() const {
        ::shutdown(fd_, SHUT_WR);
    }

  private:
    int fd_;
};

// A server whose behaviour is a handful of words, running on its own thread.
//   anything      comes back as it was sent
//   "flood"       256 KiB and then the connection is closed
//   end of input  "bye", then the connection is closed
struct Echo {
    fs::path directory = scratch();
    std::mutex mutex;
    std::vector<std::uint64_t> opened;
    std::atomic<int> ended{0};
    std::unique_ptr<UringServer> server;
    std::thread loop;
    std::exception_ptr failure;

    explicit Echo(int halt = -1) {
        UringServer::Events events;
        events.opened = [this](std::uint64_t id) {
            const std::lock_guard lock(mutex);
            opened.push_back(id);
        };
        events.received = [this](std::uint64_t id, std::string_view bytes) {
            if (bytes == "flood") {
                server->send(id, std::string(256 * 1024, 'f'));
                server->close(id);
            } else {
                server->send(id, std::string(bytes));
            }
        };
        events.ended = [this](std::uint64_t id) {
            ++ended;
            server->send(id, "bye");
            server->close(id);
        };
        server = std::make_unique<UringServer>(directory / "s", std::move(events), halt);
        loop = std::thread([this] {
            try {
                server->run();
            } catch (...) {
                failure = std::current_exception();
            }
        });
    }
    void finish() {
        if (loop.joinable())
            loop.join();
        if (failure)
            std::rethrow_exception(failure);
    }
    ~Echo() {
        server->stop();
        if (loop.joinable())
            loop.join();
        std::error_code ignored;
        fs::remove_all(directory, ignored);
    }
    fs::path path() const {
        return directory / "s";
    }
    std::uint64_t wait_for_connection(std::size_t count) {
        for (int attempt = 0; attempt < 2000; ++attempt) {
            {
                const std::lock_guard lock(mutex);
                if (opened.size() >= count)
                    return opened[count - 1];
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        throw std::runtime_error("the server did not report a connection");
    }
};

void echoes_and_keeps_order() {
    Echo echo;
    struct stat status{};
    require(::stat(echo.path().c_str(), &status) == 0 && S_ISSOCK(status.st_mode) &&
                (status.st_mode & 0777) == 0600,
            "the socket is not private to its owner");
    const Client client(echo.path());
    client.write("hello");
    require(client.read(5) == "hello", "a message did not come back");

    // More than the buffer ring holds at once, while the reply is read back:
    // buffers are recycled, and sends that the socket takes in parts stay in order.
    std::string large(3 * 1024 * 1024, '\0');
    for (std::size_t index = 0; index < large.size(); ++index)
        large[index] = static_cast<char>('a' + (index * 7 + index / 251) % 26);
    std::jthread writer([&] { client.write(large); });
    const auto back = client.read(large.size());
    writer.join();
    require(back == large, "a large message came back changed");
}

void many_connections_and_other_threads() {
    Echo echo;
    std::vector<std::unique_ptr<Client>> clients;
    for (int index = 0; index < 150; ++index) // more connections than receive buffers
        clients.push_back(std::make_unique<Client>(echo.path()));
    for (std::size_t index = 0; index < clients.size(); ++index)
        clients[index]->write("client-" + std::to_string(index) + ";");
    for (std::size_t index = 0; index < clients.size(); ++index) {
        const auto expected = "client-" + std::to_string(index) + ";";
        require(clients[index]->read(expected.size()) == expected, "a connection got another one's bytes");
    }
    // A send from a thread that is not the loop's. Connections are accepted
    // in the order they connected, so the last one reported is the last client.
    const auto last = echo.wait_for_connection(clients.size());
    echo.server->send(last + 1000, "to nobody"); // an unknown connection is ignored
    echo.server->send(last, "pushed");
    require(clients.back()->read(6) == "pushed", "a send from another thread did not arrive");
}

void half_close_and_flush_before_close() {
    Echo echo;
    {
        const Client client(echo.path());
        client.write("last words");
        client.finish_writing();
        require(client.read_to_end() == "last wordsbye",
                "what was sent after the peer finished did not arrive");
        require(echo.ended == 1, "the end of input was not reported exactly once");
    }
    {
        const Client client(echo.path());
        client.write("flood");
        const auto flood = client.read_to_end();
        require(flood.size() == 256 * 1024 && flood.find_first_not_of('f') == std::string::npos,
                "close() did not wait for what was queued");
    }
    {
        // A client that vanishes with a reply on its way does not disturb the next one.
        {
            const Client rude(echo.path());
            rude.write("flood");
        }
        const Client client(echo.path());
        client.write("still here");
        require(client.read(10) == "still here", "the server stopped serving after a client vanished");
    }
}

void stopping() {
    fs::path path;
    {
        Echo echo;
        path = echo.path();
        const Client client(echo.path());
        client.write("x");
        require(client.read(1) == "x", "no echo before stopping");
        echo.server->stop();
        echo.finish();
        require(client.read_to_end().empty(), "a stopped server left a connection open");
        require(!fs::exists(path), "a stopped server left its socket behind");
    }
    {
        // A readable descriptor stops it too: that is how signals arrive.
        const int halt = ::eventfd(0, EFD_CLOEXEC);
        Echo echo(halt);
        const Client client(echo.path());
        client.write("y");
        require(client.read(1) == "y", "no echo before the halt");
        const std::uint64_t one = 1;
        require(::write(halt, &one, sizeof one) == sizeof one, "cannot signal the halt descriptor");
        echo.finish();
        ::close(halt);
    }
    {
        // stop() before run() is not lost.
        const auto directory = scratch();
        UringServer server(directory / "s", {});
        server.stop();
        server.run();
        fs::remove_all(directory);
    }
}

void one_server_per_path() {
    Echo echo;
    bool refused = false;
    try {
        UringServer second(echo.path(), {});
    } catch (const std::runtime_error &e) {
        refused = std::string(e.what()).find("already serving") != std::string::npos;
    }
    require(refused, "a second server took a path that is being served");
    {
        const Client client(echo.path());
        client.write("ok");
        require(client.read(2) == "ok", "the refused server disturbed the first");
    }

    // What a killed server leaves behind is replaced.
    const auto stale = echo.directory / "stale";
    const int left = ::socket(AF_UNIX, SOCK_STREAM, 0);
    const auto name = address(stale);
    require(::bind(left, reinterpret_cast<const sockaddr *>(&name), sizeof name) == 0,
            "cannot leave a stale socket");
    ::close(left);
    require(fs::exists(stale), "the stale socket is not there");
    {
        UringServer replacement(stale, {});
    }
    require(!fs::exists(stale), "the replacement did not remove its socket");

    // Anything else at the path is not ours to remove.
    const auto file = echo.directory / "file";
    {
        std::FILE *made = std::fopen(file.c_str(), "w");
        require(made != nullptr, "cannot write a file");
        std::fclose(made);
    }
    refused = false;
    try {
        UringServer over_file(file, {});
    } catch (const std::runtime_error &) {
        refused = true;
    }
    require(refused && fs::is_regular_file(file), "a file at the socket path was replaced");

    refused = false;
    try {
        UringServer too_long(echo.directory / std::string(200, 'p'), {});
    } catch (const std::invalid_argument &) {
        refused = true;
    }
    require(refused, "a path too long for a socket was accepted");
}
} // namespace

void test_uring_server() {
    std::string reason;
    if (!arb::io_uring_available(&reason)) {
        std::cout << "skipped: " << reason << "\n";
        return;
    }
    echoes_and_keeps_order();
    many_connections_and_other_threads();
    half_close_and_flush_before_close();
    stopping();
    one_server_per_path();
}
