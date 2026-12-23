#include "../src/uring_ws.hpp"

#include <ixwebsocket/IXWebSocketServer.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
using arb::UringWebSocket;
using Kind = UringWebSocket::Kind;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

void require(bool condition, const std::string &message) {
    if (!condition)
        throw std::runtime_error(message);
}

// What a socket reported, kept for the test thread to wait on.
struct Seen {
    struct Event {
        Kind kind;
        std::string text, reason;
        bool binary = false;
        int close_code = 0, http_status = 0;
        std::map<std::string, std::string> headers;
    };
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Event> events;
    std::string greeting; // sent from the handler when the connection opens

    UringWebSocket::Handler handler() {
        return [this](const UringWebSocket::Event &event) {
            if (event.kind == Kind::opened && !greeting.empty())
                require(event.send_text(greeting), "a reply from the open handler was refused");
            {
                const std::lock_guard lock(mutex);
                events.push_back({event.kind, std::string(event.text), std::string(event.reason),
                                  event.binary, event.close_code, event.http_status,
                                  event.headers ? *event.headers : std::map<std::string, std::string>{}});
            }
            changed.notify_all();
        };
    }
    // The event at `index`, waiting for it to arrive.
    Event at(std::size_t index, const std::string &what, std::chrono::seconds limit = 20s) {
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock, limit, [&] { return events.size() > index; })) {
            std::string had;
            for (const auto &event : events)
                had += " [" + std::to_string(static_cast<int>(event.kind)) + " " + event.reason + " " +
                       std::to_string(event.close_code) + " " + event.text.substr(0, 40) + "]";
            throw std::runtime_error("no event: " + what + "; had" + (had.empty() ? " nothing" : had));
        }
        return events[index];
    }
    std::size_t count() {
        const std::lock_guard lock(mutex);
        return events.size();
    }
};

std::string patterned(std::size_t size) {
    std::string text(size, '\0');
    for (std::size_t index = 0; index < size; ++index)
        text[index] = static_cast<char>('a' + (index * 31 + index / 977) % 26);
    return text;
}

void rejects_unusable_urls() {
    for (const char *url :
         {"http://example.com/", "ws://", "wss://user@example.com/", "ws://[::1]:80/", "ws://example.com:0/",
          "ws://example.com:99999/", "ws://exa mple.com/", "example.com"}) {
        bool refused = false;
        try {
            UringWebSocket socket({.url = url}, [](const UringWebSocket::Event &) {});
        } catch (const std::invalid_argument &) {
            refused = true;
        } catch (const std::runtime_error &) {
            refused = false; // reached the loop: the URL was accepted
        }
        require(refused, std::string("accepted the URL ") + url);
    }
}

// The library's server on loopback: echoes text, and answers a few words specially.
struct EchoServer {
    ix::WebSocketServer server{0, "127.0.0.1"};
    std::atomic<int> marked_closes{0}; // closes of connections that had sent "mark"
    std::mutex mutex;
    std::set<std::string> marked;
    std::string large = patterned(300 * 1024);

    explicit EchoServer(const ix::SocketTLSOptions *tls = nullptr) {
        if (tls)
            server.setTLSOptions(*tls);
        server.disablePerMessageDeflate();
        server.setOnClientMessageCallback(
            [this](auto state, ix::WebSocket &socket, const ix::WebSocketMessagePtr &message) {
                if (message->type == ix::WebSocketMessageType::Close) {
                    const std::lock_guard lock(mutex);
                    if (marked.contains(state->getId()))
                        ++marked_closes;
                }
                if (message->type != ix::WebSocketMessageType::Message)
                    return;
                if (message->str == "mark") {
                    const std::lock_guard lock(mutex);
                    marked.insert(state->getId());
                }
                if (message->str == "large")
                    socket.send(large);
                else if (message->str == "binary")
                    socket.sendBinary(std::string("\x00\x01\xff", 3));
                else if (message->str == "leave")
                    socket.close(4001, "asked to");
                else
                    socket.send("echo:" + message->str);
            });
        require(server.listen().first, "the loopback WebSocket server could not listen");
        server.start();
    }
    ~EchoServer() {
        server.stop();
    }
    std::string url(const char *scheme = "ws", const char *host = "127.0.0.1") {
        return std::string(scheme) + "://" + host + ":" + std::to_string(server.getPort()) + "/feed?x=1";
    }
};

