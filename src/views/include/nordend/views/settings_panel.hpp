#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/core/config.hpp"
#include "nordend/core/config_keys.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/settings_overlay.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/scroller.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/ui/text_field.hpp"
#include "nordend/views/scroll_bar.hpp"

namespace nordend::views {

// What the settings panel reads and writes through: settings.toml beside config.toml.
struct SettingsHooks {
    std::filesystem::path config_file;    // config.toml, which only the user writes
    std::filesystem::path settings_file;  // settings.toml, the panel's
    std::function<core::SettingsSnapshot()> load;
    std::function<void(core::ConfigKeyId, core::SettingValue)> set;
    std::function<void(core::ConfigKeyId)> unset;
    std::function<void()> reset_all;  // asked about first
    std::function<void(const std::filesystem::path&)> open_file;
};

// The scalar keys of config.toml (core::kConfigKeys) on a card over the window, one row each with
// its control; a change goes straight to settings.toml, steps of − and + once they stop for
// kWriteDelay. A key settings.toml sets has a dot before its name and a button that removes it.
// While settings.toml has a problem the card only shows it and the values. Closed, it holds
// nothing but its hooks.
//
// Keys work as in Find Files: typing, they go to the search (Space is a space, Left, Right, Home,
// End and Delete move or delete in it, Shift+Space is always a space). Once Up, Down, Page Up,
// Page Down or a click have picked a row, Space or Enter toggles it or edits its text, Left and
// Right change its value, Home and End pick the first or last row, and Delete gives it back to
// config.toml; typing goes back to the search. Enter always acts on the selected row. Escape
// clears the search and then closes. The caret fades while on the rows.
//
// Loop thread only.
class SettingsPanel {
public:
    using Clock = ui::Scroller::Clock;

    static constexpr std::chrono::milliseconds kWriteDelay{300};

    SettingsPanel(core::EventLoop& loop, std::function<void()> redraw);
    ~SettingsPanel();

    SettingsPanel(const SettingsPanel&) = delete;
    SettingsPanel& operator=(const SettingsPanel&) = delete;
    SettingsPanel(SettingsPanel&&) = delete;
    SettingsPanel& operator=(SettingsPanel&&) = delete;

    void set_hooks(SettingsHooks hooks);

    [[nodiscard]] bool available() const noexcept { return static_cast<bool>(hooks_.load); }

    void open();
    // Writes steps still waiting, then lets go of everything read.
    void close();

    [[nodiscard]] bool is_open() const noexcept { return open_; }

    // The files changed: read them again while open.
    void refresh();

    // Reset all was confirmed: no key is set any more.
    void clear_overrides();

    [[nodiscard]] bool animating() const noexcept { return open_ && scroller_.animating(); }

    // The pointer while open: false for a press outside the card, which closes it.
    bool pointer(const ui::PointerEvent& event, Clock::time_point now);

    // Every key while open is the card's.
    bool key(const ui::KeyEvent& event);

    // The field with the keyboard (a value being edited, else the filter), for the clipboard.
    [[nodiscard]] ui::TextField& field() noexcept { return editing_ ? edit_ : filter_; }

    void paste(std::string_view text);
    std::string cut();

    [[nodiscard]] ui::CursorShape cursor_at(float x, float y) const;

    void draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
              ui::IconSet& icons, Clock::time_point now);

    // Tests.
    [[nodiscard]] std::vector<core::ConfigKeyId> shown() const;

    [[nodiscard]] std::size_t selected() const noexcept { return selected_; }

    [[nodiscard]] bool read_only() const noexcept { return !problem_.empty(); }

    [[nodiscard]] bool editing() const noexcept { return editing_; }

    [[nodiscard]] bool on_rows() const noexcept { return on_rows_; }

    [[nodiscard]] const std::string& filter() const noexcept { return filter_.text(); }

    [[nodiscard]] const std::string& edit_error() const noexcept { return edit_error_; }

