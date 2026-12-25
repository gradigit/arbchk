#include "arb/mcp.hpp"
#include "arb/cli.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <thread>

namespace {
using namespace arb;

void require(bool condition, const string &message) {
    if (!condition)
        throw std::runtime_error(message);
}

// Records each command line and answers from a script.
struct Recorder {
    std::vector<std::vector<string>> lines;
    string out = R"({"ok":true})", err;
    int status = 0;

    McpCommand command() {
        return [this](const std::vector<string> &arguments, std::ostream &output, std::ostream &diagnostics) {
            lines.push_back(arguments);
            output << out;
            diagnostics << err;
            return status;
        };
    }
};

Json ask(McpSession &session, const Json &request) {
    const auto reply = session.handle(request.dump());
    require(reply.has_value(), "no reply to " + request.dump());
    require(reply->find('\n') == string::npos, "a reply contains a newline");
    return Json::parse(*reply);
}

Json call(McpSession &session, const string &tool, Json arguments) {
    return ask(session, {{"jsonrpc", "2.0"},
                         {"id", 7},
                         {"method", "tools/call"},
                         {"params", {{"name", tool}, {"arguments", std::move(arguments)}}}});
}

string joined(const std::vector<string> &words) {
    string text;
    for (const auto &word : words)
        text += (text.empty() ? "" : " ") + word;
    return text;
}

void handshake_and_listing() {
    Recorder recorder;
    McpSession session(recorder.command(), "9.9.9");
    auto reply = ask(session, {{"jsonrpc", "2.0"},
                               {"id", 1},
                               {"method", "initialize"},
                               {"params",
                                {{"protocolVersion", "2025-06-18"},
                                 {"capabilities", Json::object()},
                                 {"clientInfo", {{"name", "test"}, {"version", "1"}}}}}});
    const auto &opened = reply.at("result");
    require(reply.at("id") == 1 && opened.at("protocolVersion") == "2025-06-18" &&
                opened.at("capabilities").at("tools").at("listChanged") == false &&
                opened.at("serverInfo").at("name") == "arb-check" &&
                opened.at("serverInfo").at("version") == "9.9.9" && opened.at("instructions").is_string(),
            "initialize did not echo a supported version or describe the server");
    reply = ask(session, {{"jsonrpc", "2.0"},
                          {"id", "a"},
                          {"method", "initialize"},
                          {"params", {{"protocolVersion", "1999-01-01"}}}});
    require(reply.at("result").at("protocolVersion") == "2025-11-25",
            "an unknown version was not answered with the newest handshake version");
    require(!session.handle(R"({"jsonrpc":"2.0","method":"notifications/initialized"})").has_value(),
            "a notification was answered");
    require(ask(session, {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "ping"}}).at("result") == Json::object(),
            "ping was not answered with an empty result");

