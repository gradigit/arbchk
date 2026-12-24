#include "arb/api.hpp"
#include "../src/ws_cooldown.hpp"
#include <ixwebsocket/IXWebSocketErrorInfo.h>
#include "test_certificate.hpp"
#include <openssl/ssl.h>
#include <arpa/inet.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <future>
#include <limits>
#include <optional>
#include <string>
#include <vector>
#include <mutex>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace arb::detail {
std::optional<Millis> http_time(const std::optional<string> &date, const std::optional<string> &age,
                                Millis request);
string origin_key(const string &url);
Millis remaining_cooldown(const string &origin, Millis steady_ms);
void note_rate_limit(const string &origin, long status, const std::vector<string> &retry_after,
                     const std::optional<string> &date, Millis wall_ms, Millis steady_ms);
} // namespace arb::detail

namespace {
using namespace arb;
void check(bool condition, const char *msg) {
    if (!condition)
        throw std::runtime_error(msg);
}
template <class F> void rejects(F &&f, const char *msg) {
    try {
        f();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error(msg);
}

void check_wire() {
    const Json row = parse_wire(
        R"({"price":100.00000000000000001,"size":2.56000e-17,"wide":18446744073709551616,"min":-9223372036854775808,"max":18446744073709551615,"escaped":"p\"2.54e14","huge":1E400})");
    check(row.at("price") == "100.00000000000000001" && row.at("size") == "2.56000e-17",
          "lost price lexemes");
    check(row.at("escaped") == "p\"2.54e14" && row.at("huge") == "1E400", "wrong decimal token boundary");
    check(scalar(row.at("min")) == "-9223372036854775808" && row.at("max").is_number_unsigned(),
          "lost integral range");
    check(row.at("wide") == "18446744073709551616", "wide integer truncated");
    check(parse_wire(R"({"a":{"b":1},"c":{"b":2}})").at("c").at("b") == 2, "object key scope");
    for (const auto *bad : {"1.", "01.4", "-.1", "1e", "1e+", "{1e4:1}", "[0,1,]", R"({"p":12,"\u0070":2})",
                            R"({"p":1e1:2})", "infinity"}) {
        rejects([&] { parse_wire(bad); }, "accepted malformed JSON");
    }
    rejects([] { parse_wire(string(100, '[') + "1" + string(100, ']')); }, "accepted unbounded nesting");
    rejects([] { parse_wire(string("10\0false", 8)); }, "accepted raw NUL as premature EOF");
    rejects([] { scalar(1.01); }, "accepted binary floating price");
    rejects([] { scalar(true); }, "accepted boolean price");
}

void check_clocks() {
    check(iso_ms("1970-01-01T09:00:00.123999+09:00") == 123, "ISO offset/fraction");
    check(iso_ms("1969-12-31T21:30:00-02:30") == 0, "ISO negative offset");
    check(iso_ms("2024-02-29T23:59:59.99Z") + 10 == iso_ms("2024-03-01T00:00:00Z"), "leap day boundary");
    for (auto *s : {"2025-02-29T00:00:00Z", "2000-00-00T00:00:00Z", "2024-01-01T24:00:00Z",
                    "2024-01-01T12:00:00.Z", "2024-01-01T12:00:00+09:60", "2024-01-01T12:00:00"})
        rejects([&] { iso_ms(s); }, "invalid calendar timestamp");
    const Millis request = 100001000;
    check(!detail::http_time({}, {}, request), "absent clocks should be unknown");
    check(detail::http_time({}, "12", request) == request - 12000, "Age excludes transport time");
    check(detail::http_time("Fri, 02 Jan 1970 00:00:00 GMT", "0", request) == 86400000,
          "Date should bound Age");
    check(detail::http_time("Fri, 02 Jan 1970 00:00:00 GMT", "20000", request) == 80001000,
          "Age should bound Date");
    for (auto *s : {"", "1s", "-1", "10, 2", "9223372036854775808"})
        rejects([&] { detail::http_time({}, s, request); }, "invalid HTTP Age");
    rejects([&] { detail::http_time("malformed", {}, request); }, "invalid HTTP Date");
    for (auto *date : {"20261205", "Sat, 05 Dec 2026 06:45:01 GMT trailing", "Fri, 31 Feb 2025 12:00:00 GMT",
                       "Mon, 02 Jan 1970 00:00:00 GMT"})
        rejects([&] { detail::http_time(date, {}, request); }, "malformed HTTP Date normalized");
    check(detail::http_time("Friday, 02-Jan-70 00:00:00 GMT", {}, request) == 86400000,
          "obsolete RFC 850 date");
    check(detail::http_time("Fri Jan  2 00:00:00 1970", {}, request) == 86400000, "asctime date");
}

void check_book() {
    Json bids = parse_wire("[[100.00000000000000001,1,9],[100.00000000000000002,1,5],[105,0,0]]");
    Json asks = Json::array();
    for (int i = 75; i > 0; --i)
        asks.push_back(Json::array({std::to_string(200 + i), "1"}));
    auto book = make_book({Json::array({1, 2}), 1, 2, 1}, pair_levels(bids), asks, 1);
    check(book.bids.size() == 2 && book.bids[0][0] == "100.00000000000000002", "lost adjacent ticks");
    check(book.asks.size() == 50 && book.asks.back().at(0) == "250", "depth must be truncated after sort");
    check(book.transport.body.is_null() && book.transport.http_ms == 1, "book retained body or lost timing");
    auto duplicate = parse_wire(R"([["1.00","1"],[1,"2"]])");
    rejects([&] { make_book({}, duplicate, asks); }, "accepted equivalent duplicate price");
    for (auto *s : {R"([[0,1]])", R"([[1,-1]])", R"([[1,null]])", R"([["NaN",1]])", R"([[1]])"})
        rejects([&] { make_book({}, parse_wire(s), asks); }, "accepted malformed level");
    rejects([] { pair_levels(Json::object()); }, "accepted malformed array");
    rejects([] { pair_levels(Json::array({nullptr})); }, "accepted malformed row");
}

struct TestSocket {
    int fd;
    explicit TestSocket(int descriptor) : fd(descriptor) {
        check(fd >= 0, "loopback socket unavailable");
    }
    TestSocket(const TestSocket &) = delete;
    ~TestSocket() {
        close(fd);
    }
    bool readable(int timeout_ms) const {
        pollfd descriptor{fd, POLLIN, 0};
        const int result = poll(&descriptor, 1, timeout_ms);
        check(result >= 0 && !(descriptor.revents & POLLNVAL), "loopback poll failed");
        return result > 0;
    }
};

struct DirectLoopback {
    std::optional<string> previous;
    DirectLoopback() {
        if (const char *value = std::getenv("no_proxy"))
            previous = value;
        check(setenv("no_proxy", "127.0.0.1", 1) == 0, "could not direct TLS test to loopback");
    }
    ~DirectLoopback() {
        if (previous)
            setenv("no_proxy", previous->c_str(), 1);
        else
            unsetenv("no_proxy");
    }
};

void check_stalled_tls(bool cancel, std::chrono::milliseconds session_duration, int request_seconds) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    TestSocket listener(socket(AF_INET, SOCK_STREAM, 0));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    check(bind(listener.fd, reinterpret_cast<sockaddr *>(&address), length) == 0 &&
              listen(listener.fd, 4) == 0 &&
              getsockname(listener.fd, reinterpret_cast<sockaddr *>(&address), &length) == 0,
          "could not listen for stalled TLS handshake");
    const auto url = "https://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/catalog";
    std::atomic_bool stop{false};
    const auto start = Clock::now();
    const auto deadline = start + session_duration;
    const auto client = interruptible_http_client(request_seconds, stop, deadline);
    auto request = std::async(std::launch::async, [&] {
        rejects([&] { client(url); }, "stalled TLS request reported success");
        return Clock::now();
    });
    // Consume the TLS ClientHello to establish exactly which network phase is stalled.
    // The server never sends a byte, including when the client later leaves.
    check(listener.readable(1500), "stalled TLS test received no connection");
    TestSocket peer(accept(listener.fd, nullptr, nullptr));
    unsigned char buffer[8192];
    check(peer.readable(1000) && recv(peer.fd, buffer, sizeof(buffer), 0) > 0 && buffer[0] == 0x16,
          "stalled TLS test received no ClientHello");
    check(request.wait_for(0ms) == std::future_status::timeout, "TLS request ended before interruption");
    const auto cutoff = Clock::now();
    if (cancel)
        stop = true;
    const auto timely = request.wait_for(1500ms) == std::future_status::ready;
    const auto finished = request.get();
    check(timely && finished - (cancel ? cutoff : start) < 1500ms, "stalled TLS interruption too slow");
    const auto first_limit = std::min(deadline, start + std::chrono::seconds(request_seconds));
    check(cancel || finished >= first_limit - 50ms, "TLS request ended before its earliest deadline");

