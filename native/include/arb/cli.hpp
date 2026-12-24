#pragma once

// The command line as data. Every command is listed once with its arguments
// and options; the parser accepts exactly what is listed and the help is
// printed from the same list, so the two cannot drift apart.

#include "arb/api.hpp"
#include "arb/failure.hpp"

#include <iosfwd>
#include <map>
#include <span>
#include <string_view>
#include <vector>

namespace arb::cli {

struct Option {
    std::string_view name;   // "--size"
    std::string_view value;  // what follows it, as the help shows it; empty for a flag
    std::string_view text;   // one line for the help
    bool repeatable = false; // may be given more than once
    bool hidden = false;     // accepted, but changes nothing: left out of the help
};

// What a command writes to standard output.
enum class Output {
    text,      // text for a person
    json_flag, // text, or one JSON document when asked with --json
    json,      // always one JSON document
    lines,     // one JSON document per line
    terminal,  // it takes over the terminal
    protocol   // a server: it speaks a protocol instead of printing a result
};

enum class Group { compare, live, reference, evidence, offline, server };

struct Command {
    std::string_view name;
    Group group;
    std::string_view arguments;          // positional arguments as the index shows them, or empty
    std::string_view summary;            // one line for the index
    std::vector<std::string_view> usage; // synopsis lines, each starting with the command name
    std::vector<Option> options;
    Output output;
    bool network = false;      // contacts exchanges, so it needs ARBCHK_MARKET_DATA=1
    std::string_view schema{}; // name for `arb-check schema`, where the output has a published shape
    std::string_view notes{};  // paragraphs printed after the options
    std::vector<std::string_view> examples{};
    bool own_options = false; // it reads its own arguments (evidence): `options` is empty
};

const std::vector<Command> &commands();
// The command of that name, or null.
const Command *find(std::string_view name);
// The command of that name. Throws Failure `unknown_command`, naming the nearest one.
const Command &command(std::string_view name);

using Values = std::map<string, std::vector<string>>;
// The options in `words`, each with the values it was given ("true" for a flag).
// Throws Failure `unknown_option`, `duplicate_option` or `missing_value`.
Values parse(const Command &command, std::span<const char *const> words);

// A missing positional argument, as a Failure `missing_argument` showing the synopsis.
Failure missing_argument(const Command &command, std::string_view what);

string help_index(std::string_view version); // every command in one line each, and where to read more
string help_for(const Command &command);     // one command in full
string help_all(std::string_view version);   // the index, then every command in full
Json help_json(std::string_view version);    // the same list as data, with the error codes

// Whether this command line (without the program name) prints JSON on standard output.
bool prints_json(std::span<const char *const> words);

// What went wrong, in the parts a caller needs.
struct Problem {
    string code;    // stable: see `codes()`
    string message; // what happened
    string hint;    // what to try; may be empty
    string command; // the command it happened in; may be empty
    string help;    // a command that prints the relevant help; may be empty
};

// Describes an exception thrown while running `command` (its name, or empty).
Problem describe(const std::exception &error, std::string_view command);
// The same from the line `write` printed; for text that is not such a line, a problem with code `failed`.
Problem read_problem(std::string_view line);

// One line with a newline at the end, in printable ASCII whatever the message holds.
// As text: "arb-check: MESSAGE. HINT See `HELP`." As JSON: {"error":{"code",...}}.
void write(std::ostream &err, const Problem &problem, bool json);
Json to_json(const Problem &problem);

// Every code `describe` can report, with what it means.
const std::vector<std::pair<std::string_view, std::string_view>> &codes();
} // namespace arb::cli