    reply = ask(session, {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/list"}});
    const auto &tools = reply.at("result").at("tools");
    require(!reply.at("result").contains("resultType"), "a handshake-era result carries resultType");
    require(tools == mcp_tools() && tools.size() >= 15, "tools/list does not report the tools");
    std::set<string> names;
    for (const auto &tool : tools) {
        const auto name = tool.at("name").get<string>();
        require(names.insert(name).second, "duplicate tool " + name);
        require(!name.empty() && name.size() <= 128 &&
                    name.find_first_not_of("abcdefghijklmnopqrstuvwxyz_") == string::npos,
                "tool name outside the allowed characters: " + name);
        const auto &schema = tool.at("inputSchema");
        require(schema.at("type") == "object" && schema.at("additionalProperties") == false &&
                    schema.at("properties").is_object(),
                name + " has no closed object input schema");
        for (const auto &[property, definition] : schema.at("properties").items())
            require(definition.at("description").get<string>().size() > 5 && definition.contains("type"),
                    name + "." + property + " is not described");
        if (schema.contains("required"))
            for (const auto &needed : schema.at("required"))
                require(schema.at("properties").contains(needed.get<string>()),
                        name + " requires an unknown property");
        require(tool.at("description").get<string>().size() > 20 && tool.at("title").is_string() &&
                    tool.at("annotations").at("readOnlyHint").is_boolean() &&
                    tool.at("annotations").at("openWorldHint").is_boolean(),
                name + " lacks a description or annotations");
    }
    for (const auto *expected :
         {"venues", "scan", "routes", "screen", "quotes", "evidence_summary", "evidence_walk"})
        require(names.contains(expected), string("missing tool ") + expected);
    for (const auto &tool : tools)
        if (tool.at("name") == "scan")
            require(tool.at("outputSchema").at("type") == "object" &&
                        tool.at("outputSchema").at("properties").contains("spreads") &&
                        tool.at("annotations").at("readOnlyHint") == false,
                    "scan does not publish the shape of its result");
    require(recorder.lines.empty(), "listing tools ran a command");
}

void calls_become_command_lines() {
    Recorder recorder;
    McpSession session(recorder.command(), "1");
    recorder.out = R"({"asset":"BTC","venues":[]})";
    auto reply = call(session, "scan",
                      {{"asset", "BTC"},
                       {"venues", {"kraken", "coinbase"}},
                       {"size", "0.5"},
                       {"fee_bps", 10},
                       {"venue_fee", {{"kraken", "26"}}},
                       {"no_transfers", true},
                       {"max_age_ms", 5000},
                       {"quote", nullptr}});
    require(
        joined(recorder.lines.at(0)) ==
            "scan BTC --venues kraken,coinbase --no-transfers --size 0.5 --fee-bps 10 --venue-fee kraken=26 "
            "--max-age-ms 5000 --tape 0 --brief",
        "scan arguments became: " + joined(recorder.lines.at(0)));
    (void)call(session, "scan", {{"asset", "BTC"}, {"tape", 3}});
    require(joined(recorder.lines.at(1)) == "scan BTC --tape 3 --brief",
            "a given tape was not passed on: " + joined(recorder.lines.at(1)));
    recorder.lines.pop_back();
    const auto &done = reply.at("result");
    require(done.at("isError") == false && done.at("structuredContent") == Json::parse(recorder.out) &&
                done.at("content").at(0).at("type") == "text" &&
                Json::parse(done.at("content").at(0).at("text").get<string>()) ==
                    done.at("structuredContent"),
            "a JSON result was not returned as structured content and matching text");

    (void)call(
        session, "evidence_walk",
        {{"file", "/tmp/run/snapshot.json"}, {"venue", "kraken"}, {"market", "XBTUSDT"}, {"side", "sell"}});
    require(joined(recorder.lines.at(1)) ==
                "evidence walk /tmp/run/snapshot.json --venue kraken --market XBTUSDT --side sell",
            "evidence_walk arguments became: " + joined(recorder.lines.at(1)));
    (void)call(session, "screen", {{"assets", {"BTC", "ETH"}}, {"budget", "1000"}, {"positive_only", false}});
    require(joined(recorder.lines.at(2)) == "screen BTC,ETH --budget 1000",
            "screen arguments became: " + joined(recorder.lines.at(2)));

    // A stream of lines becomes one object; a bare array is wrapped.
    recorder.out = "{\"event\":\"connected\"}\n{\"event\":\"trade\",\"price\":\"1.5\"}\n";
    reply =
        call(session, "stream", {{"venue", "kraken"}, {"product", "BTC/USD"}, {"seconds", 5}, {"events", 2}});
    require(joined(recorder.lines.at(3)) == "stream kraken BTC/USD --seconds 5 --events 2" &&
                reply.at("result").at("structuredContent").at("events").size() == 2 &&
                reply.at("result").at("structuredContent").at("events").at(1).at("price") == "1.5",
            "a line stream was not returned as events");
    recorder.out = R"(["accounts","coverage"])";
    reply = call(session, "schema", Json::object());
    require(joined(recorder.lines.at(4)) == "schema --list" &&
                reply.at("result").at("structuredContent").at("result").size() == 2,
            "an array result was not wrapped in an object");

    // Status 1 is a complete report with nothing usable; higher is a failure.
    recorder.out = R"({"usable_observations":0})";
    recorder.err = "arb-check: no usable observations\n";
    recorder.status = 1;
    reply = call(session, "carry", {{"asset", "BTC"}});
    require(reply.at("result").at("isError") == false &&
                reply.at("result").at("structuredContent").at("note") == "no usable observations",
            "an empty report was treated as a failure or lost its note");
    // A result with a published shape stays exactly as written; the note travels beside it.
    recorder.out = "{\"venues\":[],\"asset\":\"BTC\"}\n";
    reply = call(session, "scan", {{"asset", "BTC"}});
    require(reply.at("result").at("isError") == false &&
                !reply.at("result").at("structuredContent").contains("note") &&
                reply.at("result").at("content").at(0).at("text") == "{\"venues\":[],\"asset\":\"BTC\"}" &&
                reply.at("result").at("content").at(1).at("text") == "no usable observations",
            "a bounded result was reworded or its note was put inside it");
    // A failure is the command's own report, without the pointers to its command line.
    recorder.out.clear();
    recorder.err = "a warning that came first\n"
                   R"({"error":{"code":"market_data_disabled","message":"market data access disabled",)"
                   R"("hint":"Set ARBCHK_MARKET_DATA=1.","command":"scan","help":"arb-check scan --help"}})"
                   "\n";
    recorder.status = 2;
    reply = call(session, "scan", {{"asset", "BTC"}});
    require(reply.at("result").at("isError") == true && !reply.at("result").contains("structuredContent") &&
                Json::parse(reply.at("result").at("content").at(0).at("text").get<string>()) ==
                    Json{{"error",
                          {{"code", "market_data_disabled"},
                           {"message", "market data access disabled"},
                           {"hint", "Set ARBCHK_MARKET_DATA=1."}}}},
            "a failed command was not reported as a tool error with its code and hint: " + reply.dump());
    // Anything else a command printed is still reported, as a failure without a known cause.
    recorder.err = "arb-check: the disk is full\n";
    reply = call(session, "scan", {{"asset", "BTC"}});
    require(Json::parse(reply.at("result").at("content").at(0).at("text").get<string>()) ==
                Json{{"error", {{"code", "failed"}, {"message", "the disk is full"}}}},
            "a plain diagnostic was not reported: " + reply.dump());
    recorder.err.clear();
    reply = call(session, "scan", {{"asset", "BTC"}});
    require(Json::parse(reply.at("result").at("content").at(0).at("text").get<string>())
                    .at("error")
                    .at("message") == "scan produced no result",
            "a silent failure was not reported");
}

// What a schema property accepts, for a call that names every argument of a tool.
Json sample(const Json &property) {
    if (property.contains("enum"))
        return property.at("enum").at(0);
    const auto &type = property.at("type");
    if (type == "integer")
        return property.value("minimum", 1);
    if (type == "boolean")
        return true;
    if (type == "array")
        return Json::array({"a"});
    if (type == "object")
        return Json{{"a", "b"}};
    return property.contains("pattern") ? "1" : "x";
}

// The tools are described here and the commands in the command table. A tool that passed an
// option its command does not take would fail on every call that used it.
void every_tool_runs_a_command_that_takes_its_options() {
    Recorder recorder;
    McpSession session(recorder.command(), "1");
    for (const auto &tool : mcp_tools()) {
        const auto name = tool.at("name").get<string>();
        Json arguments = Json::object();
        for (const auto &[property, definition] : tool.at("inputSchema").at("properties").items())
            arguments[property] = sample(definition);
        recorder.lines.clear();
        const auto reply = call(session, name, arguments);
        require(reply.at("result").at("isError") == false && recorder.lines.size() == 1,
                name + " refused a call with every argument: " + reply.dump());
        const auto &line = recorder.lines.front();
        const auto &command = cli::command(line.at(0));
        if (command.own_options)
            continue; // evidence reads its own arguments
        std::vector<const char *> options;
        bool reached = false;
        for (std::size_t i = 1; i < line.size(); ++i) {
            reached = reached || line[i].starts_with("--");
            if (reached)
                options.push_back(line[i].c_str());
        }
        try {
            (void)cli::parse(command, options);
        } catch (const std::exception &refused) {
            throw std::runtime_error("the " + name + " tool runs `" + joined(line) + "`: " + refused.what());
        }
    }
}

void bad_calls_are_explained() {
    Recorder recorder;
    McpSession session(recorder.command(), "1");
    const auto refused = [&](const string &tool, Json arguments, const string &fragment,
                             const string &code = "invalid_value") {
        const auto reply = call(session, tool, std::move(arguments));
        require(reply.contains("result") && reply.at("result").at("isError") == true,
                tool + " accepted a bad call (" + reply.dump() + ")");
        const auto failure =
            Json::parse(reply.at("result").at("content").at(0).at("text").get<string>()).at("error");
        const auto said = failure.at("message").get<string>() + " " + failure.value("hint", "");
        require(said.find(fragment) != string::npos && failure.at("code") == code &&
                    !failure.contains("help") && !failure.contains("command"),
                tool + " did not explain: " + fragment + " [" + code + "] (" + reply.dump() + ")");
    };
    refused("scan", Json::object(), "missing required argument asset", "missing_argument");
    refused("scan", {{"asset", "BTC"}, {"sise", "1"}},
            "unknown argument sise Did you mean size? scan takes: asset, venues", "unknown_option");
    refused("scan", {{"asset", "BTC"}, {"preset", "everything"}}, "Choose one of: default, live, korea, all.");
    refused("scan", {{"asset", "--json"}}, "does not start with '-'");
    refused("scan", {{"asset", "BTC"}, {"size", 0.5}}, "decimal written as a string");
    refused("scan", {{"asset", "BTC"}, {"size", "1e3"}}, "decimal written as a string");
    refused("scan", {{"asset", "BTC"}, {"max_age_ms", 0}}, "from 1 to 3600000");
    refused("scan", {{"asset", "BTC"}, {"max_age_ms", "5"}}, "must be an integer");
    refused("scan", {{"asset", "BTC"}, {"preset", "everything"}}, "not one of the allowed values");
    refused("scan", {{"asset", "BTC"}, {"venues", {"kraken,coinbase"}}}, "cannot contain a comma");
    refused("scan", {{"asset", "BTC"}, {"venues", Json::array()}}, "nonempty array");
    refused("scan", {{"asset", "BTC"}, {"no_transfers", "yes"}}, "true or false");
    refused("scan", {{"asset", "BTC"}, {"venue_fee", {{"a=b", "1"}}}}, "invalid key");
    refused("scan", {{"asset", "BTC\n--json"}}, "nonempty value");
    refused("quotes", {{"asset", "BTC"}, {"quote", "USD"}, {"seconds", 600}, {"events", 5}}, "from 1 to 60");
    require(recorder.lines.empty(), "a refused call ran a command");

    auto reply = call(session, "transfer_funds", Json::object());
    require(reply.at("error").at("code") == -32602 &&
                reply.at("error").at("message") == "Unknown tool: transfer_funds",
            "an unknown tool was not a protocol error");
    reply = ask(session, {{"jsonrpc", "2.0"}, {"id", 9}, {"method", "resources/list"}});
    require(reply.at("error").at("code") == -32601, "an unknown method was not reported");
    require(Json::parse(*session.handle("{nope")).at("error").at("code") == -32700,
            "bad JSON was not a parse error");
    require(Json::parse(*session.handle(R"({"jsonrpc":"2.0","id":null,"method":"ping"})"))
                    .at("error")
                    .at("code") == -32600,
            "a null id was accepted");
    require(Json::parse(*session.handle("[]")).at("error").at("code") == -32600, "a batch was accepted");
    require(!session.handle(R"({"jsonrpc":"2.0","id":4,"result":{}})").has_value(),
            "a stray reply was answered");
}

void stateless_requests() {
    Recorder recorder;
    McpSession session(recorder.command(), "2.0.0");
    const Json meta = {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
                       {"io.modelcontextprotocol/clientCapabilities", Json::object()}};
    auto reply =
        ask(session,
            {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "server/discover"}, {"params", {{"_meta", meta}}}});
    const auto &found = reply.at("result");
    require(found.at("resultType") == "complete" &&
                found.at("supportedVersions") == Json::array({"2026-07-28"}) &&
                found.at("capabilities").contains("tools") && found.at("ttlMs").get<int>() >= 0 &&
                found.at("cacheScope") == "public" &&
                found.at("_meta").at("io.modelcontextprotocol/serverInfo").at("version") == "2.0.0",
            "server/discover result is incomplete: " + reply.dump());
    reply = ask(session,
                {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}, {"params", {{"_meta", meta}}}});
    require(reply.at("result").at("resultType") == "complete" && reply.at("result").at("ttlMs").is_number() &&
                reply.at("result").at("cacheScope") == "public" &&
                reply.at("result").at("tools").size() >= 15,
            "a stateless tools/list lacks its required fields");
    reply =
        ask(session,
            {{"jsonrpc", "2.0"},
             {"id", 3},
             {"method", "tools/call"},
             {"params", {{"_meta", meta}, {"name", "coverage"}, {"arguments", {{"summary_only", true}}}}}});
    require(reply.at("result").at("resultType") == "complete" && reply.at("result").at("isError") == false &&
                joined(recorder.lines.at(0)) == "coverage --summary-only --json",
            "a stateless tools/call failed");