    // Keep the client and its connection cache alive while requiring peer EOF.
    ssize_t count;
    do {
        check(peer.readable(1000), "client kept stalled TLS connection open");
        count = recv(peer.fd, buffer, sizeof(buffer), 0);
    } while (count > 0);
    check(count == 0 || (count < 0 && errno == ECONNRESET), "unexpected TLS peer read error");
    check(!listener.readable(0), "stalled TLS interruption retried the connection");
}

// An HTTPS server on loopback that keeps its connections open and counts
// them. A request for a path with "hang" in it is never answered.
struct KeepAliveServer {
    Certificate certificate{"IP:127.0.0.1"};
    SSL_CTX *context = SSL_CTX_new(TLS_server_method());
    TestSocket listener{socket(AF_INET, SOCK_STREAM, 0)};
    int port = 0;
    std::atomic<int> accepted{0};
    std::atomic_bool closing{false};
    std::mutex mutex;
    std::vector<int> peers;
    std::vector<std::thread> threads;
    std::thread acceptor;
    void (*pipe_signal)(int) = std::signal(SIGPIPE, SIG_IGN); // it may write to a client that left

    KeepAliveServer() {
        check(context && SSL_CTX_use_certificate_file(context, certificate.cert().c_str(), SSL_FILETYPE_PEM) == 1 &&
                  SSL_CTX_use_PrivateKey_file(context, certificate.key_file().c_str(), SSL_FILETYPE_PEM) == 1,
              "the HTTPS test server has no certificate");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof(address);
        check(bind(listener.fd, reinterpret_cast<sockaddr *>(&address), length) == 0 &&
                  listen(listener.fd, 64) == 0 &&
                  getsockname(listener.fd, reinterpret_cast<sockaddr *>(&address), &length) == 0,
              "the HTTPS test server could not listen");
        port = ntohs(address.sin_port);
        acceptor = std::thread([this] {
            for (;;) {
                const int peer = accept(listener.fd, nullptr, nullptr);
                if (peer < 0)
                    return;
                const std::lock_guard lock(mutex);
                if (closing) {
                    close(peer);
                    return;
                }
                ++accepted;
                peers.push_back(peer);
                threads.emplace_back([this, peer] { serve(peer); });
            }
        });
    }
    ~KeepAliveServer() {
        {
            const std::lock_guard lock(mutex);
            closing = true;
            shutdown(listener.fd, SHUT_RDWR);
            for (const int peer : peers)
                shutdown(peer, SHUT_RDWR);
        }
        acceptor.join();
        for (auto &thread : threads)
            thread.join();
        for (const int peer : peers)
            close(peer);
        SSL_CTX_free(context);
        std::signal(SIGPIPE, pipe_signal);
    }
    string url(const string &path) const {
        return "https://127.0.0.1:" + std::to_string(port) + path;
    }
    void serve(int peer) {
        SSL *tls = SSL_new(context);
        SSL_set_fd(tls, peer);
        string request;
        char buffer[4096];
        static const string answer = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                     "Content-Length: 8\r\n\r\n{\"ok\":1}";
        if (SSL_accept(tls) == 1) {
            for (;;) {
                const int count = SSL_read(tls, buffer, sizeof buffer);
                if (count <= 0)
                    break;
                request.append(buffer, static_cast<std::size_t>(count));
                const auto end = request.find("\r\n\r\n");
                if (end == string::npos)
                    continue;
                const bool hang = request.find("hang") < end;
                request.erase(0, end + 4);
                if (!hang && SSL_write(tls, answer.data(), static_cast<int>(answer.size())) <= 0)
                    break;
            }
        }
        SSL_free(tls);
    }
};

