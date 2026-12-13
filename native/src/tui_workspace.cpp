#include "tui_workspace.hpp"
#include "tui_style.hpp"
#include "arb/wire.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <fcntl.h>
#include <filesystem>
#include <locale.h>
#include <random>
#include <set>
#include <sys/stat.h>
#include <system_error>
#include <utility>
#include <unistd.h>

namespace arb {
namespace {
namespace fs = std::filesystem;
constexpr int workspace_version = 1;
constexpr size_t config_limit = 64 * 1024, ticker_limit = 128, decimal_limit = 150;
constexpr char workspace_name[] = "workspace.json";

fs::path workspace_config_home() {
    if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg && fs::path(xdg).is_absolute())
        return fs::path(xdg);
    if (const char *home = std::getenv("HOME"); home && fs::path(home).is_absolute())
        return fs::path(home) / ".config";
    throw std::runtime_error("No absolute XDG_CONFIG_HOME or HOME is set");
}

bool ticker_valid(const string &text, bool asset) {
    constexpr std::string_view alnum = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    if (text.empty() || text.size() > ticker_limit)
        return false;
    try {
        (void)Json(text).dump();
    } catch (const Json::type_error &) {
        return false;
    }
    const auto open = asset ? text.find('(') : string::npos;
    if (open != string::npos) {
        const auto suffix = std::string_view(text).substr(open + 1);
        if (open == 0 || suffix.size() < 2 || !suffix.ends_with(')') ||
            suffix.substr(0, suffix.size() - 1).find_first_not_of(alnum) != string::npos)
            return false;
    }
    const auto end = std::min(open, text.size());
    for (size_t i = 0; i < end; ++i) {
        const char c = text[i];
        if (static_cast<unsigned char>(c) < 128 && alnum.find(c) == string::npos &&
            (i == 0 || std::string_view("._-").find(c) == string::npos))
            return false;
    }
    return true;
}

bool venue_valid(const string &id) {
    return !id.empty() && id.size() <= 64 &&
           id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") == string::npos;
}

string venue_quote(const TuiWorkspaceState &state, const string &venue) {
    const auto quote = state.venue_quotes.find(venue);
    if (const auto route = state.route_venues.find(venue); route != state.route_venues.end())
        return route->second.empty() ? state.quote : route->second;
    return quote == state.venue_quotes.end() || quote->second.empty() ? state.quote : quote->second;
}

[[noreturn]] void file_error(const char *action) {
    throw std::system_error(errno, std::generic_category(), action);
}

struct Descriptor {
    explicit Descriptor(int value) : fd(value) {}
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
    ~Descriptor() {
        reset(-1);
    }
    void reset(int value) {
        if (fd >= 0)
            ::close(fd);
        fd = value;
    }
    int fd;
};

#if defined(O_SEARCH)
constexpr int directory_access = O_SEARCH;
#elif defined(O_PATH)
constexpr int directory_access = O_PATH;
#else
constexpr int directory_access = O_RDONLY;
#endif
constexpr int directory_flags = directory_access | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

int open_directory(int parent, const char *name, bool create) {
    int fd = ::openat(parent, name, directory_flags);
    if (fd < 0 && errno == ENOENT && create) {
        if (::mkdirat(parent, name, 0700) < 0 && errno != EEXIST)
            file_error("Create workspace directory");
        fd = ::openat(parent, name, directory_flags);
    }
    if (fd < 0 && (create || errno != ENOENT))
        file_error("Open workspace directory");
    return fd;
}

Descriptor workspace_directory(bool create) {
    const auto configured = workspace_config_home();
    for (const auto &part : configured.relative_path())
        if (part == "..")
            throw std::runtime_error("Workspace configuration path contains parent traversal");

    // The configured base can intentionally use aliases, including macOS /var and /tmp.
    // Reopen its resolved components by descriptor and keep the app directory separate.
    std::error_code error;
    const auto base = fs::weakly_canonical(configured, error);
    if (error)
        throw std::system_error(error, "Resolve workspace configuration directory");
    Descriptor directory(::open("/", directory_flags));
    if (directory.fd < 0)
        file_error("Open filesystem root");
    for (const auto &part : base.relative_path()) {
        const auto &name = part.native();
        if (name.empty() || name == ".")
            continue;
        if (name == ".." || name.find('/') != string::npos)
            throw std::runtime_error("Invalid workspace configuration directory component");
        directory.reset(open_directory(directory.fd, name.c_str(), create));
        if (directory.fd < 0)
            return Descriptor(-1);
    }
    return Descriptor(open_directory(directory.fd, "arbchk", create));
}

std::optional<string> read_workspace() {
    const auto directory = workspace_directory(false);
    if (directory.fd < 0)
        return {};
    const Descriptor file(::openat(directory.fd, workspace_name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    if (file.fd < 0) {
        if (errno == ENOENT)
            return {};
        file_error("Open workspace file");
    }
    struct stat info{};
    if (::fstat(file.fd, &info) < 0)
        file_error("Inspect workspace file");
    if (!S_ISREG(info.st_mode))
        throw std::runtime_error("Expected a regular workspace file");
    if (info.st_size <= 0 || info.st_size > static_cast<off_t>(config_limit))
        throw std::runtime_error("Workspace file is empty or too large");

    string data(config_limit + 1, '\0');
    size_t used = 0;
    while (used < data.size()) {
        const auto n = ::read(file.fd, data.data() + used, data.size() - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            file_error("Read workspace file");
        if (n == 0)
            break;
        used += static_cast<size_t>(n);
    }
    if (used == 0 || used > config_limit)
        throw std::runtime_error("Workspace file is empty or too large");
    data.resize(used);
    return data;
}

void write_workspace(std::string_view payload) {
    const auto directory = workspace_directory(true);
    std::random_device random;
    string temp;
    Descriptor file(-1);
    for (int attempt = 0; attempt < 16; ++attempt) {
        temp = ".workspace." + std::to_string(random()) + "." + std::to_string(random());
        file.reset(::openat(directory.fd, temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (file.fd >= 0)
            break;
        if (errno != EEXIST)
            file_error("Create temporary workspace");
    }
    if (file.fd < 0)
        file_error("Create temporary workspace");
    try {
        while (!payload.empty()) {
            const auto n = ::write(file.fd, payload.data(), payload.size());
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0)
                file_error("Write workspace");
            if (n == 0)
                throw std::runtime_error("Workspace write ended early");
            payload.remove_prefix(static_cast<size_t>(n));
        }
        if (::fsync(file.fd) < 0)
            file_error("Sync workspace");
        if (::close(std::exchange(file.fd, -1)) < 0)
            file_error("Close workspace");

        struct stat info{};
        if (::fstatat(directory.fd, workspace_name, &info, AT_SYMLINK_NOFOLLOW) == 0) {
            if (!S_ISREG(info.st_mode))
                throw std::runtime_error("Expected a regular workspace file");
        } else if (errno != ENOENT) {
            file_error("Inspect workspace file");
        }
        if (::renameat(directory.fd, temp.c_str(), directory.fd, workspace_name) < 0)
            file_error("Replace workspace");
    } catch (...) {
        ::unlinkat(directory.fd, temp.c_str(), 0);
        throw;
    }
}
} // namespace

TuiWorkspaceLoad load_tui_workspace() {
    try {
        const auto data = read_workspace();
        if (!data)
            return {};
        const auto doc = Json::parse(*data, nullptr, false);
        if (!doc.is_object() || doc.value("version", 0) != workspace_version)
            throw std::runtime_error("Unsupported or malformed workspace file");
        TuiWorkspaceState state;
        doc.at("asset").get_to(state.asset);
        doc.at("quote").get_to(state.quote);
        doc.at("size").get_to(state.size);
        doc.at("venues").get_to(state.venues);
        doc.at("venue_quotes").get_to(state.venue_quotes);
        state.report_quote = doc.value("report_quote", state.report_quote);
        state.native_quotes = doc.value("native_quotes", state.native_quotes);
        state.watchlist = doc.value("watchlist", state.watchlist);
        state.route_venues = doc.value("route_venues", state.route_venues);
        state.korea_overseas = doc.value("korea_overseas", false);
        if (const auto budget = doc.find("budget"); budget != doc.end())
            state.budget = budget->get<string>();
        return {detail::validated_workspace_state(std::move(state)), {}};
    } catch (const std::exception &e) {
        return {{}, "Could not load saved workspace. " + string(e.what())};
    }
}

namespace detail {
namespace {
class Utf8Locale {
    struct Locale {
        locale_t value = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", nullptr);
        Locale() {
            if (!value)
                value = newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr);
        }
        ~Locale() {
            if (value)
                freelocale(value);
        }
    };
    locale_t previous_;

  public:
    Utf8Locale() {
        static const Locale utf8;
        previous_ = utf8.value ? uselocale(utf8.value) : nullptr;
    }
    ~Utf8Locale() {
        if (previous_)
            uselocale(previous_);
    }
};

TuiGlyph take_glyph(std::string_view &text) {
    const auto byte = static_cast<unsigned char>(text.front());
    if (byte < 128) {
        const auto original = text.substr(0, 1);
        text.remove_prefix(1);
        return {byte >= 32 && byte <= 126 ? original : "?", 1};
    }
    wchar_t wc{};
    std::mbstate_t state{};
    const auto bytes = std::mbrtowc(&wc, text.data(), text.size(), &state);
    if (bytes == static_cast<size_t>(-1)) {
        text.remove_prefix(1);
        return {"?", 1};
    }
    if (bytes == static_cast<size_t>(-2)) {
        text = {};
        return {{}, 0};
    }
    const auto original = text.substr(0, bytes);
    text.remove_prefix(bytes);
    // Some terminals widen the preceding cell for an emoji presentation selector
    // or keycap. Omit these from display only, keeping the submitted text intact.
    if (wc == 0xfe0f || wc == 0x20e3)
        return {{}, 0};
    const auto cells = wcwidth(wc);
    const bool direction_control = wc == 0x061c || (wc >= 0x200e && wc <= 0x200f) ||
                                   (wc >= 0x202a && wc <= 0x202e) || (wc >= 0x2066 && wc <= 0x2069);
    return cells < 0 || std::iswcntrl(wc) || direction_control ? TuiGlyph{"?", 1} : TuiGlyph{original, cells};
}

string fitted_cells(std::string_view text, int columns) {
    const Utf8Locale locale;
    string out;
    int used = 0, marked_cells = 0;
    size_t mark = 0;
    while (!text.empty()) {
        const auto glyph = take_glyph(text);
        if (used + glyph.cells > columns) {
            out.resize(mark);
            out += "…";
            used = marked_cells + 1;
            break;
        }
        if (used || glyph.cells)
            out += glyph.text;
        used += glyph.cells;
        if (used < columns) {
            marked_cells = used;
            mark = out.size();
        }
    }
    out.append(static_cast<size_t>(columns - used), ' ');
    return out;
}

size_t utf8_length(unsigned char byte) {
    if (byte < 0x80)
        return 1;
    if (byte >= 0xc2 && byte <= 0xdf)
        return 2;
    if (byte >= 0xe0 && byte <= 0xef)
        return 3;
    if (byte >= 0xf0 && byte <= 0xf4)
        return 4;
    return 0;
}
} // namespace

string tui_text(std::string_view text, int width) {
    if (width <= 0)
        return {};
    string output;
    for (unsigned char c : text) {
        if (output.size() >= static_cast<size_t>(width))
            break;
        output += c >= 32 && c <= 126 ? static_cast<char>(c) : '?';
    }
    return output;
}

void tui_backspace(string &text) {
    if (text.empty())
        return;
    size_t i = text.size() - 1;
    while (i && (static_cast<unsigned char>(text[i]) & 0xc0) == 0x80)
        --i;
    text.resize(i);
}

void tui_append_byte(string &text, char byte, size_t limit) {
    const auto value = static_cast<unsigned char>(byte);
    size_t start = text.size();
    if (start) {
        --start;
        while (start && (static_cast<unsigned char>(text[start]) & 0xc0) == 0x80)
            --start;
    }
    const auto pending = text.size() > start && text.size() - start < utf8_length(text[start]);
    if ((value & 0xc0) == 0x80) {
        if (pending && text.size() < limit)
            text.push_back(byte);
        return;
    }
    if (pending)
        text.resize(start);
    const auto bytes = utf8_length(value);
    if (bytes && text.size() + bytes <= limit)
        text.push_back(byte);
}

std::vector<string> tui_wrap(std::string_view text, int columns) {
    const Utf8Locale locale;
    std::vector<string> lines(1);
    int used = 0;
    while (!text.empty()) {
        if (text.front() == '\n') {
            lines.emplace_back();
            used = 0;
            text.remove_prefix(1);
            continue;
        }
        const auto glyph = take_glyph(text);
        if (glyph.cells > columns)
            continue;
        if (used + glyph.cells > columns) {
            lines.emplace_back();
            used = 0;
        }
        if (used || glyph.cells)
            lines.back() += glyph.text;
        used += glyph.cells;
    }
    return lines;
}

std::vector<TuiGlyph> tui_glyphs(std::string_view text) {
    const Utf8Locale locale;
    std::vector<TuiGlyph> glyphs;
    while (!text.empty()) {
        const auto glyph = take_glyph(text);
        if (!glyph.text.empty())
            glyphs.push_back(glyph);
    }
    return glyphs;
}

void FormRow::add(int cells, std::string_view text, FormInk ink, bool bold) {
    add(cells, text, ink, paper_, bold);
}

void FormRow::add(int cells, std::string_view text, FormInk ink, FormPaper paper, bool bold) {
    cells = std::clamp(cells, 0, remaining_);
    if (!cells)
        return;
    if (color_)
        append_tui_style(row_, static_cast<int>(ink), static_cast<int>(paper), bold);
    row_ += fitted_cells(text, cells);
    remaining_ -= cells;
}

string FormRow::finish() {
    add(remaining_);
    if (color_)
        row_ += "\x1b[0m";
    return std::move(row_);
}

TuiWorkspaceState workspace_state(const std::vector<Adapter> &venues, const ScanOptions &scan,
                                  const LiveOptions &live, const TuiWorkspaceOptions &options) {
    TuiWorkspaceState state{scan.asset,          scan.quote,        scan.pricing.size,     {},
                            live.venue_quotes,   scan.report_quote, options.native_quotes, options.watchlist,
                            options.route_venues, scan.budget,       scan.korea_overseas};
    for (const auto &a : venues)
        state.venues.push_back(a.id);
    if (!live.upbit_quote.empty())
        state.venue_quotes.emplace("upbit", live.upbit_quote);
    return state;
}

TuiWorkspaceState validated_workspace_state(TuiWorkspaceState state) {
    state.asset = upper(std::move(state.asset));
    state.quote = upper(std::move(state.quote));
    state.report_quote = upper(std::move(state.report_quote));
    if (!ticker_valid(state.asset, true))
        throw std::invalid_argument("Enter a valid asset symbol");
    if (!ticker_valid(state.quote, false))
        throw std::invalid_argument("Enter a valid common quote currency");
    if (!ticker_valid(state.report_quote, false))
        throw std::invalid_argument("Enter a valid reporting currency");
    if (state.size.size() > 128 || parse_decimal(state.size) <= 0)
        throw std::invalid_argument("Enter a positive base order size");
    if (state.budget && state.budget->empty())
        state.budget.reset();
    if (state.budget) {
        if (state.asset == state.report_quote)
            throw std::invalid_argument("Choose a reporting currency different from the asset for a route target");
        bool positive;
        try {
            positive = parse_decimal(*state.budget) > 0;
        } catch (const std::invalid_argument &) {
            positive = false;
        }
        if (!positive)
            throw std::invalid_argument("Enter a positive route target in " + state.report_quote + " or clear it");
    }
    if (state.venues.empty() || state.venues.size() + state.route_venues.size() > 256)
        throw std::invalid_argument("Select at least one live venue, up to 256 venues total");
    std::set<string> seen;
    for (const auto &id : state.venues)
        if (!venue_valid(id) || !seen.insert(id).second)
            throw std::invalid_argument("Invalid or duplicate venue ID");
    std::erase_if(state.venue_quotes, [](const auto &entry) { return entry.second.empty(); });
    for (auto &[id, quote] : state.venue_quotes) {
        quote = upper(std::move(quote));
        if (!seen.contains(id) || !ticker_valid(quote, false))
            throw std::invalid_argument("Invalid venue quote for " + id);
    }
    for (auto &[id, quote] : state.route_venues) {
        quote = upper(std::move(quote));
        if (!venue_valid(id) || !seen.insert(id).second || (!quote.empty() && !ticker_valid(quote, false)))
            throw std::invalid_argument("Invalid snapshot venue or quote for " + id);
    }
    for (const auto &id : seen)
        if (state.asset == venue_quote(state, id))
            throw std::invalid_argument("Choose different base and quote currencies for " + id);
    seen.clear();
    if (state.watchlist.size() > 256)
        throw std::invalid_argument("The watchlist holds up to 256 symbols");
    for (auto &symbol : state.watchlist) {
        symbol = upper(std::move(symbol));
        if (!ticker_valid(symbol, true) || !seen.insert(symbol).second)
            throw std::invalid_argument("Invalid or duplicate watchlist symbol");
    }
    return state;
}

void save_tui_workspace(const TuiWorkspaceState &state) {
    Json doc{{"version", workspace_version},
                   {"asset", state.asset},
                   {"quote", state.quote},
                   {"size", state.size},
                   {"venues", state.venues},
                   {"venue_quotes", state.venue_quotes},
                   {"report_quote", state.report_quote},
                   {"native_quotes", state.native_quotes},
                   {"watchlist", state.watchlist},
                   {"route_venues", state.route_venues},
                   {"korea_overseas", state.korea_overseas}};
    if (state.budget)
        doc["budget"] = *state.budget;
    auto payload = doc.dump(2) + '\n';
    if (payload.size() > config_limit)
        throw std::invalid_argument("Workspace exceeds the file size limit");
    write_workspace(payload);
}

WorkspaceEditor::WorkspaceEditor(const TuiWorkspaceState &state, const TuiWorkspaceOptions &options,
                                 TuiCatalog &catalog, bool search_symbols)
    : draft_(state), initial_(state), options_(options), catalog_(catalog),
      page_(search_symbols ? Page::symbols : Page::watchlist), target_currency_(state.report_quote) {}

TuiWorkspaceState WorkspaceEditor::draft() const {
    auto state = draft_;
    if (target_currency_ != state.report_quote)
        state.budget.reset();
    return state;
}

string WorkspaceEditor::effective_quote(const string &venue) const {
    return venue_quote(draft_, venue);
}

std::vector<WorkspaceEditor::VenueChoice> WorkspaceEditor::venue_matches() const {
    std::vector<VenueChoice> matches;
    const auto add = [&](const auto &adapters, bool snapshot) {
        for (const auto &a : adapters)
            if (a.id.find(venue_search_) != string::npos || a.operator_id.find(venue_search_) != string::npos)
                matches.push_back({&a, snapshot});
    };
    add(options_.available_venues, false);
    add(options_.available_route_venues, true);
    return matches;
}

std::vector<string> WorkspaceEditor::selected_venues() const {
    auto venues = draft_.venues;
    for (const auto &[id, _] : draft_.route_venues)
        venues.push_back(id);
    return venues;
}

void WorkspaceEditor::symbols() {
    if (!requested_) {
        catalog_.request(selected_venues());
        requested_ = true;
    }
    const auto generation = catalog_.generation();
    if (search_dirty_ || generation_ != generation) {
        string highlighted;
        if (!search_dirty_) {
            if (cursor_ < results_.rows.size())
                highlighted = results_.rows[cursor_].symbol;
            else if (moved_ && exact_choice())
                highlighted = symbol_search_;
        }
        std::map<string, string> quotes;
        for (const auto &id : selected_venues())
            quotes.emplace(id, effective_quote(id));
        results_ = catalog_.search(quotes, symbol_search_);
        if (!highlighted.empty()) {
            const auto row = std::find_if(results_.rows.begin(), results_.rows.end(),
                                          [&](const auto &listing) { return listing.symbol == highlighted; });
            if (row != results_.rows.end() || highlighted == symbol_search_)
                cursor_ = static_cast<size_t>(row - results_.rows.begin());
        }
        generation_ = generation;
        search_dirty_ = false;
    }
}

bool WorkspaceEditor::exact_choice() const {
    return ticker_valid(symbol_search_, true) &&
           std::none_of(results_.rows.begin(), results_.rows.end(),
                        [&](const auto &row) { return row.symbol == symbol_search_; });
}

string &WorkspaceEditor::quote_field() {
    if (cursor_ == 0)
        return draft_.quote;
    if (cursor_ == 1)
        return draft_.report_quote;
    if (cursor_ - 2 < draft_.venues.size())
        return draft_.venue_quotes[draft_.venues[cursor_ - 2]];
    return std::next(draft_.route_venues.begin(),
                     static_cast<std::ptrdiff_t>(cursor_ - 2 - draft_.venues.size()))
        ->second;
}

void WorkspaceEditor::toggle(const VenueChoice &venue) {
    const auto &id = venue.adapter->id;
    const auto quote = draft_.native_quotes ? default_live_quote(id) : draft_.quote;
    if (venue.snapshot) {
        if (!draft_.route_venues.erase(id))
            draft_.route_venues.emplace(id, quote == draft_.quote ? "" : quote);
    } else if (const auto found = std::find(draft_.venues.begin(), draft_.venues.end(), id);
               found != draft_.venues.end()) {
        draft_.venues.erase(found);
        draft_.venue_quotes.erase(id);
    } else {
        draft_.venues.push_back(id);
        if (quote != draft_.quote)
            draft_.venue_quotes.emplace(id, quote);
    }
    search_dirty_ = true;
    requested_ = false;
}

bool WorkspaceEditor::input(TuiInput input) {
    if (input.key == TuiKey::save)
        return true;
    if (input.key == TuiKey::tab || input.key == TuiKey::backtab) {
        page_ = static_cast<Page>((static_cast<int>(page_) + (input.key == TuiKey::tab ? 1 : 5)) % 6);
        cursor_ = 0;
        moved_ = false;
        if (page_ == Page::keys && !keys_loaded_) {
            try {
                keys_ = load_api_keys();
                key_status_ = std::to_string(keys_.size()) + " configured";
            } catch (const std::exception &error) {
                error_ = error.what();
            }
            keys_loaded_ = true;
        }
        return false;
    }
    const bool text_edit =
        input.key == TuiKey::text || input.key == TuiKey::backspace || input.key == TuiKey::clear;
    if (page_ == Page::symbols && search_dirty_ && !text_edit)
        symbols();
    const auto venues = page_ == Page::venues ? venue_matches() : std::vector<VenueChoice>{};
    const auto count = page_ == Page::watchlist ? draft_.watchlist.size()
                       : page_ == Page::symbols ? results_.rows.size() + (!text_edit && exact_choice())
                       : page_ == Page::venues  ? venues.size()
                       : page_ == Page::quotes  ? draft_.venues.size() + draft_.route_venues.size() + 2
                       : page_ == Page::size    ? static_cast<size_t>(size_rows)
                       : page_ == Page::keys    ? 6
                                                : 0;
    cursor_ = count ? std::min(cursor_, count - 1) : 0;
    if (count && (input.key == TuiKey::up || input.key == TuiKey::down)) {
        cursor_ = (cursor_ + (input.key == TuiKey::down ? 1 : count - 1)) % count;
        moved_ = true;
    } else if (count && input.key == TuiKey::enter) {
        error_.clear();
        if (page_ == Page::watchlist)
            draft_.asset = draft_.watchlist[cursor_];
        if (page_ == Page::symbols)
            draft_.asset = cursor_ == results_.rows.size() ? symbol_search_ : results_.rows[cursor_].symbol;
        if (page_ == Page::venues)
            toggle(venues[cursor_]);
        if (page_ == Page::size && cursor_ == capacity_scope)
            draft_.korea_overseas = !draft_.korea_overseas;
        if (page_ == Page::keys) {
            const auto &venue = key_entry_[0];
            if (cursor_ == 4) {
                if (venue.empty() || key_entry_[1].empty() || key_entry_[2].empty()) {
                    error_ = "Enter a venue, API key and secret";
                } else {
                    keys_[venue] = {key_entry_[1], key_entry_[2], key_entry_[3]};
                    try {
                        save_api_keys(keys_);
                        key_status_ = "Saved " + venue;
                    } catch (const std::exception &error) {
                        error_ = error.what();
                    }
                }
            } else if (cursor_ == 5) {
                if (!keys_.erase(venue)) {
                    key_status_ = "No key for " + venue;
                } else {
                    try {
                        save_api_keys(keys_);
                        key_status_ = "Removed " + venue;
                    } catch (const std::exception &error) {
                        error_ = error.what();
                    }
                }
            }
        }
    } else if (input.key == TuiKey::add && (page_ == Page::watchlist || (page_ == Page::symbols && count))) {
        const auto &symbol = page_ == Page::watchlist          ? draft_.asset
                             : cursor_ == results_.rows.size() ? symbol_search_
                                                               : results_.rows[cursor_].symbol;
        if (std::find(draft_.watchlist.begin(), draft_.watchlist.end(), symbol) == draft_.watchlist.end()) {
            if (draft_.watchlist.size() < 256)
                draft_.watchlist.push_back(symbol);
            else
                error_ = "The watchlist holds up to 256 symbols";
        }
    } else if (page_ == Page::watchlist && count && input.key == TuiKey::cancel) {
        draft_.watchlist.erase(draft_.watchlist.begin() + static_cast<std::ptrdiff_t>(cursor_));
    } else if (page_ == Page::keys && text_edit) {
        error_.clear();
        if (cursor_ < 4) {
            auto &field = key_entry_[cursor_];
            if (input.key == TuiKey::backspace)
                tui_backspace(field);
            else if (input.key == TuiKey::clear)
                field.clear();
            else
                tui_append_byte(field, input.byte, cursor_ == 0 ? 64 : 256);
            if (cursor_ == 0) {
                field = lower(std::move(field));
                // Editing an existing venue keeps its stored secret unless the
                // operator types a replacement.
                const auto known = keys_.find(field);
                if (known != keys_.end() && key_entry_[1].empty() && key_entry_[2].empty() &&
                    key_entry_[3].empty()) {
                    key_entry_[1] = known->second.api_key;
                    key_entry_[2] = known->second.api_secret;
                    key_entry_[3] = known->second.passphrase;
                }
            }
        }
    } else if (page_ != Page::watchlist && !(page_ == Page::size && cursor_ == capacity_scope) && text_edit) {
        error_.clear();
        const bool target = page_ == Page::size && cursor_ == route_target;
        if (target && (!draft_.budget || target_currency_ != draft_.report_quote)) {
            draft_.budget.emplace();
            target_currency_ = draft_.report_quote;
        }
        string &field = page_ == Page::symbols       ? symbol_search_
                        : page_ == Page::venues      ? venue_search_
                        : page_ == Page::quotes      ? quote_field()
                        : target                     ? *draft_.budget
                                                      : draft_.size;
        if (input.key == TuiKey::backspace)
            tui_backspace(field);
        else if (input.key == TuiKey::clear)
            field.clear();
        else
            tui_append_byte(field, input.byte, target ? decimal_limit : ticker_limit);
        if (page_ == Page::symbols || page_ == Page::venues) {
            cursor_ = 0;
            moved_ = false;
        }
        if (page_ == Page::symbols || page_ == Page::quotes)
            field = upper(std::move(field));
        if (page_ == Page::venues)
            field = lower(std::move(field));
        search_dirty_ = true;
    }
    return false;
}

std::vector<string> WorkspaceEditor::render(int columns, int height, bool color) {
    if (columns < 40 || height < 10)
        return {tui_text("Esc discard   Resize for workspace", columns)};
    const bool wide = columns >= 72 && height >= 15;
    const bool compact_keys = columns < 65;
    constexpr std::array<std::string_view, 6> names{"Watchlist", "Symbols", "Venues", "Quotes", "Size",
                                                    "Keys"};
    const auto page_index = static_cast<size_t>(page_);
    const bool target_will_clear = target_currency_ != draft_.report_quote && draft_.budget &&
                                   !draft_.budget->empty();
    const int preview_width = std::clamp(columns * 43 / 100, 32, 46);
    const int left = wide ? columns - preview_width - 7 : columns - 4;
    const int field_label_width = std::min(left - 9, wide ? std::clamp(left / 2, 19, 23) : 21);
    std::vector<FormRow> rows(static_cast<size_t>(height), FormRow(columns, color));

    rows[0] = FormRow(columns, color, FormPaper::band);
    rows[0].add(1);
    rows[0].add(11, " ARB-CHECK ", FormInk::dark, FormPaper::accent, true);
    rows[0].add(columns - 21, wide ? "  WORKSPACE / " + string(names[page_index]) : "  WORKSPACE",
                FormInk::title, true);
    rows[1] = FormRow(columns, color, FormPaper::band);
    rows[1].add(wide ? 2 : 1);
    for (size_t i = 0; i < names.size(); ++i) {
        if (i)
            rows[1].add(wide ? 2 : 1);
        const bool active = i == page_index;
        const string tab = active ? "[" + string(names[i]) + "]" : wide ? " " + string(names[i]) + " "
                                                                       : string(names[i]);
        rows[1].add(static_cast<int>(tab.size()), tab, active ? FormInk::focus : FormInk::text,
                    active ? FormPaper::field : FormPaper::band, active);
    }

    struct Summary {
        std::string_view label;
        string current, proposed;
        bool same_count_edit = false;
        bool differs() const { return current != proposed || same_count_edit; }
    };
    const auto present = [](const string &text) -> string { return text.empty() ? "Empty" : text; };
    const auto target = [](const TuiWorkspaceState &state) -> string {
        return state.budget && !state.budget->empty() ? *state.budget + " " + state.report_quote : "Not set";
    };
    const auto overrides = [](const TuiWorkspaceState &state) {
        auto all = state.venue_quotes;
        all.insert(state.route_venues.begin(), state.route_venues.end());
        std::erase_if(all, [](const auto &entry) { return entry.second.empty(); });
        return all;
    };
    const auto before_quotes = overrides(initial_), next_quotes = overrides(draft_);
    const auto venue_ids = [](const auto &venues) {
        std::vector<string> ids;
        for (const auto &[id, _] : venues)
            ids.push_back(id);
        return ids;
    };
    const auto size = [&](const TuiWorkspaceState &state) {
        return state.size.empty() ? string("Empty") : state.size + " " + state.asset;
    };
    const string live = std::to_string(draft_.venues.size());
    const string snapshot = std::to_string(draft_.route_venues.size());
    const string current_target = target(initial_);
    const string next_target = target_will_clear ? "Not set" : target(draft_);
    const bool target_cleared = current_target != "Not set" && next_target == "Not set";
    const std::array<Summary, 10> summary{{
        {"Asset", initial_.asset, draft_.asset},
        {"Base size", size(initial_), size(draft_)},
        {"Reporting", present(initial_.report_quote), present(draft_.report_quote)},
        {"Route target", current_target, next_target},
        {"Live venues", std::to_string(initial_.venues.size()), live, initial_.venues != draft_.venues},
        {"Snapshot only", std::to_string(initial_.route_venues.size()), snapshot,
         venue_ids(initial_.route_venues) != venue_ids(draft_.route_venues)},
        {"Common quote", present(initial_.quote), present(draft_.quote)},
        {"Quote overrides", std::to_string(before_quotes.size()), std::to_string(next_quotes.size()),
         before_quotes != next_quotes},
        {"Watchlist", std::to_string(initial_.watchlist.size()), std::to_string(draft_.watchlist.size()),
         initial_.watchlist != draft_.watchlist},
        {"Capacity scope", initial_.korea_overseas ? "KR ↔ overseas" : "All selected",
         draft_.korea_overseas ? "KR ↔ overseas" : "All selected"},
    }};
    const bool changed = std::ranges::any_of(summary, &Summary::differs) ||
                         initial_.native_quotes != draft_.native_quotes;
    rows[0].add(8, changed ? "Unsaved" : "", FormInk::warning);
    const bool clear_warning = target_will_clear || target_cleared;
    const int status_row = height - 3;
    const int list_end = status_row - (!error_.empty() && clear_warning);
    const auto cell_count = [](std::string_view text) {
        int cells = 0;
        for (const auto &glyph : tui_glyphs(text))
            cells += glyph.cells;
        return cells;
    };
    const auto delta = [&](FormRow &row, int cells, const Summary &item, FormPaper paper) {
        const string proposed = item.same_count_edit && item.current == item.proposed
                                    ? item.proposed + " (edited)"
                                    : item.proposed;
        const int before = std::clamp(cell_count(item.current), 1, cells - 3 - std::min(cells / 2, cell_count(proposed)));
        row.add(before, item.current, FormInk::text, paper);
        row.add(3, " → ", FormInk::dim, paper);
        row.add(cells - before - 3, proposed, FormInk::focus, paper, true);
    };
    const int top = wide ? 3 : 2;
    if (!wide) {
        // Retain an impact preview when the side rail collapses. The dedicated target warning remains below.
        const auto eligible = [&](const Summary &item) {
            return item.differs() && !(clear_warning && item.label == "Route target");
        };
        constexpr std::array<std::array<std::string_view, 3>, 6> relevant{{
            {"Watchlist", "Asset", ""}, {"Asset", "", ""}, {"Live venues", "Snapshot only", ""},
            {"Reporting", "Common quote", "Quote overrides"}, {"Base size", "Route target", "Capacity scope"},
            {"", "", ""},
        }};
        auto edit = std::find_if(summary.begin(), summary.end(), eligible);
        for (const auto label : relevant[page_index]) {
            const auto preferred = std::find_if(summary.begin(), summary.end(), [&](const Summary &item) {
                return item.label == label && eligible(item);
            });
            if (preferred != summary.end()) {
                edit = preferred;
                break;
            }
        }
        auto &row = rows[top];
        row.add(2);
        if (edit != summary.end()) {
            const int label_width = static_cast<int>(edit->label.size()) + 2;
            row.add(label_width, edit->label, FormInk::title, FormPaper::band, true);
            delta(row, left - label_width, *edit, FormPaper::band);
        } else {
            const string counts = live + " live · " + snapshot + " snapshot";
            const auto counts_width = static_cast<int>(counts.size()) + 1;
            row.add(left - counts_width, draft_.asset, FormInk::title, true);
            row.add(counts_width, counts, FormInk::dim);
        }
    }
    const int first_body = wide ? top : top + 1;
    int line = first_body;
    const auto body = [&](const string &text, FormInk ink = FormInk::body) {
        rows[line].add(2);
        rows[line++].add(left, text, ink);
    };
    const auto search = [&](const string &value, const string &hint) {
        rows[line].add(2);
        rows[line].add(9, " Search ", FormInk::focus, FormPaper::field, true);
        rows[line++].add(left - 9, value.empty() ? hint : value + "▏",
                         value.empty() ? FormInk::text : FormInk::title, FormPaper::field);
    };

    string action, compact_action;
    std::vector<VenueChoice> venues;
    std::vector<string> quotes;
    bool expanded_size = false;
    size_t count = 0;
    switch (page_) {
    case Page::watchlist:
        count = draft_.watchlist.size();
        body(count ? "Symbol" : "Watchlist is empty", count ? FormInk::dim : FormInk::title);
        if (!count) {
            body("Ctrl+A adds " + draft_.asset, FormInk::body);
            body("Tab to Symbols to find another asset", FormInk::text);
        }
        action = "↑↓ move   Enter select   Ctrl+A add   Ctrl+X remove";
        compact_action = "↑↓ move  Enter pick  ^A add  ^X remove";
        break;
    case Page::symbols: {
        symbols();
        search(symbol_search_, "Symbol or product");
        if (draft_.venues.empty() && draft_.route_venues.empty())
            body("Select venues to search listings", FormInk::dim);
        else if (results_.loading || results_.incomplete || results_.unavailable)
            body(std::to_string(results_.complete) + " ready · " + std::to_string(results_.loading) +
                     " loading · " + std::to_string(results_.incomplete) + " partial · " +
                     std::to_string(results_.unavailable) + " failed",
                 FormInk::dim);
        else if (results_.rows.empty())
            body("No matches at selected quotes", FormInk::dim);
        else
            body(std::to_string(results_.rows.size()) + " symbols at selected quotes", FormInk::dim);
        count = results_.rows.size() + exact_choice();
        action = "↑↓ move   Enter select   Ctrl+A add   Ctrl+U clear";
        compact_action = "↑↓ move  Enter pick  ^A add  ^U clear";
        break;
    }
    case Page::venues:
        venues = venue_matches();
        count = venues.size();
        search(venue_search_, "Filter venue");
        if (venues.empty()) {
            body("No matching venues", FormInk::dim);
        } else {
            rows[line].add(4);
            rows[line].add(field_label_width, "Venue", FormInk::dim);
            rows[line++].add(left - field_label_width - 2, "Quote / feed", FormInk::dim);
        }
        action = "↑↓ move   Enter toggle   Ctrl+U clear";
        compact_action = "↑↓ move  Enter toggle  ^U clear";
        break;
    case Page::quotes:
        quotes = selected_venues();
        count = quotes.size() + 2;
        body("Blank venue quote uses common", FormInk::dim);
        action = "↑↓ move   Type to edit   Ctrl+U clear";
        compact_action = "↑↓ move  Type to edit  ^U clear";
        break;
    case Page::size: {
        count = size_rows;
        action = cursor_ == capacity_scope ? "↑↓ move   Enter toggles scope"
                                           : "↑↓ move   Type to edit   Ctrl+U clear";
        compact_action = cursor_ == capacity_scope ? "↑↓ move  Enter toggle"
                                                   : "↑↓ move  Type to edit  ^U clear";
        const auto amount = cursor_ == base_size ? draft_.size
                            : cursor_ == route_target && target_currency_ == draft_.report_quote
                                  ? draft_.budget.value_or("")
                                  : "";
        expanded_size = !amount.empty() && cell_count(amount) + 1 > left - field_label_width - 2;
        if (!expanded_size) {
            body("Trade size and capacity target", FormInk::dim);
            break;
        }
        const auto label = cursor_ == base_size ? "Base size (" + draft_.asset + ")"
                                                : "Target (" + draft_.report_quote + ")";
        const auto wrapped = tui_wrap(amount + "▏", left - 2);
        if (line + static_cast<int>(wrapped.size()) < list_end) {
            body(label + "   /   Full draft", FormInk::title);
        } else if (!wide) {
            // The compact summary becomes part of the editor for the longest permitted values.
            rows[top] = FormRow(columns, color);
            line = top;
            if (line + static_cast<int>(wrapped.size()) < list_end)
                body(label, FormInk::title);
        }
        for (const auto &part : wrapped) {
            auto &row = rows[line++];
            row.add(2);
            row.add(2, "│", FormInk::focus, FormPaper::field);
            row.add(left - 2, part, FormInk::focus, FormPaper::field, true);
        }
        action = "↑↓ other fields   Type to edit   Ctrl+U clear";
        compact_action = "↑↓ fields  " + string(cursor_ == base_size ? "Base size" : "Target") + "  ^U clear";
        break;
    }
    case Page::keys:
        count = 6;
        body("Read-only keys: " + api_key_path().string(), FormInk::text);
        action = "↑↓ field   Enter save or remove   Type to edit";
        compact_action = "↑↓ field  Enter save";
        break;
    }

    const auto visible = static_cast<size_t>(std::max(1, list_end - line));
    cursor_ = count ? std::min(cursor_, count - 1) : 0;
    const auto start = (cursor_ / visible) * visible;
    const auto field = [&](size_t i, const string &label, const string &value = {}, bool editable = false,
                           const string &fallback = {}) {
        const bool active = i == cursor_;
        const auto paper = active ? FormPaper::field : FormPaper::base;
        auto &row = rows[line++];
        row.add(2);
        row.add(2, active ? "›" : "", FormInk::focus, paper, true);
        if (value.empty() && fallback.empty() && !editable) {
            row.add(left - 2, label, active ? FormInk::title : FormInk::body, paper, active);
            return;
        }
        row.add(field_label_width, label, active ? FormInk::title : FormInk::body, paper, active);
        const bool editing = active && editable;
        row.add(left - field_label_width - 2,
                editing ? value + "▏" + (value.empty() && !fallback.empty() ? " " + fallback : "")
                        : value.empty() ? fallback : value,
                editing ? FormInk::focus : value.empty() ? FormInk::text : FormInk::body, paper,
                editing);
    };
    for (size_t i = start; !expanded_size && i < std::min(count, start + visible); ++i) {
        if (page_ == Page::watchlist) {
            field(i, draft_.watchlist[i], draft_.watchlist[i] == draft_.asset ? "Active" : "");
        } else if (page_ == Page::symbols) {
            if (i == results_.rows.size())
                field(i, "Use " + symbol_search_ + (wide ? " and check live discovery" : ""));
            else {
                const auto &row = results_.rows[i];
                field(i, row.symbol, std::to_string(row.venues) + " venue" + (row.venues == 1 ? "" : "s") +
                                         (row.matching_product.empty() ? "" : " · " + row.matching_product));
            }
        } else if (page_ == Page::venues) {
            const auto &id = venues[i].adapter->id;
            const bool selected = venues[i].snapshot ? draft_.route_venues.contains(id)
                                                     : std::find(draft_.venues.begin(), draft_.venues.end(),
                                                                 id) != draft_.venues.end();
            const auto quote = selected               ? effective_quote(id)
                               : draft_.native_quotes ? default_live_quote(id)
                                                      : draft_.quote;
            field(i, (selected ? "[x] " : "[ ] ") + id,
                  quote + (venues[i].snapshot ? (wide ? " · snapshot only" : " · snap") : " · live"));
        } else if (page_ == Page::size) {
            if (i == base_size)
                field(i, "Base size (" + draft_.asset + ")", draft_.size, true);
            else if (i == route_target)
                field(i, "Target (" + draft_.report_quote + ")",
                      target_currency_ == draft_.report_quote ? draft_.budget.value_or("") : "", true,
                      "Not set");
            else
                field(i, "Capacity scope", draft_.korea_overseas ? (wide ? "Korea ↔ overseas" : "KR ↔ overseas")
                                                               : "All selected");
        } else if (page_ == Page::keys) {
            const auto masked = [](const string &value) {
                if (value.empty())
                    return string{};
                const auto keep = value.size() <= 4 ? 0 : value.size() - 4;
                return string(value.size() - keep, '*') + value.substr(keep);
            };
            if (i == 0)
                field(i, "Venue", key_entry_[0], true);
            else if (i == 1)
                field(i, "API key", masked(key_entry_[1]), true);
            else if (i == 2)
                field(i, "API secret", masked(key_entry_[2]), true);
            else if (i == 3)
                field(i, "Passphrase", masked(key_entry_[3]), true);
            else if (i == 4)
                field(i, "Save key", key_status_);
            else {
                string configured = std::to_string(keys_.size()) + " configured";
                if (!keys_.empty()) {
                    configured += ":";
                    std::size_t shown = 0;
                    for (const auto &[venue, key] : keys_) {
                        if (shown++ == 4) {
                            configured += " +" + std::to_string(keys_.size() - 4);
                            break;
                        }
                        configured += " " + venue;
                    }
                }
                field(i, "Remove key", configured);
            }
        } else if (page_ == Page::quotes) {
            if (!i)
                field(i, "Common quote", draft_.quote, true);
            else if (i == 1)
                field(i, "Reporting currency", draft_.report_quote, true);
            else {
                const auto &id = quotes[i - 2];
                const auto &overrides =
                    draft_.route_venues.contains(id) ? draft_.route_venues : draft_.venue_quotes;
                const auto quote = overrides.find(id);
                field(i, id, quote == overrides.end() ? "" : quote->second, true, "Uses " + draft_.quote);
            }
        }
    }

    if (wide) {
        const auto sidebar = [&](int y) -> FormRow & {
            auto &row = rows[y];
            if (y >= line)
                row.add(left + 2);
            row.add(3);
            row.add(1, {}, FormInk::body, FormPaper::band);
            return row;
        };
        const int inside = preview_width - 1;
        int y = first_body;
        sidebar(y++).add(inside, changed ? "ON SAVE  /  Current → Draft" : "CURRENT WORKSPACE",
                        FormInk::title, FormPaper::band, true);
        const int edits = static_cast<int>(std::count_if(summary.begin(), summary.end(),
                                                        [](const Summary &item) { return item.differs(); }));
        const int edit_end = list_end - (edits > list_end - y);
        int shown_edits = 0;
        for (const auto &item : summary) {
            if (!item.differs() || y >= edit_end)
                continue;
            const int label_width = static_cast<int>(item.label.size()) + 2;
            const int value_width = cell_count(item.current) + cell_count(item.proposed) + 3 +
                                    (item.same_count_edit && item.current == item.proposed ? 9 : 0);
            if (label_width + value_width > inside && edit_end - y > edits - shown_edits) {
                sidebar(y++).add(inside, item.label, FormInk::warning, FormPaper::band, true);
                auto &row = sidebar(y++);
                row.add(2, {}, FormInk::body, FormPaper::band);
                delta(row, inside - 2, item, FormPaper::band);
            } else {
                auto &row = sidebar(y++);
                row.add(label_width, item.label, FormInk::warning, FormPaper::band, true);
                delta(row, inside - label_width, item, FormPaper::band);
            }
            ++shown_edits;
        }
        if (shown_edits < edits && y < list_end)
            sidebar(y++).add(inside, "+" + std::to_string(edits - shown_edits) + " more changes",
                            FormInk::warning, FormPaper::band);
        else if (edits && y < list_end)
            sidebar(y++).add(inside, {}, FormInk::dim, FormPaper::band);
        for (const auto &item : summary) {
            if (item.differs() || y >= list_end)
                continue;
            auto &row = sidebar(y++);
            row.add(16, item.label, FormInk::dim, FormPaper::band);
            row.add(inside - 16, item.proposed, FormInk::body, FormPaper::band);
        }
    }

    if (clear_warning) {
        auto &row = rows[status_row];
        const auto amount = target_will_clear ? *draft_.budget + " " + target_currency_ : current_target;
        const auto warning = (compact_keys ? "Save clears " : "Saving clears the ") + amount + " target";
        row.add(2);
        row.add(columns - 4, static_cast<int>(warning.size()) > columns - 4
                                 ? "Saving clears the prior route target"
                                 : warning,
                FormInk::warning, FormPaper::band, true);
    }
    if (!error_.empty()) {
        auto &row = rows[list_end];
        row.add(2);
        row.add(columns - 4, error_, FormInk::error, FormPaper::band, true);
    } else if (!expanded_size && count > visible && !clear_warning) {
        rows[status_row].add(2);
        rows[status_row].add(columns - 4,
                             std::to_string(start + 1) + "–" + std::to_string(std::min(count, start + visible)) +
                                 " of " + std::to_string(count),
                             FormInk::dim);
    }
    rows[height - 2].add(2);
    rows[height - 2].add(columns - 2, compact_keys ? compact_action : action, FormInk::text);
    rows[height - 1] = FormRow(columns, color, FormPaper::band);
    rows[height - 1].add(2);
    rows[height - 1].add(columns - 2, compact_keys ? "Tab/Shift+Tab  ^S save  Esc discard"
                                                   : "Tab next   Shift+Tab previous   Ctrl+S save   Esc discard",
                         FormInk::title, true);
    std::vector<string> result;
    result.reserve(rows.size());
    for (auto &row : rows)
        result.push_back(row.finish());
    return result;
}
} // namespace detail
} // namespace arb
