#pragma once

#include <chrono>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/core/config.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/entry.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/probe_lanes.hpp"
#include "nordend/fs/scripts.hpp"
#include "nordend/platform/applications.hpp"
#include "nordend/platform/desktop_entry.hpp"
#include "nordend/platform/launcher.hpp"

namespace nordend::platform {

// A file to open, by absolute path, and its type.
struct OpenFile {
    std::filesystem::path path;
    std::string mime;
};

// What opening some files does: the processes to start, and what cannot be opened.
struct OpenPlan {
    struct Launch {
        std::string app_id;
        std::string app_name;  // the localized Name, else the ID
        std::vector<std::string> argv;
        std::filesystem::path directory;  // the entry's Path, else the first file's folder
        std::size_t files{0};             // how many of the files it opens
        bool program{false};              // the file itself, started as a program
        std::vector<std::string> env;     // added to its environment ("NAME=value")
    };

    std::vector<Launch> launches;
    // Ready to show: "No application opens image/x-foo", "No terminal for Helix".
    std::vector<std::string> problems;
    std::size_t files{0};    // the files with an application
    std::string first_name;  // the first of them, by name
    // Programs that are not allowed to run (no execute bit): Nordend asks before allowing one.
    std::vector<std::filesystem::path> not_allowed;
};

// The types a program Nordend may start has (as found by name, then content): an executable,
// an AppImage, or what shared-mime-info calls a position-independent executable (a shared
// library). A program named like a document ("invoice.pdf") is a document.
[[nodiscard]] bool may_be_program(const fs::MimeDatabase& database, fs::MimeId mime);

// Env headroom reserved by plan_open() for XDG_ACTIVATION_TOKEN and DESKTOP_STARTUP_ID added
// later in Opener::start_one().
inline constexpr std::size_t kActivationEnvBytes =
    (std::string_view{"XDG_ACTIVATION_TOKEN="}.size() + 1024 + 1 + sizeof(char*)) +
    (std::string_view{"DESKTOP_STARTUP_ID="}.size() + 1024 + 1 + sizeof(char*));

// Groups files by their default application (in the order they come) and expands each group's
// Exec line: files for one application go to one process when it takes a list, split across
// several launches when argv + environment would exceed budget or a single argument would reach
// kMaxSingleArgBytes. Terminal=true applications run inside in_terminal(). With app_id, every
// file goes to that application ("Open With").
[[nodiscard]] OpenPlan plan_open(std::span<const OpenFile> files, const Applications& apps,
                                 const fs::MimeDatabase& database, const Environment& environment,
                                 std::string_view app_id = {},
                                 std::size_t budget = open_argv_budget());

// An application to offer for a file ("Open With").
struct AppChoice {
    std::string id;
    std::string name;  // the localized Name, else the ID
    bool is_default{false};
};

// The detected canonical MIME type for an entry together with its candidate applications.
struct AppChoices {
    std::string mime;
    std::vector<AppChoice> apps;
};

// The applications for a type: the default first, then Applications::all_for's.
[[nodiscard]] std::vector<AppChoice> choices_for(std::string_view mime, const Applications& apps,
                                                 const fs::MimeDatabase& database);

// Opens files with their default applications (DESIGN, "Apertura dei file"): types and
// applications are worked out on a worker, each process starts on its mount's thread with an
// activation token when one can be had, and what happened is reported in one line.
//
// Loop thread only. Must not outlive the loop, the pool or lanes (when given).
class Opener {
public:
    // A fresh xdg-activation token for the next process, handed to done (at once with "" when
    // there is none to be had).
    using TokenRequest = std::function<void(std::function<void(std::string token)> done)>;
    // A line for the user: "Opening photo.orf with darktable…", or an error.
    using Report = std::function<void(std::string message, bool error)>;
    // A program without its execute bit was opened: the user is asked, and allow_and_run()
    // gives it u+x and starts it.
    using AskToRun =
        std::function<void(std::filesystem::path program, std::function<void()> allow_and_run)>;

    // lanes: per-mount threads for starting processes off the loop thread; when null, Opener
    // keeps its own.
    Opener(core::EventLoop& loop, core::WorkerPool& pool,
           std::shared_ptr<const fs::MimeDatabase> database, Environment environment, Report report,
           TokenRequest token = nullptr, fs::ProbeLanes* lanes = nullptr);
    ~Opener();

    Opener(const Opener&) = delete;
    Opener& operator=(const Opener&) = delete;
    Opener(Opener&&) = delete;
    Opener& operator=(Opener&&) = delete;

