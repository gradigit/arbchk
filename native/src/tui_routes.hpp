#pragma once

#include "arb/live.hpp"
#include <cstdint>
#include <memory>

namespace arb::detail {
// Independent on-demand acquisition. The UI can poll a completed report without
// waiting for an exchange, and only one request can be in flight at a time.
class RouteCapture {
  public:
    using Scan = std::function<Json(const std::vector<Adapter> &, const ScanOptions &, const ClientFactory &)>;
    using Archive = std::function<Json(const Json &)>;
    RouteCapture(const std::vector<Adapter> &, const ScanOptions &, const LiveOptions &);
    RouteCapture(const std::vector<Adapter> &, const ScanOptions &, const LiveOptions &, Scan, Archive);
    ~RouteCapture();
    bool request(string asset = {});
    std::optional<Json> take();
    void stop();
    bool stopped() const;

  private:
    struct Worker;
    std::unique_ptr<Worker> worker_;
};

class RouteView {
  public:
    explicit RouteView(const ScanOptions &);
    void apply(Json);
    bool has_report() const;
    void focus(int offset);
    void page(int offset);
    void toggle_detail();
    void toggle_capacity();
    std::vector<string> render(int columns, int height, Millis now, bool color, bool chat_enabled = false);
    std::uint64_t chat_revision() const;
    Json chat_decision(Millis now) const;
    string chat_panel() const;
    string chat_focus() const;
    Millis chat_snapshot_at() const;
    // Local archive output on the most recent rendered frame, including wrapped rows.
    const std::vector<size_t> &private_rows() const;

  private:
    string asset_, reporting_quote_, size_;
    std::optional<string> budget_;
    Millis max_age_;
    Json snapshot_, archive_;
    string capture_status_, capture_error_, archive_error_;
    std::uint64_t chat_revision_ = 0;
    size_t selected_ = 0, first_line_ = 0, page_size_ = 1;
    enum class Panel { routes, details, capacity };
    Panel panel_ = Panel::routes;
    std::vector<string> details_, capacity_rows_;
    size_t capacity_width_ = 0, capacity_evidence_start_ = 0;
    bool capacity_desk_ = false, capacity_color_ = false;
    Millis capacity_rendered_at_ = 0;
    std::optional<Millis> capacity_next_change_;
    std::vector<size_t> private_rows_;

    const Json &report() const;
    const Json &routes() const;
    std::vector<string> coverage() const;
    std::vector<string> archive_lines() const;
    std::vector<string> details(const Json &route) const;
    string capacity_summary(Millis now) const;
    std::vector<string> capacity_details(const Json &decision, Millis now, Millis max_age, size_t width,
                                         bool include_summary);
};
} // namespace arb::detail