    [[nodiscard]] bool overridden(core::ConfigKeyId id) const;
    // The value the row shows; false for an optional key left unset.
    bool value_of(core::ConfigKeyId id, core::SettingValue& value) const;
    // Where a row's parts were last drawn: empty when not.
    enum class Part : std::uint8_t { row, toggle, minus, plus, segment, field, reset };
    [[nodiscard]] ui::Rect part_rect(core::ConfigKeyId id, Part part, std::size_t index = 0) const;

    [[nodiscard]] const ui::Rect& card() const noexcept { return card_; }

    [[nodiscard]] const ui::Rect& filter_rect() const noexcept { return filter_rect_; }

    [[nodiscard]] const ui::Rect& open_button() const noexcept { return open_button_; }

    [[nodiscard]] const ui::Rect& reset_button() const noexcept { return reset_button_; }

private:
    struct Row {
        core::ConfigKeyId id;
        std::string search;  // label, hint and section.name in capitals
    };

    struct Hit {
        Part part = Part::row;
        std::size_t row = 0;  // into rows_
        std::size_t index = 0;
        ui::Rect rect;
    };

    // The file the footer's open button shows: the one with the problem, else config.toml.
    [[nodiscard]] const std::filesystem::path& problem_file() const noexcept {
        return read_only() && !problem_in_config_ ? hooks_.settings_file : hooks_.config_file;
    }

    void load();
    void build_rows();
    void apply_filter();
    void select(std::size_t shown_index);
    void scroll_to_selected(Clock::time_point now);  // in draw(), once the list is placed
    [[nodiscard]] float content_height() const;
    [[nodiscard]] float row_top(std::size_t shown_index) const;

    void activate(std::size_t row);
    void step(std::size_t row, int direction);
    void set(core::ConfigKeyId id, core::SettingValue value);
    void unset(core::ConfigKeyId id);
    void schedule_write();
    void flush();
    void start_edit(std::size_t row);
    bool commit_edit();
    void cancel_edit();

    [[nodiscard]] const Hit* hit_at(float x, float y) const;
    [[nodiscard]] int button_at(float x, float y) const;
    bool update_hover(float x, float y);
    void press(const Hit& hit, const ui::PointerEvent& event);
    [[nodiscard]] bool lit(Part part, std::size_t row, std::size_t index = 0) const;

    void draw_row(ui::Renderer& renderer, const theme::Palette& palette, ui::IconSet& icons,
                  std::size_t row, const ui::Rect& rect, bool lit);
    float draw_control(ui::Renderer& renderer, const theme::Palette& palette, ui::IconSet& icons,
                       std::size_t row, float right, float middle);

    core::EventLoop& loop_;
    std::function<void()> redraw_;
    SettingsHooks hooks_;
    bool open_{false};

    core::Config base_;
    core::SettingsOverlay overlay_;
    std::map<core::ConfigKeyId, core::SettingValue> pending_;  // steps not yet written
    core::EventLoop::SourceId write_timer_{0};
    std::string problem_;
    bool problem_in_config_ = false;

    std::vector<Row> rows_;
    std::vector<std::size_t> shown_;  // into rows_
    std::size_t selected_{0};         // into shown_
    bool on_rows_{false};             // a row picked by key or click: Space acts on it
    ui::TextField filter_;
    ui::TextField edit_;
    bool editing_{false};
    std::size_t edit_row_{0};
    std::string edit_error_;

    ui::Scroller scroller_;
    ScrollBar scroll_bar_{ScrollBar::Axis::vertical, 8.0F};
    ui::Rect card_{};
    ui::Rect list_{};
    ui::Rect filter_rect_{};
    ui::Rect open_button_{};
    ui::Rect reset_button_{};
    std::vector<Hit> hits_;
    Hit hovered_{};
    bool hovering_{false};
    int hovered_button_{0};  // 1: open, 2: reset all
    bool pending_scroll_{false};
};

}  // namespace nordend::views