    // Opens directory's entries (not folders: callers go into those). Entries with a known type
    // keep it; the others are detected as the views would.
    // With app_id, all of them with that application, folders too ("Open With" on a folder).
    // Without, a program (an ELF executable or AppImage, by type and content) starts by itself
    // in its folder when it may run and programs() allows it; one that may not run is asked
    // about (set_ask_to_run), never started otherwise; one on a noexec disk is reported.
    // Scripts are never started: they open as text.
    void open(const std::filesystem::path& directory, std::vector<fs::Entry> entries,
              std::string app_id = {});

    // Opens a terminal (terminal_alone()) with its shell in directory: "Opening Documents with
    // foot…", or "No terminal found: set $TERMINAL".
    void open_terminal(const std::filesystem::path& directory);

    // Runs a config.toml action on files (absolute paths) in directory, the folder shown: its
    // command lines started as applications are (activation token, a quick failing exit
    // reported), in the terminal when the action asks; "Extract Here: photos.zip…", or why not.
    void run_action(const core::Config::Action& action, std::vector<std::filesystem::path> files,
                    const std::filesystem::path& directory);

    // Runs a script of the user's (issue #26) on files (absolute paths, maybe none: the folder's
    // empty space) in directory, the folder shown, as Nautilus does: the files as arguments
    // relative to directory, its NAUTILUS_SCRIPT_* variables, started there, no shell; a quick
    // failing exit reported.
    void run_script(const fs::Script& script, std::vector<std::filesystem::path> files,
                    const std::filesystem::path& directory);

    // config.toml's [terminal] changed: Environment::configured_terminal from now on.
    void set_terminal(std::vector<std::string> configured);

    // config.toml's [open] programs: false, programs open as any other file (with their
    // default application, usually none). Followed live.
    void set_programs(bool allowed) noexcept { programs_ = allowed; }

    [[nodiscard]] bool programs() const noexcept { return programs_; }

    void set_ask_to_run(AskToRun ask) { ask_ = std::move(ask); }

    // Gives program u+x, then starts it (the user said yes).
    void allow_and_run(const std::filesystem::path& program);

    // The applications for entry (its canonical MIME type detected if unknown), worked out on a
    // worker and handed to done on the loop thread.
    void choices(const std::filesystem::path& directory, fs::Entry entry,
                 std::function<void(AppChoices)> done);

    // Sets app_id as the default application for mime (canonical MIME type as returned by
    // choices()) in $XDG_CONFIG_HOME/mimeapps.list on a worker, serialized FIFO so concurrent
    // saves never overwrite each other, and reports the result on the loop thread.
    void set_default(std::string mime, std::string app_id);

    // A process that ends with an error sooner than this after it started is reported: the
    // application could not open the file. Later exits are its own business.
    static constexpr std::chrono::seconds kQuickExit{2};

    // How long wait_for_open waits for planning and starting before giving up.
    static constexpr std::chrono::seconds kStartTimeout{30};

    [[nodiscard]] Launcher& launcher() noexcept { return launcher_; }

    [[nodiscard]] const Launcher& launcher() const noexcept { return launcher_; }

    // A plan is being worked out or a process is still being started (tests).
    [[nodiscard]] bool planning() const noexcept {
        return planning_ > 0 || !default_queue_.empty() || launcher_.starting() > 0;
    }

private:
    struct DefaultRequest {
        std::string mime;
        std::string app_id;
    };

    void start(OpenPlan plan);
    void launch(std::vector<OpenPlan::Launch> launches);
    void start_one(const OpenPlan::Launch& launch, const std::string& token);
    void run_next_default();

    core::WorkerPool& pool_;
    std::shared_ptr<const fs::MimeDatabase> database_;
    std::shared_ptr<const Environment> environment_;
    Report report_;
    TokenRequest token_;
    AskToRun ask_;
    bool programs_{true};
    std::unique_ptr<fs::ProbeLanes> owned_lanes_;
    fs::ProbeLanes* lanes_{nullptr};
    Launcher launcher_;
    std::size_t planning_{0};
    std::deque<DefaultRequest> default_queue_;
    bool setting_default_{false};
    // False once destroyed: plans and tokens still on their way find out here.
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

// Runs loop until opener finishes planning and starting every process, then waits up to quick_exit
// for a quick failing exit while any child is still running. If starting does not finish within
// start_timeout, cancels any queued starts and returns false.
[[nodiscard]] bool wait_for_open(core::EventLoop& loop, Opener& opener,
                                 std::chrono::milliseconds quick_exit = Opener::kQuickExit,
                                 std::chrono::milliseconds start_timeout = Opener::kStartTimeout);

}  // namespace nordend::platform