struct TrustedCertificate {
    std::optional<string> previous;
    explicit TrustedCertificate(const string &file) {
        if (const char *value = std::getenv("SSL_CERT_FILE"))
            previous = value;
        check(setenv("SSL_CERT_FILE", file.c_str(), 1) == 0, "could not trust the test certificate");
    }
    ~TrustedCertificate() {
        if (previous)
            setenv("SSL_CERT_FILE", previous->c_str(), 1);
        else
            unsetenv("SSL_CERT_FILE");
    }
};

// A connection outlives the client that opened it and serves the next
// request to its origin, from whichever client; and clients on many threads,
// some of them cut short, neither share a connection nor disturb each other.
void check_connection_reuse() {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    KeepAliveServer server;
    const TrustedCertificate trusted(server.certificate.cert());
    const auto url = server.url("/catalog");
    check(http_client(5)(url).body.at("ok") == 1, "the HTTPS test server was not reached");
    check(http_client(5)(url).body.at("ok") == 1 && http_client(5)(server.url("/other")).body.at("ok") == 1,
          "a later client was not answered");
    check(server.accepted == 1, "a later client did not use the connection an earlier one left open");

    const int before = server.accepted;
    std::atomic_bool stop{false};
    std::atomic<int> answered{0}, failed{0}, cut_short{0};
    constexpr int workers = 12, rounds = 16;
    std::vector<std::thread> threads;
    for (int worker = 0; worker < workers; ++worker) {
        threads.emplace_back([&, worker] {
            for (int round = 0; round < rounds; ++round) {
                try {
                    if ((worker + round) % 4 == 0) {
                        // Its session ends while the server stays silent.
                        const auto client = interruptible_http_client(5, stop, Clock::now() + 120ms);
                        try {
                            client(server.url("/hang"));
                            ++failed;
                        } catch (const std::exception &) {
                            ++cut_short;
                        }
                    } else if (round % 2) {
                        answered += http_client(5)(url).body.at("ok") == 1;
                    } else {
                        const auto client = interruptible_http_client(5, stop, Clock::now() + 20s);
                        answered += client(url).body.at("ok") == 1;
                    }
                } catch (const std::exception &) {
                    ++failed;
                }
            }
        });
    }
    for (auto &thread : threads)
        thread.join();
    const int wanted = workers * rounds * 3 / 4;
    const auto outcome = "concurrent clients: " + std::to_string(answered.load()) + " of " +
                         std::to_string(wanted) + " answered, " + std::to_string(failed.load()) + " failed";
    check(failed == 0 && answered == wanted && cut_short == workers * rounds / 4, outcome.c_str());
    check(server.accepted - before < wanted, "concurrent clients reused no connection at all");
}

