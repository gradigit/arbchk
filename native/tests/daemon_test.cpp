#include "arb/daemon.hpp"

#include "../src/uring_server.hpp"

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
using namespace arb;
namespace fs = std::filesystem;

void require(bool condition, const string &message) {
    if (!condition)
        throw std::runtime_error(message);
}

fs::path scratch() {
    auto pattern = (fs::temp_directory_path() / "arbchk-daemon-XXXXXX").string();
    require(::mkdtemp(pattern.data()) != nullptr, "cannot make a scratch directory");
    return pattern;
}

string call(int id, const string &tool = "coverage") {
    return Json{{"jsonrpc", "2.0"},
                {"id", id},
                {"method", "tools/call"},
                {"params", {{"name", tool}, {"arguments", Json::object()}}}}
               .dump() +
           "\n";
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

// One session with the server, speaking lines.
class Client {
  public:
    explicit Client(const fs::path &path) : fd_(::socket(AF_UNIX, SOCK_STREAM, 0)) {
        sockaddr_un name{};
        name.sun_family = AF_UNIX;
        std::strncpy(name.sun_path, path.c_str(), sizeof name.sun_path - 1);
        require(fd_ >= 0 && ::connect(fd_, reinterpret_cast<const sockaddr *>(&name), sizeof name) == 0,
                "cannot connect to " + path.string());
        const timeval limit{20, 0}; // a broken server must fail the test, not hang it
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    }
    ~Client() {
        ::close(fd_);
    }
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    void write(std::string_view bytes) const {
        const auto sent = retried([&] { return ::send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL); });
        require(sent == static_cast<ssize_t>(bytes.size()), "a write to the server failed");
    }
    // The next line, or nothing once the server has closed the connection.
    std::optional<Json> line() {
        for (;;) {
            if (const auto end = buffered_.find('\n'); end != string::npos) {
                auto message = Json::parse(buffered_.substr(0, end));
                buffered_.erase(0, end + 1);
                return message;
            }
            char part[4096];
            const auto count = retried([&] { return ::recv(fd_, part, sizeof part, 0); });
            require(count >= 0, string("no reply from the server: ") + std::strerror(errno));
            if (count == 0)
                return std::nullopt;
            buffered_.append(part, static_cast<std::size_t>(count));
        }
    }
    Json reply() {
        auto message = line();
        require(message.has_value(), "the server closed the connection instead of replying");
        return *message;
    }
    void finish_writing() const {
        ::shutdown(fd_, SHUT_WR);
    }

  private:
    int fd_;
    string buffered_;
};

// A daemon on its own thread whose command counts how many run at once.
struct Served {
    fs::path directory = scratch();
    std::atomic<int> running{0}, most{0}, calls{0};
    std::atomic<int> hold_ms{0};
    std::unique_ptr<Daemon> daemon;
    std::thread loop;

    Served() {
        daemon = std::make_unique<Daemon>(
            directory / "d",
            [this](const std::vector<string> &arguments, std::ostream &out, std::ostream &) {
                const int now = ++running;
                for (int seen = most; now > seen && !most.compare_exchange_weak(seen, now);) {
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms.load()));
                out << Json{{"command", arguments.empty() ? "" : arguments.front()}, {"call", ++calls}}
                           .dump();
                --running;
                return 0;
            },
            "9.9.9");
        loop = std::thread([this] { daemon->run(); });
    }
    void stop() {
        daemon->stop();
        if (loop.joinable())
            loop.join();
    }
    ~Served() {
        stop();
        std::error_code ignored;
        fs::remove_all(directory, ignored);
    }
    fs::path path() const {
        return directory / "d";
    }
    void wait_until_running() const {
        for (int attempt = 0; attempt < 4000 && running == 0; ++attempt)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        require(running == 1, "the call did not start");
    }
};

Json result_of(const Json &reply) {
    require(reply.contains("result") && !reply.at("result").value("isError", false),
            "a call failed: " + reply.dump());
    return reply.at("result").at("structuredContent");
}

void sessions_share_one_server() {
    Served served;
    Client first(served.path()), second(served.path());
    first.write(
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"1"}}})"
        "\n");
    const auto opened = first.reply();
    require(opened.at("id") == 1 && opened.at("result").at("serverInfo").at("version") == "9.9.9",
            "the handshake over the socket did not describe the server");

    // Each connection is its own session, and replies go to whoever asked.
    first.write(call(10));
    second.write(call(20));
    const auto to_first = first.reply(), to_second = second.reply();
    require(to_first.at("id") == 10 && to_second.at("id") == 20, "a reply went to the wrong session");
    require(result_of(to_first).at("command") == "coverage", "the tool did not run the command");

    // Commands take turns even when sessions ask at the same moment.
    served.hold_ms = 60;
    std::vector<std::unique_ptr<Client>> crowd;
    for (int index = 0; index < 6; ++index)
        crowd.push_back(std::make_unique<Client>(served.path()));
    for (int index = 0; index < 6; ++index)
        crowd[static_cast<std::size_t>(index)]->write(call(100 + index));
    for (int index = 0; index < 6; ++index)
        require(crowd[static_cast<std::size_t>(index)]->reply().at("id") == 100 + index,
                "a session got another's reply");
    require(served.most == 1, "two commands ran at once");
    require(served.calls == 8, "a call ran more or less than once");

    // A ping is answered while a call is running.
    served.hold_ms = 400;
    first.write(call(11));
    first.write(R"({"jsonrpc":"2.0","id":12,"method":"ping"})"
                "\n");
    require(first.reply().at("id") == 12 && first.reply().at("id") == 11,
            "a ping waited behind a running call");
}