void talks_to_a_server() {
    EchoServer server;
    {
        Seen seen;
        seen.greeting = "hello";
        UringWebSocket socket({.url = server.url()}, seen.handler());
        require(seen.at(0, "opened").kind == Kind::opened, "the connection did not open");
        const auto echoed = seen.at(1, "echo of the greeting");
        require(echoed.kind == Kind::message && echoed.text == "echo:hello" && !echoed.binary,
                "what was sent from the open handler did not come back");

        // From another thread, a message longer than one small frame.
        const auto question = patterned(70 * 1024);
        require(socket.send_text(question), "an open connection refused a message");
        require(seen.at(2, "long echo").text == "echo:" + question, "a 70 KiB message came back changed");

        require(socket.send_text("large"), "refused");
        require(seen.at(3, "large message").text == server.large, "a 300 KiB message arrived changed");
        require(socket.send_text("binary"), "refused");
        const auto binary = seen.at(4, "binary message");
        require(binary.binary && binary.text == std::string("\x00\x01\xff", 3),
                "a binary message arrived changed");

        require(socket.send_text("leave"), "refused");
        const auto closed = seen.at(5, "close");
        require(closed.kind == Kind::closed && closed.close_code == 4001, "the server's close code was lost");
        for (int attempt = 0; attempt < 200 && socket.send_text("late"); ++attempt)
            std::this_thread::sleep_for(5ms);
        require(!socket.send_text("late"), "a closed connection accepted a message");
        std::this_thread::sleep_for(50ms);
        require(seen.count() == 6, "an event followed the final one");
    }
    {
        // A limit on message size ends the connection instead of buffering past it.
        Seen seen;
        seen.greeting = "large";
        UringWebSocket socket({.url = server.url(), .max_message_bytes = 64 * 1024}, seen.handler());
        const auto failed = seen.at(1, "oversized message");
        require(failed.kind == Kind::failed && failed.reason == "message_too_large",
                "an oversized message was accepted");
    }
    {
        // Letting go of an open socket says goodbye, and nothing is reported afterwards.
        Seen seen;
        seen.greeting = "mark";
        {
            UringWebSocket socket({.url = server.url()}, seen.handler());
            require(seen.at(1, "echo before leaving").text == "echo:mark", "the connection did not open");
        }
        for (int attempt = 0; attempt < 2000 && server.marked_closes == 0; ++attempt)
            std::this_thread::sleep_for(5ms);
        require(server.marked_closes == 1, "the server was not told the client left");
        require(seen.count() == 2, "an event arrived after the socket was destroyed");
    }
    {
        // Many connections share the one loop without mixing their bytes.
        constexpr int many = 40;
        std::vector<std::unique_ptr<Seen>> seen;
        std::vector<std::unique_ptr<UringWebSocket>> sockets;
        for (int index = 0; index < many; ++index) {
            seen.push_back(std::make_unique<Seen>());
            seen.back()->greeting = "client-" + std::to_string(index);
            // A burst can overflow the test server's accept queue, and the kernel then
            // retries the connection after seconds: allow for that on a busy machine.
            sockets.push_back(std::make_unique<UringWebSocket>(
                UringWebSocket::Options{.url = server.url(), .handshake_seconds = 30},
                seen.back()->handler()));
        }
        for (int index = 0; index < many; ++index)
            require(seen[static_cast<std::size_t>(index)]->at(1, "echo on a shared loop", 60s).text ==
                        "echo:client-" + std::to_string(index),
                    "a connection received another one's message");
    }
}

// A server written out by hand, for what a well-behaved one never does.
struct RawServer {
    int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    int port = 0;
    std::thread thread;

