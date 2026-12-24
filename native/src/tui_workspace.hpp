#pragma once

#include "arb/keys.hpp"
#include "arb/tui.hpp"
#include "tui_catalog.hpp"
#include <array>
#include <string_view>

namespace arb::detail {
enum class TuiKey {
    text,
    escape,
    enter,
    up,
    down,
    left,
    right,
    tab,
    backtab,
    backspace,
    clear,
    save,
    cancel,
    add,
    home,
    end,
    page_up,
    page_down,
    click, // the left button going down on a cell
    wheel  // one notch of the wheel over a cell
};
struct TuiInput {
    TuiKey key;
    char byte = 0;
    bool pasted = false;
    // For the pointer: the cell, counted from zero at the top left, and the wheel's direction
    // (-1 away from the reader, 1 towards).
    short column = 0, row = 0, steps = 0;
};

string tui_text(std::string_view text, int width);
void tui_backspace(string &text);
void tui_append_byte(string &text, char byte, size_t limit);
std::vector<string> tui_wrap(std::string_view text, int columns);
struct TuiGlyph {
    std::string_view text;
    int cells;
};
// Glyphs with printable source text borrow from the argument.
std::vector<TuiGlyph> tui_glyphs(std::string_view text);

enum class FormInk {
    dim = 110, text = 249, body = 252, title = 230, focus = 81, warning = 222, error = 210, dark = 233
};
enum class FormPaper { base = 233, band = 234, field = 235, accent = 80 };

// Each segment sanitizes data before emitting its own terminal style.
class FormRow {
  public:
    FormRow(int columns, bool color, FormPaper paper = FormPaper::base)
        : remaining_(columns), color_(color), paper_(paper) {}
    void add(int cells, std::string_view text = {}, FormInk ink = FormInk::body, bool bold = false);
    void add(int cells, std::string_view text, FormInk ink, FormPaper paper, bool bold = false);
    string finish();

  private:
    int remaining_;
    bool color_;
    FormPaper paper_;
    string row_;
};

TuiWorkspaceState workspace_state(const std::vector<Adapter> &, const ScanOptions &, const LiveOptions &,
                                  const TuiWorkspaceOptions &);
TuiWorkspaceState validated_workspace_state(TuiWorkspaceState);
void save_tui_workspace(const TuiWorkspaceState &);

class WorkspaceEditor {
  public:
    WorkspaceEditor(const TuiWorkspaceState &, const TuiWorkspaceOptions &, TuiCatalog &, bool symbols);
    // Returns true when the operator requests apply.
    bool input(TuiInput);
    std::vector<string> render(int columns, int height, bool color);
    TuiWorkspaceState draft() const;
    void error(string message) {
        error_ = std::move(message);
    }

  private:
    enum class Page { watchlist, symbols, venues, quotes, size, keys };
    enum SizeRow : size_t { base_size, route_target, capacity_scope, size_rows };
    struct VenueChoice {
        const Adapter *adapter;
        bool snapshot;
    };
    TuiWorkspaceState draft_;
    const TuiWorkspaceState initial_;
    const TuiWorkspaceOptions &options_;
    TuiCatalog &catalog_;
    Page page_;
    string target_currency_, symbol_search_, venue_search_, error_;
    size_t cursor_ = 0;
    bool search_dirty_ = true, requested_ = false, moved_ = false;
    std::uint64_t generation_ = 0;
    CatalogSearchResults results_;
    std::map<string, ApiKey> keys_;
    std::array<string, 4> key_entry_{};
    string key_status_;
    bool keys_loaded_ = false;

    string effective_quote(const string &venue) const;
    std::vector<VenueChoice> venue_matches() const;
    std::vector<string> selected_venues() const;
    void symbols();
    bool exact_choice() const;
    string &quote_field();
    void toggle(const VenueChoice &);
};
} // namespace arb::detail