    auto old = meta;
    old["io.modelcontextprotocol/protocolVersion"] = "1900-01-01";
    reply =
        ask(session, {{"jsonrpc", "2.0"}, {"id", 4}, {"method", "tools/list"}, {"params", {{"_meta", old}}}});
    require(reply.at("error").at("code") == -32022 &&
                reply.at("error").at("data").at("requested") == "1900-01-01" &&
                reply.at("error").at("data").at("supported").at(0) == "2026-07-28",
            "an unsupported revision was not refused with the supported ones");
    Json bare = {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"}};
    reply = ask(session,
                {{"jsonrpc", "2.0"}, {"id", 5}, {"method", "tools/list"}, {"params", {{"_meta", bare}}}});
    require(reply.at("error").at("code") == -32602, "a request without client capabilities was accepted");
    reply = ask(session, {{"jsonrpc", "2.0"}, {"id", 6}, {"method", "server/discover"}});
    require(reply.at("error").at("code") == -32602, "server/discover without a revision was accepted");
    reply = ask(session, {{"jsonrpc", "2.0"}, {"id", 7}, {"method", "ping"}, {"params", {{"_meta", meta}}}});
    require(reply.at("error").at("code") == -32601, "ping exists in the stateless revision");
}

// A pipe-like stream the test writes to while the server reads.
class Feed : public std::streambuf {
  public:
    void write(const string &text) {
        const std::lock_guard lock(mutex_);
        pending_ += text;
        ready_.notify_one();
    }
    void close() {
        const std::lock_guard lock(mutex_);
        closed_ = true;
        ready_.notify_one();
    }

