#include "arb/cli.hpp"

#include <algorithm>
#include <set>
#include <sstream>
#include <stdexcept>

namespace {
using namespace arb;

void require(bool condition, const string &message) {
    if (!condition)
        throw std::runtime_error(message);
}

cli::Values parsed(std::string_view command, std::vector<const char *> words) {
    return cli::parse(cli::command(command), words);
}

// The failure a call makes, or a test failure when it makes none.
template <class Call> Failure failure_of(Call &&call, const string &what) {
    try {
        call();
    } catch (const Failure &failure) {
        return failure;
    }
    throw std::runtime_error(what + " was accepted");
}

bool printable(std::string_view text) {
    return std::ranges::all_of(text, [](unsigned char byte) { return byte >= 0x20 && byte <= 0x7e; });
}

void the_table_is_well_formed() {
    std::set<std::string_view> names;
    for (const auto &command : cli::commands()) {
        const string name(command.name);
        require(names.insert(command.name).second, name + " is listed twice");
        require(command.summary.size() > 10 && command.summary.size() <= 80 && command.summary.back() != '.',
                name + " needs a one-line summary without a full stop");
        require(!command.usage.empty() && command.usage.front().starts_with(command.name),
                name + " needs a synopsis that starts with its name");
        require(command.own_options ? command.options.empty() : true,
                name + " lists options it does not parse");
        std::set<std::string_view> options;
        for (const auto &option : command.options) {
            const string label = name + " " + string(option.name);
            require(option.name.starts_with("--") && option.name.size() > 2,
                    label + " is not an option name");
            require(options.insert(option.name).second, label + " is listed twice");
            require(option.hidden || (option.text.size() > 5 && option.text.back() != '.'),
                    label + " needs a line of help without a full stop");
            require(!option.repeatable || !option.value.empty(), label + " is a repeatable flag");
        }
        for (const auto example : command.examples)
            require(example.starts_with(command.name), name + " has an example for another command");
    }
    for (const auto *expected :
         {"scan", "routes", "screen", "quotes", "live", "tui", "evidence", "venues", "mcp", "serve"})
        require(cli::find(expected) != nullptr, string("missing command ") + expected);
    require(cli::find("frobnicate") == nullptr, "an unknown command was found");
}

void options_are_read_as_listed() {
    auto v = parsed("scan", {"--venues", "kraken,coinbase", "--json", "--venue-fee", "kraken=26",
                             "--venue-fee", "coinbase=60", "--size", "0.5"});
    require(v.at("--venues") == std::vector<string>{"kraken,coinbase"} && v.at("--json").front() == "true" &&
                v.at("--venue-fee") == std::vector<string>{"kraken=26", "coinbase=60"} &&
                v.at("--size").front() == "0.5" && v.size() == 4,
            "scan options were not read as given");
    require(parsed("notices", {}).empty(), "no words gave options");
    // A value may start with one dash: a rebate is a negative fee.
    require(parsed("scan", {"--maker-fee-bps", "-1.5"}).at("--maker-fee-bps").front() == "-1.5",
            "a negative value was not taken");

    auto failure = failure_of([] { parsed("scan", {"--sizee", "1"}); }, "a misspelt option");
    require(failure.code() == "unknown_option" && string(failure.what()) == "unexpected option: --sizee" &&
                failure.hint() == "Did you mean --size?",
            "a misspelt option was not explained: " + string(failure.hint()));
    failure = failure_of([] { parsed("quotes", {"--frobnicate"}); }, "an unknown option");
    require(failure.code() == "unknown_option" && failure.hint().empty(), "an unknown option got a guess");
    failure = failure_of([] { parsed("notices", {"--json"}); }, "an option to a command without options");
    require(failure.hint() == "notices takes no options.", "a command without options did not say so");
    failure = failure_of([] { parsed("scan", {"ETH"}); }, "a second asset");
    require(failure.code() == "unexpected_argument" && string(failure.what()) == "unexpected argument: ETH" &&
                failure.hint().starts_with("Usage: arb-check scan ASSET"),
            "a stray word was not explained");
    failure = failure_of([] { parsed("scan", {"--size", "1", "--size", "2"}); }, "a repeated option");
    require(failure.code() == "duplicate_option" && string(failure.what()) == "duplicate option: --size",
            "a repeated option was not refused");
    failure = failure_of([] { parsed("scan", {"--size"}); }, "an option without its value");
    require(failure.code() == "missing_value" && string(failure.what()) == "missing value for --size" &&
                failure.hint() == "--size takes DECIMAL.",
            "a missing value was not explained");
    failure = failure_of([] { parsed("scan", {"--size", "--json"}); }, "an option followed by an option");
    require(failure.code() == "missing_value", "an option was taken as a value");

    // What each command takes: the sets the commands had before there was a table, and the
    // fee group, which the help promised to every pricing command and only `fees` accepted.
    const auto takes = [](std::string_view command, std::string_view option) {
        return std::ranges::contains(cli::command(command).options, option, &cli::Option::name);
    };
    for (const auto *command :
         {"scan", "routes", "screen", "premium", "watch", "quotes", "live", "observe", "tui", "fees"})
        require(takes(command, "--fee-group") && takes(command, "--fee-profile"),
                string(command) + " does not take a fee profile and group");
    require(!takes("carry", "--fee-profile") && !takes("carry", "--size"), "carry takes pricing options");
    require(takes("scan", "--brief") && !takes("routes", "--brief") && takes("routes", "--decision") &&
                !takes("scan", "--decision") && !takes("scan", "--budget") && takes("screen", "--budget") &&
                takes("tui", "--budget") && !takes("live", "--budget") && !takes("quotes", "--preset") &&
                takes("live", "--preset") && !takes("premium", "--quote") &&
                takes("premium", "--local-quote") && takes("tui", "--fps") && !takes("live", "--fps") &&
                takes("tui", "--no-mouse") && !takes("live", "--no-mouse") && !takes("quotes", "--tape") &&
                takes("watch", "--interval") && !takes("scan", "--interval"),
            "a command's options changed");
}

void names_are_guessed_only_when_close() {
    const std::vector<std::string_view> venues = {"kraken",  "krakenfutures", "coinbase",
                                                  "binance", "binanceus",     "okx"};
    require(nearest_name("krakn", venues) == "kraken", "one missing letter");
    require(nearest_name("karken", venues) == "kraken", "two letters swapped");
    require(nearest_name("coinbsae", venues) == "coinbase", "two letters swapped in the middle");
    require(nearest_name("binanse", venues) == "binance", "one wrong letter");
    require(nearest_name("krakenfut", venues) == "krakenfutures", "the only name it begins");
    require(nearest_name("bin", venues).empty(), "a prefix of two names is not a guess");
    require(nearest_name("huobi", venues).empty() && nearest_name("ok", venues).empty() &&
                nearest_name("", venues).empty(),
            "an unrelated or very short word got a guess");
    const auto failure = failure_of([] { (void)cli::command("scna"); }, "a misspelt command");
    require(failure.code() == "unknown_command" && string(failure.what()) == "unknown command: scna" &&
                failure.hint() == "Did you mean `scan`?",
            "a misspelt command was not explained");
    require(failure_of([] { (void)cli::command("frobnicate"); }, "an unknown command").hint().empty(),
            "an unknown command got a guess");
}

void help_comes_from_the_table() {
    const auto index = cli::help_index("9.9.9");
    require(index.starts_with("arb-check 9.9.9:") && index.back() == '\n',
            "the index does not name the version");
    // The index is what an agent reads first, on every task: it has to stay short.
    require(index.size() < 4096, "the index grew to " + std::to_string(index.size()) + " bytes");
    for (const auto &command : cli::commands()) {
        const string name(command.name);
        require(index.find("\n  " + name + " ") != string::npos, "the index does not list " + name);
        const auto help = cli::help_for(command);
        require(help.starts_with("arb-check " + name + ": ") && help.back() == '\n',
                name + " help has no heading");
        for (const auto line : command.usage)
            require(help.find((line.starts_with(' ') ? "            " : "  arb-check ") + string(line) +
                              "\n") != string::npos,
                    name + " help lacks its synopsis");
        for (const auto &option : command.options)
            require((help.find("\n  " + string(option.name) + " ") != string::npos) == !option.hidden,
                    name + " help and options disagree about " + string(option.name));
        require((help.find("ARBCHK_MARKET_DATA=1 in the environment") != string::npos) == command.network,
                name + " help is wrong about the network");
        require(help.find("\nOutput: ") != string::npos, name + " help does not say what it prints");
        for (std::size_t start = 0; start < help.size();) {
            const auto end = help.find('\n', start);
            require(end - start <= 120, name + " help has a line of " + std::to_string(end - start) +
                                            " columns: " + help.substr(start, end - start));
            start = end + 1;
        }
        require(std::ranges::all_of(
                    help, [](unsigned char byte) { return byte == '\n' || (byte >= 0x20 && byte <= 0x7e); }),
                name + " help is not plain ASCII");
    }
    require(cli::help_for(cli::command("scan")).size() < 6000,
            "scan help grew past what one screen of context is worth");
    const auto all = cli::help_all("9.9.9");
    require(all.starts_with(index), "the full help does not begin with the index");
    for (const auto *line :
         {"arb-check live ASSET", "arb-check tui [ASSET]", "arb-check evidence summary FILE"})
        require(all.find(line) != string::npos, string("the full help lacks: ") + line);

    const auto data = cli::help_json("9.9.9");
    require(data.at("version") == "9.9.9" && data.at("commands").size() == cli::commands().size() &&
                data.at("error_codes").size() == cli::codes().size() && data.at("exit_status").size() == 3,
            "the help as data is incomplete");
    for (const auto &row : data.at("commands"))
        if (row.at("name") == "scan") {
            require(row.at("network") == true && row.at("output") == "text_or_json" &&
                        !row.contains("schema"),
                    "scan is described wrongly");
            const auto &options = row.at("options");
            const auto fee = std::ranges::find_if(
                options, [](const Json &option) { return option.at("name") == "--venue-fee"; });
            require(fee != options.end() && fee->at("value") == "ID=BPS" && fee->at("repeatable") == true,
                    "an option is described wrongly");
        }
}

void failures_follow_the_output() {
    const auto json = [](std::vector<const char *> words) { return cli::prints_json(words); };
    require(!json({"scan", "BTC"}) && json({"scan", "BTC", "--json"}) && json({"scan", "BTC", "--brief"}),
            "scan failures do not follow --json and --brief");
    require(json({"routes", "BTC"}) && json({"quotes", "BTC"}) && json({"evidence", "summary", "file"}) &&
                json({"gaps"}) && json({"schema"}),
            "a command that always prints JSON reports failures as text");
    require(!json({"evidence", "export", "file"}) && !json({"tui"}) && !json({"notices"}) &&
                !json({"venues"}) && json({"venues", "--json"}) && !json({"frobnicate", "--json"}) &&
                !json({}),
            "a command that prints text reports failures as JSON");

    // As text: one printable line, whatever the message quotes back.
    const Failure misspelt("unknown_option", "unexpected option: --siz\x1b[31me\xc2\x9b",
                           "Did you mean --size?");
    auto problem = cli::describe(misspelt, "scan");
    require(problem.code == "unknown_option" && problem.command == "scan" &&
                problem.help == "arb-check scan --help" && problem.hint == "Did you mean --size?",
            "a failure was described wrongly");
    std::ostringstream text;
    cli::write(text, problem, false);
    require(text.str() == "arb-check: unexpected option: --siz\\x1b[31me\\xc2\\x9b. Did you mean --size? See "
                          "`arb-check scan --help`.\n",
            "the text of a failure is: " + text.str());
    // As JSON: one printable line that holds the message itself.
    std::ostringstream line;
    cli::write(line, problem, true);
    require(line.str().back() == '\n' &&
                printable(std::string_view(line.str()).substr(0, line.str().size() - 1)),
            "the JSON of a failure is not one printable line");
    const auto document = Json::parse(line.str());
    require(document == Json{{"error",
                              {{"code", "unknown_option"},
                               {"message", "unexpected option: --siz\x1b[31me\xc2\x9b"},
                               {"hint", "Did you mean --size?"},
                               {"command", "scan"},
                               {"help", "arb-check scan --help"}}}},
            "the JSON of a failure is: " + line.str());
    const auto read = cli::read_problem(line.str());
    require(read.code == problem.code && read.message == problem.message && read.hint == problem.hint &&
                read.command == problem.command && read.help == problem.help,
            "a failure did not survive being written and read");
    // Bytes that are not UTF-8 cannot be JSON: they are replaced, not thrown on.
    std::ostringstream broken;
    cli::write(broken, cli::describe(std::runtime_error("cannot open caf\xe9.json"), "venues"), true);
    const auto replaced = Json::parse(broken.str()).at("error");
    require(replaced.at("code") == "failed" && replaced.at("message") == "cannot open caf\xef\xbf\xbd.json" &&
                !replaced.contains("help") && !replaced.contains("hint"),
            "invalid bytes broke the report: " + broken.str());

    // Which failures point at the help, and which say what to do themselves.
    require(cli::describe(std::invalid_argument("allowlist must be a nonempty JSON array"), "venues").code ==
                    "invalid_argument" &&
                cli::describe(std::invalid_argument("x"), "venues").help == "arb-check venues --help",
            "a plain argument error is described wrongly");
    require(cli::describe(Failure("unknown_command", "unknown command: x"), "").help == "arb-check --help",
            "an unknown command does not point at the index");
    require(cli::describe(Failure("market_data_disabled", "market data access disabled", "Set it."), "scan")
                    .help.empty() &&
                cli::describe(Failure("unknown_venue", "unknown venue ID: x"), "scan").help.empty() &&
                cli::describe(std::runtime_error("x"), "scan").help.empty(),
            "a failure the help cannot fix points at the help");
    std::ostringstream plain;
    cli::write(
        plain,
        cli::describe(Failure("market_data_disabled", "market data access disabled", "Set it."), "scan"),
        false);
    require(plain.str() == "arb-check: market data access disabled. Set it.\n",
            "a hint was joined wrongly: " + plain.str());
    for (const auto &[code, meaning] : cli::codes())
        require(!code.empty() && meaning.size() > 10, "an error code has no meaning");

    // A line that is not a report is still a message.
    const auto other = cli::read_problem("arb-check: the disk is full\n");
    require(other.code == "failed" && other.message == "the disk is full" && other.hint.empty(),
            "a plain line was misread");
    const auto later =
        cli::read_problem("a warning\n{\"error\":{\"code\":\"unknown_venue\",\"message\":\"m\"}}\n");
    require(later.code == "unknown_venue" && later.message == "m", "a report after a warning was not found");
    require(cli::read_problem("").message.empty(), "silence became a message");
}
} // namespace

void test_cli() {
    the_table_is_well_formed();
    options_are_read_as_listed();
    names_are_guessed_only_when_close();
    help_comes_from_the_table();
    failures_follow_the_output();
}
