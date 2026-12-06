#include <ixwebsocket/IXWebSocket.h>

#include <charconv>
#include <iostream>
#include <string_view>

namespace {
int number(std::string_view input) {
    int value = 0;
    const auto end = input.data() + input.size();
    const auto [parsed, error] = std::from_chars(input.data(), end, value);
    return error == std::errc{} && parsed == end ? value : -1;
}
} // namespace

int main(int argc, char **argv) {
    if (argc != 4) {
        return 2;
    }
    const std::string_view scheme = argv[1];
    const int port = number(argv[2]);
    const int expected_status = number(argv[3]);
    if ((scheme != "ws" && scheme != "wss") || port < 1 || port > 65535 ||
        expected_status < 300 || expected_status >= 400) {
        return 2;
    }
    int errors = 0;
    bool rejected = false;
    bool opened = false;

    ix::WebSocket client;
    client.setUrl(std::string(scheme) + "://127.0.0.1:" + std::to_string(port) + "/initial");
    client.setHandshakeTimeout(3);
    client.disableAutomaticReconnection();
    client.disablePerMessageDeflate();
    client.setAutoThreadName(false);
    if (scheme == "wss") {
        // This test-only client accepts the loopback fixture's ephemeral self-signed certificate.
        ix::SocketTLSOptions tls;
        tls.caFile = "NONE";
        client.setTLSOptions(tls);
    }
    client.setOnMessageCallback([&](const ix::WebSocketMessagePtr &message) {
        if (message->type == ix::WebSocketMessageType::Open) {
            opened = true;
        }
        if (message->type == ix::WebSocketMessageType::Error) {
            ++errors;
            const auto &error = message->errorInfo;
            rejected = error.http_status == expected_status &&
                       error.reason == "WebSocket redirects are disabled" && error.headers.empty();
            if (!rejected) {
                std::cerr << "Unexpected WebSocket handshake result with status " << error.http_status << '\n';
            }
        }
    });
    client.run();
    return opened || errors != 1 || !rejected || client.getReadyState() != ix::ReadyState::Closed;
}
