#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/fs/file_filter.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/object_server.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/program_output.hpp"

// Nordend as the desktop's file chooser (ROADMAP 4): the backend xdg-desktop-portal asks when an
// application wants a file. The service (nordend-portal) answers on the session bus and starts one
// `nordend --pick` per request, which shows the files and prints what was chosen.
namespace nordend::portal {

// The bus name and object xdg-desktop-portal calls (named in nordend.portal).
inline constexpr std::string_view kBusName = "org.freedesktop.impl.portal.desktop.nordend";
inline constexpr std::string_view kObjectPath = "/org/freedesktop/portal/desktop";
inline constexpr std::string_view kFileChooser = "org.freedesktop.impl.portal.FileChooser";
inline constexpr std::string_view kRequest = "org.freedesktop.impl.portal.Request";

// The portal's answers.
inline constexpr std::uint32_t kResponseOk = 0;
inline constexpr std::uint32_t kResponseCancelled = 1;
inline constexpr std::uint32_t kResponseOther = 2;

// Bounds for untrusted callers on the session bus.
inline constexpr std::size_t kMaxPendingRequests = 8;
inline constexpr std::size_t kMaxOptions = 128;
inline constexpr std::size_t kMaxStringBytes = 4096;
inline constexpr std::size_t kMaxPathBytes = 4096;
inline constexpr std::size_t kMaxFilters = 64;
inline constexpr std::size_t kMaxFilterRules = 256;
inline constexpr std::size_t kMaxTotalFilterRules = 1024;
inline constexpr std::size_t kMaxChoices = 32;
inline constexpr std::size_t kMaxChoiceOptions = 64;
inline constexpr std::size_t kMaxTotalChoiceOptions = 512;
inline constexpr std::size_t kMaxSaveFiles = 1024;
inline constexpr std::size_t kMaxTotalArgsBytes = std::size_t{256} << 10U;

// A filter as the portal sends it, (sa(us)): a label and rules, 0 = a glob, 1 = a MIME type.
struct FilterRule {
    std::uint32_t type{0};
    std::string pattern;

    bool operator==(const FilterRule&) const = default;
};

struct Filter {
    std::string label;
    std::vector<FilterRule> rules;

    bool operator==(const Filter&) const = default;
};

// An application's choice, (ssa(ss)s): id, label, options (id, label; none: a checkbox),
// the one selected at first.
struct ChoiceOption {
    std::string id;
    std::string label;

    bool operator==(const ChoiceOption&) const = default;
};

struct Choice {
    std::string id;
    std::string label;
    std::vector<ChoiceOption> options;
    std::string selected;

    bool operator==(const Choice&) const = default;
};

enum class ChooserMethod : std::uint8_t {
    open_file,
    save_file,
    save_files,
};

// What an application asked for, as far as Nordend follows it.
struct PickRequest {
    std::string title;
    std::string parent_window;  // "wayland:HANDLE"; other kinds are left out
    std::string accept_label;   // "_Open"
    bool multiple{false};
    bool directory{false};              // folders, not files
    std::filesystem::path folder;       // where to start; empty: the picker's own choice
    std::vector<Filter> filters;        // as asked, to answer with the one in use
    std::optional<std::size_t> filter;  // current_filter's place in filters
    std::vector<Choice> choices;
    // Saving: the name proposed (SaveFile), or the names saved into the folder chosen
    // (SaveFiles).
    bool save{false};
    std::string name;
    std::vector<std::string> files;
};

struct ParsedChooserCall {
    std::string handle;
    std::string app_id;
    PickRequest request;
};

// A portal filter as Nordend filters files (rules of another kind are left out).
[[nodiscard]] fs::FileFilter file_filter(const Filter& filter);

// Parses an OpenFile, SaveFile, or SaveFiles call message ("osssa{sv}"), enforcing untrusted
// caller limits. Options of another variant type than the spec's are skipped.
[[nodiscard]] std::expected<ParsedChooserCall, platform::dbus::Error> parse_chooser_call(
    ChooserMethod method, const platform::dbus::MessageView& message,
    const platform::dbus::Limits& limits = {});

// The picker's command line after its program: --pick [--multiple] [--folders] [--title TITLE]
// [--accept-label TEXT] [--filter LABEL [--glob P]... [--mime T]...]... [--current-filter N]
// [--parent wayland:HANDLE] [FOLDER].
[[nodiscard]] std::vector<std::string> picker_arguments(const PickRequest& request);

// What a picker gave back.
struct PickResult {
    std::uint32_t response{kResponseOther};
    std::vector<std::string> uris;
    std::optional<std::size_t> filter;  // "filter:N": the filter in use when it chose
    std::vector<std::pair<std::string, std::string>> choices;  // "choice:ID=VALUE"
};

// Marshals the ("ua{sv}") reply for OpenFile / SaveFile / SaveFiles.
[[nodiscard]] std::expected<void, platform::dbus::Error> write_chooser_reply(
    platform::dbus::Writer& writer, const PickResult& result, const std::vector<Filter>& filters,
    const std::vector<std::string>& allowed_choices);

// From the picker's output (one file:// URI a line, "filter:N"; other lines are left out) and
// its waitpid() status: URIs and a clean exit are a choice; a clean exit without URIs, or the
// SIGTERM of a closed request, a cancel; anything else (an error exit, a crash) "other".
[[nodiscard]] PickResult pick_result(std::string_view output, int wait_status);

// One picker process (platform::ProgramOutput), its output read as a PickResult.
// Loop thread only.
class Picker {
public:
    using Done = std::function<void(PickResult)>;

    Picker(core::EventLoop& loop, Done done);
    ~Picker();  // a picker still running is killed

    Picker(const Picker&) = delete;
    Picker& operator=(const Picker&) = delete;
    Picker(Picker&&) = delete;
    Picker& operator=(Picker&&) = delete;

    // Starts program with arguments; false (and done never called) when it cannot be started.
    bool start(const std::filesystem::path& program, const std::vector<std::string>& arguments);

    // Asks the picker to close (SIGTERM): done follows when it has.
    void stop();

private:
    void ended(const std::string& output, int wait_status);

    Done done_;
    platform::ProgramOutput program_;
};

// org.freedesktop.impl.portal.FileChooser on server at kObjectPath: OpenFile starts a picker
// and answers when it ends; Request.Close at the request's handle stops it. SaveFile and
// SaveFiles the same, the picker saving. Loop thread only; loop and server outlive it.
class FileChooser {
public:
    FileChooser(core::EventLoop& loop, platform::dbus::ObjectServer& server,
                std::filesystem::path picker);
    ~FileChooser();

    FileChooser(const FileChooser&) = delete;
    FileChooser& operator=(const FileChooser&) = delete;
    FileChooser(FileChooser&&) = delete;
    FileChooser& operator=(FileChooser&&) = delete;

    // Called once nothing has been asked for `after` (from now, or since the last request
    // ended): the service closes then.
    void set_idle_handler(std::chrono::milliseconds after, std::function<void()> idle);

    [[nodiscard]] std::size_t pending() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The picker next to the service: <prefix>/<libexecdir>/nordend/nordend-portal runs
// <prefix>/bin/nordend; in the build tree, the nordend beside it.
[[nodiscard]] std::filesystem::path default_picker();

}  // namespace nordend::portal