void input_end_and_disappearing_clients() {
    Served served;
    {
        // What `printf ... | client` does: ask, finish writing, and still get every answer.
        Client piped(served.path());
        piped.write(call(1) + call(2));
        piped.finish_writing();
        require(piped.reply().at("id") == 1 && piped.reply().at("id") == 2,
                "replies after the end of input were lost");
        require(!piped.line().has_value(), "the session stayed open after its input ended");
    }
    {
        // A client that leaves during its call costs the others nothing.
        served.hold_ms = 150;
        {
            Client rude(served.path());
            rude.write(call(3));
            served.wait_until_running();
        }
        served.hold_ms = 0;
        Client next(served.path());
        next.write(call(4));
        require(next.reply().at("id") == 4, "the server stopped answering after a client left mid-call");
    }
    {
        // Stopping lets the running call finish and closes every session.
        served.hold_ms = 200;
        Client waiting(served.path());
        waiting.write(call(5));
        served.wait_until_running();
        const int before = served.calls;
        served.stop();
        require(served.calls == before + 1 && served.running == 0,
                "stop() returned while a call was running");
        require(!waiting.line().has_value(), "a stopped server left a session open");
        require(!fs::exists(served.path()), "a stopped server left its socket behind");
    }
}

void relays_a_stdio_session() {
    Served served;
    int in[2], out[2];
    require(::pipe(in) == 0 && ::pipe(out) == 0, "cannot make pipes");
    std::optional<int> status;
    std::thread relay([&] {
        status = relay_to_daemon(served.path(), in[0], out[1]);
        ::close(out[1]);
    });
    const auto requests = call(1) + call(2);
    require(::write(in[1], requests.data(), requests.size()) == static_cast<ssize_t>(requests.size()),
            "cannot write");
    ::close(in[1]);
    string replies;
    char part[4096];
    for (ssize_t count; (count = ::read(out[0], part, sizeof part)) > 0;)
        replies.append(part, static_cast<std::size_t>(count));
    relay.join();
    ::close(in[0]);
    ::close(out[0]);
    require(status == 0, "the relay did not end cleanly");
    const auto split = replies.find('\n');
    require(split != string::npos && replies.back() == '\n', "the relay did not carry whole lines");
    require(Json::parse(replies.substr(0, split)).at("id") == 1 &&
                Json::parse(replies.substr(split + 1)).at("id") == 2,
            "the relay lost or reordered replies");

    // No server, no relay: the caller serves in its own process instead.
    require(!relay_to_daemon(served.directory / "nobody", -1, -1).has_value(),
            "a relay to nothing claimed success");
}

void socket_location() {
    const auto restore = [](const char *name, const char *value) {
        if (value)
            ::setenv(name, value, 1);
        else
            ::unsetenv(name);
    };
    const char *chosen = std::getenv("ARBCHK_SOCKET"), *runtime = std::getenv("XDG_RUNTIME_DIR"),
               *home = std::getenv("HOME");
    const string kept_chosen = chosen ? chosen : "", kept_runtime = runtime ? runtime : "",
                 kept_home = home ? home : "";
    ::setenv("ARBCHK_SOCKET", "/somewhere/else.sock", 1);
    require(daemon_socket("1.2.3") == "/somewhere/else.sock", "ARBCHK_SOCKET did not choose the socket");
    ::unsetenv("ARBCHK_SOCKET");
    ::setenv("XDG_RUNTIME_DIR", "/run/user/7", 1);
    require(daemon_socket("1.2.3") == "/run/user/7/arbchk-1.2.3.sock", "the runtime directory was not used");
    ::unsetenv("XDG_RUNTIME_DIR");
    ::setenv("HOME", "/home/someone", 1);
    require(daemon_socket("1.2.3") == "/home/someone/.local/state/arbchk/arbchk-1.2.3.sock",
            "the state directory was not the fallback");
    restore("ARBCHK_SOCKET", chosen ? kept_chosen.c_str() : nullptr);
    restore("XDG_RUNTIME_DIR", runtime ? kept_runtime.c_str() : nullptr);
    restore("HOME", home ? kept_home.c_str() : nullptr);
}
} // namespace

void test_daemon() {
    socket_location();
    string reason;
    if (!io_uring_available(&reason)) {
        std::cout << "skipped: " << reason << "\n";
        return;
    }
    sessions_share_one_server();
    input_end_and_disappearing_clients();
    relays_a_stdio_session();
}
