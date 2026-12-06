// Serve a real rejected upgrade. IX HttpServer routes upgrades directly to the
// WebSocket handler, so its ordinary HTTP response callback cannot exercise this path.
class LimitedHandshakeServer final : public ix::SocketServer {
  public:
    LimitedHandshakeServer() : SocketServer(0, "127.0.0.1") {}
    ~LimitedHandshakeServer() override {
        stop();
    }
    std::atomic<int> requests{0};

  private:
    size_t getConnectedClientsCount() override {
        return 0;
    }
    void handleConnection(std::unique_ptr<ix::Socket> socket,
                          std::shared_ptr<ix::ConnectionState> connection) override {
        const auto [ok, error, request] = ix::Http::parseRequest(socket, 2);
        if (ok && request->headers.count("Upgrade")) {
            ++requests;
            auto response =
                std::make_shared<ix::HttpResponse>(429, "Too Many Requests", ix::HttpErrorCode::Ok,
                                                   ix::WebSocketHttpHeaders{{"Retry-After", "3"}});
            ix::Http::sendResponse(response, socket, true);
        }
        connection->setTerminated();
    }
};

void websocket_rate_limit() {
    using namespace arb;
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    LimitedHandshakeServer server;
    require(server.listen().first, "rate-limited WebSocket listener");
    server.start();
    const auto origin = "ws://127.0.0.1:" + std::to_string(server.getPort());
    auto reject_once = [&](const string &path) {
        std::atomic_bool stop{false};
        Json gap, summary;
        auto worker = std::async(std::launch::async, [&] {
            return detail::observe_tape_at(origin + path, "coinbase", "BTC-USD", stop, [&](Json row) {
                if (row.at("event") == "gap") {
                    gap = std::move(row);
                    stop = true;
                } else if (row.at("event") == "summary") {
                    summary = std::move(row);
                }
            });
        });
        const bool timely = worker.wait_for(6s) == std::future_status::ready;
        stop = true;
        require(worker.get() == 1 && timely, "rate-limited handshake returns after cancellation");
        require(gap.at("status_code") == 429 && gap.at("reason") == "rate_limited_429" &&
                    gap.at("retry_after_ms").get<Millis>() > 0 && gap.at("retry_after_ms") <= 3000 &&
                    gap.at("epoch") == 1 && summary.at("connection_attempts") == 1 &&
                    summary.at("epoch") == 1 && summary.at("gaps") == 1 &&
                    summary.at("subscription_confirmed") == false,
                "rate-limited handshake preserves rejection and epoch");
    };
    const auto start = Clock::now();
    reject_once("/tape");
    std::atomic_bool cancel{false};
    Json cancelled;
    std::promise<void> entered;
    auto ready = entered.get_future();
    auto waiting = std::async(std::launch::async, [&] {
        entered.set_value();
        return detail::observe_tape_at(origin + "/cancel", "coinbase", "BTC-USD", cancel, [&](Json row) {
            if (row.at("event") == "summary")
                cancelled = std::move(row);
        });
    });
    ready.wait();
    const bool running = waiting.wait_for(100ms) == std::future_status::timeout;
    const auto cancelled_at = Clock::now();
    cancel = true;
    require(waiting.get() == 1 && running && Clock::now() - cancelled_at < 1s &&
                cancelled.at("reason") == "cancelled" && cancelled.at("connection_attempts") == 0 &&
                cancelled.at("epoch") == 0 && server.requests == 1,
            "cancel during a shared cooldown exits without consuming an epoch");

    std::ostringstream out;
    require(detail::stream_at(origin + "/other", "coinbase", "BTC-USD", 1, 0, out) == 1,
            "new stream deadline during cooldown");
    std::istringstream lines(out.str());
    string line;
    Json bounded, wait;
    while (std::getline(lines, line)) {
        auto row = Json::parse(line);
        if (row.at("event") == "rate_limit_wait")
            wait = std::move(row);
        else if (row.at("event") == "summary")
            bounded = std::move(row);
    }
    require(wait.at("retry_after_ms").get<Millis>() > 0 && wait.at("retry_after_ms") <= 3000 &&
                bounded.at("reason") == "duration" && bounded.at("connection_attempts") == 0 &&
                server.requests == 1,
            "second path on the limited origin must wait without counting a handshake");

    reject_once("/retry");
    require(server.requests == 2 && Clock::now() - start >= 2900ms,
            "server Retry-After expires before the next handshake");
}