  protected:
    int_type underflow() override {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [&] { return closed_ || !pending_.empty(); });
        if (pending_.empty())
            return traits_type::eof();
        current_ = std::move(pending_);
        pending_.clear();
        setg(current_.data(), current_.data(), current_.data() + current_.size());
        return traits_type::to_int_type(current_.front());
    }

  private:
    std::mutex mutex_;
    std::condition_variable ready_;
    string pending_, current_;
    bool closed_ = false;
};

void serving_answers_pings_and_drops_cancelled_calls() {
    Feed feed;
    std::istream in(&feed);
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Json> sent;
    bool started = false, release = false;
    int ran = 0;
    const auto send = [&](std::string_view text) {
        const std::lock_guard lock(mutex);
        sent.push_back(Json::parse(text));
        changed.notify_all();
    };
    const McpCommand slow = [&](const std::vector<string> &, std::ostream &out, std::ostream &) {
        std::unique_lock lock(mutex);
        ++ran;
        started = true;
        changed.notify_all();
        changed.wait(lock, [&] { return release; });
        out << R"({"done":true})";
        return 0;
    };
    std::thread server([&] { serve_mcp(in, send, slow, "1"); });
    const auto wait_for = [&](auto &&condition, const char *what) {
        std::unique_lock lock(mutex);
        require(changed.wait_for(lock, std::chrono::seconds(20), condition), what);
    };
    const auto tool_call = [](int id) {
        return Json{{"jsonrpc", "2.0"},
                    {"id", id},
                    {"method", "tools/call"},
                    {"params", {{"name", "coverage"}, {"arguments", Json::object()}}}}
                   .dump() +
               "\n";
    };
    feed.write(tool_call(1));
    wait_for([&] { return started; }, "the first call never started");
    // While call 1 runs: a ping is answered, call 2 is cancelled before it starts, call 1 is cancelled too.
    // The second ping comes after the cancellations, so its answer shows they have been read.
    feed.write(
        R"({"jsonrpc":"2.0","id":"p","method":"ping"})"
        "\n\n" +
        tool_call(2) + tool_call(3) +
        R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":2}})"
        "\n"
        R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":1,"reason":"test"}})"
        "\n"
        R"({"jsonrpc":"2.0","id":"q","method":"ping"})"
        "\n");
    wait_for([&] { return sent.size() == 2; }, "pings were not answered while a call was running");
    require(sent.at(0).at("id") == "p" && sent.at(0).at("result") == Json::object() && sent.at(1).at("id") == "q",
            "the ping replies are wrong");
    {
        const std::lock_guard lock(mutex);
        release = true;
        changed.notify_all();
    }
    wait_for([&] { return sent.size() == 3; }, "the third call was not answered");
    feed.close();
    server.join();
    require(sent.size() == 3 && sent.at(2).at("id") == 3 &&
                sent.at(2).at("result").at("structuredContent").at("done") == true && ran == 2,
            "cancelled calls were answered or run: " + Json(sent).dump());
}
} // namespace

void test_mcp() {
    handshake_and_listing();
    calls_become_command_lines();
    every_tool_runs_a_command_that_takes_its_options();
    bad_calls_are_explained();
    stateless_requests();
    serving_answers_pings_and_drops_cancelled_calls();
}