void check_cooldowns() {
    using detail::note_rate_limit;
    using detail::remaining_cooldown;
    const auto key = detail::origin_key("https://TEST.invalid.:443/spot/books?market=BTC");
    check(key == detail::origin_key("https://test.invalid/futures") &&
              key != detail::origin_key("https://test.invalid:444/futures") &&
              key != detail::origin_key("https://other.invalid/futures"),
          "cooldown origin isolation");
    rejects([] { detail::origin_key("https://test.invalid@outside.invalid/"); }, "origin accepted userinfo");
    const Millis t = 10000;
    const Millis wall = iso_ms("2026-12-05T00:00:00Z");
    note_rate_limit(key, 503, {"120"}, {}, wall, t);
    check(remaining_cooldown(key, t) == 0, "unrelated status blocked origin");
    note_rate_limit(key, 429, {"12"}, {}, wall, t);
    note_rate_limit(key, 429, {"0"}, {}, wall, t + 30);
    check(remaining_cooldown(key, t + 100) == 11900, "shorter update reset longer rate limit");
    check(remaining_cooldown(key, t + 12000) == 0, "delta cooldown did not expire");
    note_rate_limit(key, 418, {"Sat, 05 Dec 2026 00:00:30 GMT"}, "Sat, 05 Dec 2026 00:00:00 GMT",
                    wall + 10000, t);
    check(remaining_cooldown(key, t) == 30000, "absolute reset ignored server clock skew");
    check(remaining_cooldown(key, t + 30000) == 0, "absolute reset did not expire");
    note_rate_limit(key, 429, {"invalid", "150"}, {}, wall, t);
    check(remaining_cooldown(key, t + 1) == 149999, "duplicate reset headers shortened cooldown");
    check(remaining_cooldown(key, t + 150000) == 0, "duplicate headers prevented expiry");
    note_rate_limit(key, 429, {"-1"}, {}, wall, t);
    check(remaining_cooldown(key, t) == 60000, "invalid delay missing fallback");
    note_rate_limit(key, 418, {}, {}, wall, t);
    check(remaining_cooldown(key, t) == 259200000, "unknown ban expiry removed cooldown");
    note_rate_limit(key, 429, {"99999999999999999999999999"}, {}, wall, t);
    check(remaining_cooldown(key, t) == std::numeric_limits<Millis>::max() - t, "overflow reset rate limit");
    check(remaining_cooldown(key, std::numeric_limits<Millis>::max()) == 0,
          "saturated cooldown failed reset");

    // Concurrent clients may finish in either order; preserve the longest ban.
    std::vector<std::thread> threads;
    for (int i = 1; i <= 8; ++i)
        threads.emplace_back([&, i] { note_rate_limit(key, 429, {std::to_string(i)}, {}, wall, t); });
    for (auto &thread : threads)
        thread.join();
    check(remaining_cooldown(key, t) == 8000, "concurrent responses shortened a cooldown");
    check(remaining_cooldown(key, t + 8000) == 0, "concurrent cooldown failed expiry");

    // Seed the same registry consulted by real, independent transport clients.
    // Both calls must be rejected locally, before DNS or an upstream GET/POST.
    auto steady = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
    note_rate_limit(key, 429, {"600"}, {}, now_ms(), steady);
    auto blocked = [](auto attempt) {
        try {
            attempt();
        } catch (const std::runtime_error &e) {
            return string(e.what()).starts_with("rate limit cooldown on https://test.invalid:443, retry in ");
        }
        return false;
    };
    auto primary = http_client(1), other = http_client(1);
    check(blocked([&] { primary("https://TEST.invalid/spot"); }), "GET skipped shared cooldown");
    check(blocked([&] { other.post("https://test.invalid:443/info", Json::object()); }),
          "POST skipped shared cooldown");
    check(remaining_cooldown(key, steady + 600000) == 0, "fixture cooldown failed reset");

    detail::WsCooldown book("wss://TEST.invalid.:443/markets/book");
    detail::WsCooldown tape("wss://test.invalid/trades");
    ix::WebSocketErrorInfo limited;
    limited.http_status = 418;
    limited.headers["dAtE"] = "Sun, 06 Nov 1994 08:49:37 GMT";
    limited.headers["rEtRy-AfTeR"] = "Sun, 06 Nov 1994 08:50:07 GMT";
    const auto delay = book.on_error(limited);
    check(delay == 30000 && tape.remaining_ms() > 0, "shared WSS cooldown from dated headers");
    check(blocked([&] { primary("https://test.invalid/check"); }), "WSS cooldown skipped REST client");
    check(detail::WsCooldown("ws://test.invalid:443/trades").remaining_ms() == 0,
          "plaintext and TLS transport origins conflated");
    check(detail::WsCooldown("wss://test.invalid:444/other").remaining_ms() == 0,
          "WSS cooldown leaked to different port");
    remaining_cooldown(key, std::numeric_limits<Millis>::max());
    note_rate_limit(key, 429, {}, {}, now_ms(), steady);
    check(tape.remaining_ms() > 0, "REST limit skipped new WebSocket session");
    remaining_cooldown(key, std::numeric_limits<Millis>::max());
}
} // namespace

void test_transport() {
    check_wire();
    check_clocks();
    check_book();
    check_cooldowns();
    {
        DirectLoopback direct;
        using namespace std::chrono_literals;
        check_stalled_tls(true, 5s, 60);
        check_stalled_tls(false, 750ms, 60);
        check_stalled_tls(false, 10s, 1);
        check_connection_reuse();
    }
    check(arb::escape("A/B+?=%") == "A%2FB%2B%3F%3D%25", "URL component escaping");
    check(arb::lower("Ab9/Z") == "ab9/z" && arb::upper("aB9/z") == "AB9/Z", "ASCII ticker normalization");
    rejects([] { arb::http_client(0); }, "unbounded HTTP timeout");
    auto client = arb::http_client(2);
    rejects([&] { client("file:///tmp/x"); }, "unexpected URL scheme");
    rejects([&] { client.post("http://127.0.0.1/", arb::Json::object()); }, "cleartext POST");
}
