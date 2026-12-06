#include "../src/tui_chat.hpp"

#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {
using arb::tui::ChatProvider;
using arb::tui::ChatSession;
using arb::tui::ChatContext;
using arb::tui::ChatScreen;
constexpr ChatContext markets{ChatScreen::Markets, "BTC"};
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

void require(bool condition, const std::string &message) {
    if (!condition)
        throw std::runtime_error(message);
}

struct Env {
    const char *name;
    std::string previous;
    bool existed;

    Env(const char *key, const std::string &value) : name(key), existed(std::getenv(key) != nullptr) {
        if (existed)
            previous = std::getenv(key);
        require(setenv(name, value.c_str(), 1) == 0, "could not set fixture environment");
    }
    ~Env() {
        if (existed)
            setenv(name, previous.c_str(), 1);
        else
            unsetenv(name);
    }
};

struct MockClaude {
    std::string path;

    MockClaude() {
        char directory[] = "/tmp/arbchk-test-chat-XXXXXX";
        require(mkdtemp(directory) != nullptr, "could not create provider fixture");
        path = directory;
        auto binary = path + "/claude";
        std::ofstream script(binary);
        script << R"SH(#!/bin/sh
set -eu
[ "${ARB_TEST_EXCHANGE_SECRET-unset}" = unset ]
[ "${ANTHROPIC_API_KEY-unset}" = unset ]
[ "${CLAUDE_CONFIG_DIR-unset}" = unset ]
[ "${ENABLE_CLAUDEAI_MCP_SERVERS-}" = false ]
[ "${USER-}" = "$(/usr/bin/id -un)" ]
[ ! -e /dev/fd/198 ]
case "$(pwd -P)" in
    /tmp/arbchk-chat-*|/private/tmp/arbchk-chat-*) ;;
    *) exit 9 ;;
esac
for flag in --print --safe-mode --restricted --strict-mcp-config --no-session-persistence --no-chrome; do
    case " $* " in *" $flag "*) ;; *) exit 8 ;; esac