    explicit RawServer(std::function<void(int)> serve) {
        sockaddr_in name{};
        name.sin_family = AF_INET;
        name.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof name;
        require(listener >= 0 && ::bind(listener, reinterpret_cast<sockaddr *>(&name), sizeof name) == 0 &&
                    ::listen(listener, 8) == 0 &&
                    ::getsockname(listener, reinterpret_cast<sockaddr *>(&name), &size) == 0,
                "the raw test server could not listen");
        port = ntohs(name.sin_port);
        thread = std::thread([this, serve = std::move(serve)] {
            const int peer = ::accept(listener, nullptr, nullptr);
            if (peer < 0)
                return;
            const timeval limit{20, 0};
            ::setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
            try {
                serve(peer);
            } catch (const std::exception &error) {
                failure = error.what();
            }
            ::close(peer);
            done = true;
        });
    }
    ~RawServer() {
        ::shutdown(listener, SHUT_RDWR); // releases an accept that no client came for
        thread.join();
        ::close(listener);
    }
    std::string url() const {
        return "ws://127.0.0.1:" + std::to_string(port) + "/";
    }
    std::string failure;
    std::atomic<bool> done{false};
    // Waits until the server has finished with its client; what it recorded may then be read.
    void finished() const {
        for (int attempt = 0; attempt < 4000 && !done; ++attempt)
            std::this_thread::sleep_for(5ms);
        require(done, "the raw test server did not finish");
        require(failure.empty(), failure);
    }