done
case " $* " in *" --tools  --disallowedTools mcp__* "*) ;; *) exit 7 ;; esac
case " $* " in *" --permission-mode dontAsk "*) ;; *) exit 6 ;; esac
test_dir=${0%/*}
pwd -P > "$test_dir/child-cwd"
prompt=$(/bin/cat)
case "$prompt" in
    *'"question": "wait for cancel"'*)
        trap '' TERM
        ( /bin/sleep 1; printf 'still running\n' > "$test_dir/descendant-survived" ) &
        printf 'waiting\n' > "$test_dir/started"
        /bin/sleep 20
        ;;
    *'"question": "bad provider"'*)
        printf 'private error content\n'
        printf 'private stderr content\n' >&2
        exit 4
        ;;
    *'"question": "not signed in"'*)
        printf 'Not logged in. Please run /login. private account marker\n'
        exit 1
        ;;
    *'"question": "bad settings"'*)
        printf 'Error loading settings: private path marker\n' >&2
        exit 1
        ;;
    *'"question": "old version"'*)
        printf 'error: unknown option --restricted. private command marker\n' >&2
        exit 1
        ;;
    *'"question": "bad terminal"'*) printf '\033]52;evil\007\302\233\342\200\256\300\277\t\n정상\n' ;;
    *'"question": "too much output"'*) /usr/bin/head -c 50000 /dev/zero | /usr/bin/tr '\000' 'x' ;;
    *) printf '%s\n' "$prompt" ;;
esac
)SH";
        script.close();
        require(static_cast<bool>(script) && chmod(binary.c_str(), 0700) == 0, "could not write mock CLI");
    }
    ~MockClaude() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

void finish(ChatSession &chat) {
    const auto deadline = Clock::now() + 3s;
    while (chat.active() && Clock::now() < deadline) {
        chat.poll();
        if (chat.active())
            std::this_thread::sleep_for(5ms);
    }
    require(!chat.active(), "mock CLI did not finish");
}

bool submit_reviewed(ChatSession &chat, std::string_view question, const ChatContext &context = markets) {
    return chat.prepare(question, context) && chat.send_reviewed();
}

void expect_exact_preview(ChatSession &chat, const MockClaude &mock) {
    require(!chat.send_reviewed(), "send without a preview launched a provider");
    require(chat.prepare("discarded draft", markets) && !chat.preview().empty(), "draft was not staged");
    chat.poll();
    require(!chat.active() && !std::filesystem::exists(mock.path + "/child-cwd"), "review launched a provider");
    chat.discard_preview();
    require(!chat.send_reviewed(), "discarded preview could be sent");

    const std::string question = "Compare \"this\" $(touch forbidden). 확인";
    std::string asset = "ETH";
    require(chat.prepare(question, {ChatScreen::Routes, asset}), "could not prepare fixture request");
    asset = "changed after review";
    const auto preview = chat.preview();
    require(nlohmann::json::parse(preview) ==
                nlohmann::json{{"question", question}, {"screen", "routes"}, {"asset", "ETH"}},
            "preview contains unexpected information");
    require(preview.find(R"(\ud655\uc778)") != std::string::npos, "review hid outbound Unicode escapes");
    require(!chat.prepare("replace without review", markets) && preview == chat.preview(),
            "creation could replace a pending review");
    const int source_fd = open("/dev/null", O_RDONLY);
    require(source_fd >= 0, "could not open mock inherited FD");
    const int marked_fd = dup2(source_fd, 198);
    close(source_fd);
    require(marked_fd == 198, "could not reserve mock inherited FD");
    const bool submitted = chat.send_reviewed();
    close(marked_fd);
    require(submitted && chat.active(), "first request did not launch: " + chat.status());
    require(!submit_reviewed(chat, "another request"), "second request launched while the first was active");
    finish(chat);
    require(chat.status() == "Answered", "mock CLI rejected protected invocation: " + chat.status());
    require(chat.response() == preview + '\n' && chat.preview().empty(), "provider stdin differed from review");
    std::ifstream cwd_file(mock.path + "/child-cwd");
    std::string cwd;
    std::getline(cwd_file, cwd);
    require(!cwd.empty() && !std::filesystem::exists(cwd), "isolated working directory did not clean up");
}

void expect_cancellation(ChatSession &chat, const MockClaude &mock) {
    require(submit_reviewed(chat, "wait for cancel"), "could not start cancellation request");
    const auto started = mock.path + "/started";
    const auto deadline = Clock::now() + 3s;
    while (!std::filesystem::exists(started) && Clock::now() < deadline) {
        chat.poll();
        std::this_thread::sleep_for(5ms);
    }
    require(std::filesystem::exists(started), "mock CLI did not start its waiting process group");
    require(chat.cancel() && !chat.cancel() && !submit_reviewed(chat, "still busy"),
            "cancellation state is inconsistent");
    finish(chat);
    require(chat.status() == "Cancelled" && chat.response().empty(),
            "cancelled response leaked into the panel");
    std::this_thread::sleep_for(1s);
    require(!std::filesystem::exists(mock.path + "/descendant-survived"),
            "provider child survived cancellation");
}

void expect_minimal_context(ChatSession &chat) {
    require(submit_reviewed(chat, "first question"), "could not send first turn");
    finish(chat);
    const std::string question(ChatSession::question_limit, 'A');
    require(submit_reviewed(chat, question, {ChatScreen::Routes, "/private/exchange-account"}),
            "could not send second turn");
    finish(chat);
    require(nlohmann::json::parse(chat.response()) == nlohmann::json{{"question", question}, {"screen", "routes"}},
            "prior exchange or unsafe asset leaked into the follow-up");
}
} // namespace

void test_tui_chat() {
    MockClaude mock;
    Env path("PATH", mock.path + ":/usr/bin:/bin");
    Env secret("ARB_TEST_EXCHANGE_SECRET", "fake-secret-marker");
    Env api_key("ANTHROPIC_API_KEY", "fake-api-key-marker");
    Env claude_override("CLAUDE_CONFIG_DIR", mock.path + "/unused-config");
    Env injected_user("USER", "fake-user-marker");

    ChatSession chat(ChatProvider::Claude);
    chat.poll();
    require(!chat.active() && !std::filesystem::exists(mock.path + "/child-cwd"),
            "startup launched provider");
    if constexpr (!arb::tui::external_chat_available) {
        require(!chat.prepare("Even when Claude is on PATH", markets) && !chat.send_reviewed() &&
                    !chat.active() && chat.preview().empty() &&
                    chat.status() == "External chat is disabled in this build" &&
                    !std::filesystem::exists(mock.path + "/child-cwd"),
                "local-only build could start a provider request");
        return;
    }
    require(!chat.prepare(" \n \t", markets) && !chat.prepare(std::string(ChatSession::question_limit + 1, 'x'), markets),
            "blank or oversized question launched provider");
    expect_exact_preview(chat, mock);

    require(submit_reviewed(chat, "bad terminal"), "could not start hostile output request");
    finish(chat);
    const auto &response = chat.response();
    require(response.find("정상") != std::string::npos && response.find('\033') == std::string::npos &&
                response.find('\007') == std::string::npos && response.find('\t') == std::string::npos &&
                response.find("\302\233") == std::string::npos &&
                response.find("\342\200\256") == std::string::npos &&
                response.find("\300\277") == std::string::npos,
            "response did not preserve safe UTF-8 and remove terminal controls");

    require(submit_reviewed(chat, "too much output"), "could not start large response request");
    finish(chat);
    require(chat.response().size() == 16 * 1024 && chat.status() == "Answer truncated",
            "response is unbounded");

    require(submit_reviewed(chat, "bad provider"), "could not start provider failure request");
    finish(chat);
    require(chat.response().empty() && chat.status().find("Claude failed") == 0,
            "private CLI diagnostics were shown");
    for (const auto &[question, expected] : std::initializer_list<std::pair<const char *, const char *>>{
             {"not signed in", "Claude sign-in required"},
             {"bad settings", "Claude CLI settings error"},
             {"old version", "Claude CLI version does not support chat options"}}) {
        require(submit_reviewed(chat, question), "could not launch failure fixture");
        finish(chat);
        require(chat.response().empty() && chat.status().starts_with(expected) &&
                    chat.status().find("private") == std::string::npos,
                "provider failure was misclassified or exposed diagnostics: " + chat.status());
    }

    expect_cancellation(chat, mock);
    require(submit_reviewed(chat, "after cancel", {ChatScreen::Routes, "ETH"}), "cancelled session could not be retried");
    finish(chat);
    require(nlohmann::json::parse(chat.response())["screen"] == "routes",
            "retry reused stale evidence");
    expect_minimal_context(chat);

    Env missing_path("PATH", mock.path + "/missing");
    require(!submit_reviewed(chat, "missing provider") && chat.status().find("not found") != std::string::npos,
            "missing provider did not fail clearly");
}