    static std::string request(int peer) {
        std::string text;
        char byte;
        while (text.find("\r\n\r\n") == std::string::npos) {
            require(::recv(peer, &byte, 1, 0) == 1, "the client sent no complete request");
            text.push_back(byte);
        }
        return text;
    }
    static void send(int peer, std::string_view bytes) {
        require(::send(peer, bytes.data(), bytes.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(bytes.size()),
                "the raw test server could not write");
    }
    static std::string exactly(int peer, std::size_t size) {
        std::string bytes(size, '\0');
        for (std::size_t got = 0; got < size;) {
            const auto count = ::recv(peer, bytes.data() + got, size - got, 0);
            require(count > 0, "the client sent less than expected");
            got += static_cast<std::size_t>(count);
        }
        return bytes;
    }
    // Completes the upgrade the way RFC 6455 says a server must.
    static void accept_upgrade(int peer) {
        const auto asked = request(peer);
        const std::string name = "Sec-WebSocket-Key: ";
        const auto at = asked.find(name);
        require(at != std::string::npos, "the request had no key");
        const auto key = asked.substr(at + name.size(), asked.find("\r\n", at) - at - name.size());
        const auto joined = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        unsigned char digest[EVP_MAX_MD_SIZE], encoded[64];
        unsigned size = 0;
        EVP_Digest(joined.data(), joined.size(), digest, &size, EVP_sha1(), nullptr);
        EVP_EncodeBlock(encoded, digest, static_cast<int>(size));
        send(peer,
             "HTTP/1.1 101 Switching Protocols\r\nUpgrade: WebSocket\r\nConnection: keep-alive, Upgrade\r\n"
             "Sec-WebSocket-Accept: " +
                 std::string(reinterpret_cast<char *>(encoded)) + "\r\n\r\n");
    }
};

void survives_servers_that_misbehave() {
    {
        // A refused upgrade reports the status and headers the rate limiter needs.
        std::string asked;
        RawServer server([&](int peer) {
            asked = RawServer::request(peer);
            RawServer::send(peer, "HTTP/1.1 429 Too Many Requests\r\nRetry-After: 7\r\nDate: Thu, 24 Dec "
                                  "2026 00:00:00 GMT\r\n\r\n");
        });
        Seen seen;
        UringWebSocket socket({.url = server.url()}, seen.handler());
        const auto failed = seen.at(0, "refused upgrade");
        require(failed.kind == Kind::failed && failed.reason == "upgrade" && failed.http_status == 429 &&
                    failed.headers.at("retry-after") == "7" && failed.headers.contains("date"),
                "a refused upgrade lost its status or headers");
        server.finished();
        require(asked.starts_with("GET / HTTP/1.1\r\n") &&
                    asked.find("\r\nUpgrade: websocket\r\n") != std::string::npos &&
                    asked.find("\r\nSec-WebSocket-Version: 13\r\n") != std::string::npos &&
                    asked.find("\r\nHost: 127.0.0.1:" + std::to_string(server.port) + "\r\n") !=
                        std::string::npos &&
                    asked.find("\r\nOrigin: ws://127.0.0.1:") != std::string::npos &&
                    asked.find("Sec-WebSocket-Extensions") == std::string::npos,
                "the upgrade request is not what a server expects:\n" + asked);
    }
    {
        std::string asked;
        RawServer server([&](int peer) {
            asked = RawServer::request(peer);
            RawServer::send(peer, "HTTP/1.1 302 Found\r\nLocation: ws://example.invalid/\r\n\r\n");
        });
        Seen seen;
        UringWebSocket socket({.url = server.url(), .omit_origin = true}, seen.handler());
        const auto failed = seen.at(0, "redirect");
        require(failed.kind == Kind::failed && failed.http_status == 302,
                "a redirect was not reported as a refusal");
        std::this_thread::sleep_for(100ms);
        require(seen.count() == 1, "a redirect was followed");
        server.finished();
        require(asked.find("Origin:") == std::string::npos, "Origin was sent although it was to be left out");
    }
    {
        // An answer that does not prove the server understood the request.
        RawServer server([](int peer) {
            RawServer::request(peer);
            RawServer::send(
                peer, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: AAAAAAAAAAAAAAAAAAAAAAAAAAA=\r\n\r\n");
        });
        Seen seen;
        UringWebSocket socket({.url = server.url()}, seen.handler());
        const auto failed = seen.at(0, "wrong accept value");
        require(failed.kind == Kind::failed && failed.reason == "upgrade" && failed.http_status == 0,
                "an upgrade with the wrong accept value was taken");
    }
    {
        // A server that says nothing is given up on.
        RawServer server([](int peer) {
            char byte;
            while (::recv(peer, &byte, 1, 0) > 0) {
            }
        });
        Seen seen;
        const auto started = std::chrono::steady_clock::now();
        UringWebSocket socket({.url = server.url(), .handshake_seconds = 1}, seen.handler());
        const auto failed = seen.at(0, "handshake timeout");
        const auto waited = std::chrono::steady_clock::now() - started;
        require(failed.kind == Kind::failed && failed.reason == "handshake_timeout" && waited >= 900ms,
                "a silent server did not time the handshake out");
    }
    {
        // Nothing listens there.
        int port = 0;
        {
            RawServer unused([](int) {});
            port = unused.port;
        }
        Seen seen;
        UringWebSocket socket({.url = "ws://127.0.0.1:" + std::to_string(port) + "/"}, seen.handler());
        const auto failed = seen.at(0, "refused connection");
        require(failed.kind == Kind::failed && failed.reason == "connect",
                "a refused connection was not reported");
    }
    {
        // Pings are answered, a message in parts is put together, and a masked
        // frame from a server ends the connection with a protocol error.
        std::string pong, farewell;
        RawServer server([&](int peer) {
            RawServer::accept_upgrade(peer);
            RawServer::send(peer, std::string("\x89\x03"
                                              "abc",
                                              5)); // ping "abc"
            RawServer::send(peer, std::string("\x01\x02"
                                              "he",
                                              4));             // text, more to come
            RawServer::send(peer, std::string("\x8a\x00", 2)); // a pong nobody asked for
            RawServer::send(peer, std::string("\x80\x03"
                                              "llo",
                                              5));           // the rest
            const auto header = RawServer::exactly(peer, 6); // 0x8a, 0x80|3, mask
            auto body = RawServer::exactly(peer, 3);
            for (std::size_t index = 0; index < body.size(); ++index)
                body[index] = static_cast<char>(body[index] ^ header[2 + index % 4]);
            pong = std::string(1, header[0]) + body;
            RawServer::send(peer, std::string("\x81\x81\x01\x02\x03\x04x", 7)); // masked: not allowed
            farewell = RawServer::exactly(peer, 2); // the client's close frame starts
        });
        Seen seen;
        UringWebSocket socket({.url = server.url()}, seen.handler());
        require(seen.at(0, "opened").kind == Kind::opened, "the hand-written upgrade was not accepted");
        const auto message = seen.at(1, "fragmented message");
        require(message.kind == Kind::message && message.text == "hello",
                "a message in two frames was not joined");
        const auto failed = seen.at(2, "masked frame");
        require(failed.kind == Kind::failed && failed.reason == "protocol",
                "a masked server frame was accepted");
        server.finished();
        require(pong == std::string("\x8a") + "abc", "a ping was not answered with its payload");
        require(farewell.size() == 2 && static_cast<unsigned char>(farewell[0]) == 0x88,
                "a protocol error was not followed by a close frame");
    }
}

// A certificate for "localhost" that signs itself, written with its key as PEM files.
struct Certificate {
    fs::path directory;
    explicit Certificate(const char *subject_alt_name) {
        auto pattern = (fs::temp_directory_path() / "arbchk-tls-XXXXXX").string();
        require(::mkdtemp(pattern.data()) != nullptr, "cannot make a scratch directory");
        directory = pattern;
        EVP_PKEY *key = EVP_RSA_gen(2048);
        X509 *certificate = X509_new();
        require(key && certificate, "cannot make a key and certificate");
        X509_set_version(certificate, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(certificate), 1);
        X509_gmtime_adj(X509_getm_notBefore(certificate), -3600);
        X509_gmtime_adj(X509_getm_notAfter(certificate), 3600);
        X509_set_pubkey(certificate, key);
        X509_NAME *name = X509_get_subject_name(certificate);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char *>("localhost"), -1, -1, 0);
        X509_set_issuer_name(certificate, name);
        X509V3_CTX context;
        X509V3_set_ctx_nodb(&context);
        X509V3_set_ctx(&context, certificate, certificate, nullptr, nullptr, 0);
        for (const auto &[kind, value] : {std::pair{NID_subject_alt_name, subject_alt_name},
                                          std::pair{NID_basic_constraints, "critical,CA:TRUE"}}) {
            X509_EXTENSION *extension = X509V3_EXT_conf_nid(nullptr, &context, kind, value);
            require(extension != nullptr, "cannot add a certificate extension");
            X509_add_ext(certificate, extension, -1);
            X509_EXTENSION_free(extension);
        }
        require(X509_sign(certificate, key, EVP_sha256()) > 0, "cannot sign the certificate");
        std::FILE *file = std::fopen(cert().c_str(), "w");
        require(file && PEM_write_X509(file, certificate) == 1, "cannot write the certificate");
        std::fclose(file);
        file = std::fopen(key_file().c_str(), "w");
        require(file && PEM_write_PrivateKey(file, key, nullptr, nullptr, 0, nullptr, nullptr) == 1,
                "cannot write the key");
        std::fclose(file);
        X509_free(certificate);
        EVP_PKEY_free(key);
    }
    ~Certificate() {
        std::error_code ignored;
        fs::remove_all(directory, ignored);
    }
    std::string cert() const {
        return (directory / "cert.pem").string();
    }
    std::string key_file() const {
        return (directory / "key.pem").string();
    }
};

void verifies_the_server_over_tls() {
    const Certificate certificate("DNS:localhost");
    ix::SocketTLSOptions tls;
    tls.tls = true;
    tls.certFile = certificate.cert();
    tls.keyFile = certificate.key_file();
    tls.caFile = "NONE";
    EchoServer server(&tls);
    {
        // The name resolves to more than one address; only one of them listens.
        Seen seen;
        seen.greeting = "over tls";
        UringWebSocket socket({.url = server.url("wss", "localhost"), .ca_file = certificate.cert()},
                              seen.handler());
        require(seen.at(0, "TLS open").kind == Kind::opened,
                "a trusted certificate for the right name was refused");
        require(seen.at(1, "TLS echo").text == "echo:over tls", "a message over TLS came back changed");
        require(socket.send_text("large"), "refused");
        require(seen.at(2, "large TLS message").text == server.large,
                "a 300 KiB message over TLS arrived changed");
    }
    {
        // The same certificate does not speak for another name.
        Seen seen;
        UringWebSocket socket({.url = server.url("wss", "127.0.0.1"), .ca_file = certificate.cert()},
                              seen.handler());
        const auto failed = seen.at(0, "certificate for another name");
        require(failed.kind == Kind::failed && failed.reason == "tls",
                "a certificate for another name was accepted");
    }
    {
        // Nor is it trusted by a client that was not given it.
        Seen seen;
        UringWebSocket socket({.url = server.url("wss", "localhost")}, seen.handler());
        const auto failed = seen.at(0, "untrusted certificate");
        require(failed.kind == Kind::failed && failed.reason == "tls",
                "an untrusted certificate was accepted");
    }
}
} // namespace

void test_uring_ws() {
    rejects_unusable_urls();
    if (!UringWebSocket::available()) {
        std::cout << "skipped: io_uring is not permitted here\n";
        return;
    }
    talks_to_a_server();
    survives_servers_that_misbehave();
    verifies_the_server_over_tls();
}
